/*
 * tests/ops_crash_save_font_test.cpp
 *
 * Phase D Milestone MD.1.2 (D-D2, D-D5, D-D7, D-D8) Native Verification Suite:
 *   1. Async-signal-safe crash handler & per-thread sigaltstack (flight_recorder.c):
 *      - Rejects crash dirs inside saves/ (crashes_outside_saves)
 *      - Forked worker thread crash on altstack -> crash_*.json with signal,
 *        on_altstack=true, guest_eip, scr_thread_id, scr_thread_name, arm64_pc/lr/x28,
 *        pc_rel/lr_rel, build_id, 64 breadcrumbs, chained old_sa, and fatal WTERMSIG
 *      - Forked crash with PROT_NONE / unmapped 0x025454DC & CPU* -> zero double-fault
 *        via non-blocking self-pipe EFAULT probe
 *   2. Rolling 5-backup atomic save rotation (.bak.4->.5 .. .bak.1->.2 via rename,
 *      copy_file_atomic_under_wrlock(target, .bak.1)), .bak.1..5,.bak ordered recovery,
 *      and FindFirstFileA filtering of .tmp.<digits> / .bak*
 *   3. GTA4RP6C v1 deterministic + v2 container roundtrip & tamper rejection
 *   4. Win32 / DXGI / WMI / Winsock2 Y700 & Adreno (TM) 840 / SM8850P 4608 MHz debranding
 *   5. 3K 8.8" 16:10 rage_font line_h_norm == (36.0f * scale_y) / 1080.0f & >=28px corner inset
 *   6. Real trilogy 6-minigame .sco classifier & g_touch_context_word bits 48..51 packing
 *      without disturbing bits 0..47 (both sm_CurrentThread 0x025454DC & sm_Threads 0x024DAF04)
 *   7. Lifecycle-safe gta4_stream_trim_free_pages() MADV_DONTNEED reclamation
 *   8. .g4spv / .g4vk / VkPipelineCache header identity & one-shot GTA4_QA_SIMULATE_UUID_MISMATCH=1
 *      self-healing
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/flight_recorder.h"
#include "../runtime/core/gta4_symbols.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/d3d9_bridge/vulkan_adreno_backend.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/win32/win32_common.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern "C" {
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, nullptr } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_m1_rage_hooks(void) {}
void gta4_register_m2_hooks(void) {}

void L_012A00A0_orig(CPU *) {}
void L_012ABDE0_orig(CPU *) {}
void L_012AC150(CPU *) {}
void L_012AC1E0_orig(CPU *) {}
void L_012AC7C0_orig(CPU *) {}
void L_012AF0F0_orig(CPU *) {}
void L_012AF920_orig(CPU *) {}
void L_012B1140_orig(CPU *) {}
void L_012B2BB0_orig(CPU *) {}

void gta4_d3d9_get_frame_pacer(int *out_target_fps, int *out_vsync) {
    if (out_target_fps) *out_target_fps = 60;
    if (out_vsync) *out_vsync = 1;
}
void gta4_d3d9_set_drs_tier(int) {}
void gta4_d3d9_set_reflection_cap(int) {}
void gta4_d3d9_set_visual_knobs(int, float, float, float, float, int, int, float) {}
void gta4_input_push_mouse_delta(int, int) {}
void gta4_input_set_pad_connected(int) {}
void gta4_sdl_set_mouse_enabled(int) {}

/* Exported by crypt_wintrust_ws2_shim.c for v2 container tests */
int gta4_crypt_protect_bytes_v2(const uint8_t *in, uint32_t in_len,
                                const uint8_t *entropy, uint32_t entropy_len,
                                uint32_t episode_id, uint64_t timestamp_ms,
                                uint8_t **out_buf, uint32_t *out_len);
int gta4_crypt_inspect_container(const uint8_t *in, uint32_t in_len,
                                 uint32_t *out_ver, uint32_t *out_pt_len,
                                 uint32_t *out_crc32, uint32_t *out_episode,
                                 uint64_t *out_timestamp_ms);
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "[FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
        return 1; \
    } \
} while (0)

namespace {

static char g_chained_marker_path[1024] = "";

static void chained_prev_sigsegv_handler(int sig, siginfo_t *info, void *ucontext_raw) {
    (void)sig;
    (void)info;
    (void)ucontext_raw;
    if (g_chained_marker_path[0] != '\0') {
        int fd = ::open(g_chained_marker_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            const char kOk[3] = {'O', 'K', '\n'};
            (void)::write(fd, kOk, sizeof(kOk));
            (void)::close(fd);
        }
    }
}

extern "C" GTA4_NOINLINE void trigger_deliberate_crash_for_addr2line(volatile int *bad_ptr) {
    *bad_ptr = 0x47544134;
    __asm__ volatile("" ::: "memory");
}

extern "C" GTA4_NOINLINE void trigger_deliberate_abort_unmapped_probe(void) {
    ::kill(::getpid(), SIGBUS);
    __asm__ volatile("" ::: "memory");
}

struct CrashWorkerCtx {
    CPU        cpu{};
    int        altstack_verified = 0;
};

static void *crash_worker_entry(void *arg) {
    auto *ctx = static_cast<CrashWorkerCtx *>(arg);
    ctx->cpu.eip = 0x0129BEEFu;
    int slot = gta4_fr_register_thread("GTA4_CrashWorker", &ctx->cpu);
    if (slot < 0) {
        ::_exit(91);
    }
    stack_t cur_ss{};
    if (::sigaltstack(nullptr, &cur_ss) == 0 &&
        (cur_ss.ss_flags & SS_DISABLE) == 0 &&
        cur_ss.ss_sp != nullptr &&
        cur_ss.ss_size >= GTA4_FR_ALTSTACK_MIN_BYTES) {
        ctx->altstack_verified = 1;
    } else {
        ::_exit(92);
    }
    for (uint32_t i = 0u; i < 70u; ++i) {
        gta4_fr_breadcrumb("vk_draw_minigame", i, 0xCAFE0000u | i);
    }
    volatile int *null_fault = reinterpret_cast<volatile int *>(0x8ULL);
    trigger_deliberate_crash_for_addr2line(null_fault);
    return nullptr;
}

static std::string read_file_str(const std::string &path) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return "";
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        std::fclose(fp);
        return "";
    }
    std::string out(static_cast<size_t>(sz), '\0');
    if (std::fread(out.data(), 1u, out.size(), fp) != out.size()) {
        std::fclose(fp);
        return "";
    }
    std::fclose(fp);
    return out;
}

static std::string find_first_matching_file(const std::string &dir, const char *prefix) {
    DIR *d = ::opendir(dir.c_str());
    if (!d) return "";
    const size_t plen = std::strlen(prefix);
    std::string found;
    while (struct dirent *ent = ::readdir(d)) {
        if (std::strncmp(ent->d_name, prefix, plen) == 0) {
            found = dir + "/" + ent->d_name;
            break;
        }
    }
    ::closedir(d);
    return found;
}

static size_t count_files_in_dir(const std::string &dir) {
    DIR *d = ::opendir(dir.c_str());
    if (!d) return 0u;
    size_t cnt = 0u;
    while (struct dirent *ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        ++cnt;
    }
    ::closedir(d);
    return cnt;
}

static uint32_t call_stdcall(CPU *c, const char *dll, const char *name,
                             const uint32_t *args, uint32_t nargs) {
    uint32_t thunk = 0u;
    if (!gta4_resolve_import(dll, name, &thunk) || !thunk) {
        std::fprintf(stderr, "[FAIL] Missing import %s!%s\n", dll, name);
        std::exit(1);
    }
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk);
    return c->eax;
}

static uint32_t call_thiscall_stdcall_com(CPU *c, uint32_t obj_va, uint32_t slot,
                                          const uint32_t *args, uint32_t nargs) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, obj_va);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn);
    return c->eax;
}

static int find_repo_asset(const char *rel, char *out, size_t cap) {
    const char *prefixes[] = { ".", "..", "../.." };
    for (const char *pfx : prefixes) {
        std::snprintf(out, cap, "%s/%s", pfx, rel);
        struct stat st{};
        if (::stat(out, &st) == 0) return 1;
    }
    out[0] = '\0';
    return 0;
}

static int test_crash_handler_altstack_and_probe(const char *crash_json_copy_out) {
    char tmpl[] = "/tmp/gta4_d12_crash_XXXXXX";
    char *root_raw = ::mkdtemp(tmpl);
    CHECK(root_raw != nullptr, "mkdtemp crash sandbox");
    const std::string root(root_raw);
    const std::string saves_dir   = root + "/_y700_userdata/saves";
    const std::string telem_dir   = root + "/_y700_userdata/qa_sandbox/telemetry";
    const std::string crashes_dir = root + "/_y700_userdata/qa_sandbox/crashes";
    const std::string crashes2_dir = root + "/_y700_userdata/qa_sandbox/crashes_unmapped";
    ::mkdir((root + "/_y700_userdata").c_str(), 0755);
    ::mkdir(saves_dir.c_str(), 0755);
    ::mkdir((root + "/_y700_userdata/qa_sandbox").c_str(), 0755);

    /* 1a. Verify default crash dir derivation & hard rejection of saves/ paths */
    ::unsetenv("GTA4_TELEMETRY_DIR");
    ::unsetenv("GTA4_CRASH_DIR");
    CHECK(gta4_fr_init(telem_dir.c_str()) == 0, "gta4_fr_init");
    CHECK(std::strcmp(gta4_fr_get_crash_dir(), crashes_dir.c_str()) == 0,
          "default crash_dir == <telemetry_dir>/../crashes");
    gta4_fr_set_crash_dir(saves_dir.c_str());
    CHECK(std::strcmp(gta4_fr_get_crash_dir(), crashes_dir.c_str()) == 0,
          "saves/ root rejected by gta4_fr_set_crash_dir");
    gta4_fr_set_crash_dir((saves_dir + "/crashes").c_str());
    CHECK(std::strcmp(gta4_fr_get_crash_dir(), crashes_dir.c_str()) == 0,
          "saves/crashes rejected by gta4_fr_set_crash_dir");
    gta4_fr_shutdown();

    /* 1b. Forked worker thread SIGSEGV on per-thread sigaltstack with valid scrThread & chaining */
    const std::string marker_path = root + "/chained_prev_sa.ok";
    pid_t pid1 = ::fork();
    CHECK(pid1 >= 0, "fork crash child 1");
    if (pid1 == 0) {
        std::snprintf(g_chained_marker_path, sizeof(g_chained_marker_path), "%s", marker_path.c_str());
        struct sigaction prev_sa{};
        prev_sa.sa_sigaction = chained_prev_sigsegv_handler;
        sigemptyset(&prev_sa.sa_mask);
        prev_sa.sa_flags = SA_SIGINFO;
        (void)::sigaction(SIGSEGV, &prev_sa, nullptr);

        ::setenv("GTA4_CRASH_DIR", crashes_dir.c_str(), 1);
        if (gta4_fr_init(telem_dir.c_str()) != 0) ::_exit(93);
        if (gta4_mem_init() != 0) ::_exit(94);
        if (gta4_mem_commit(0x02545000u, 0x1000u, GTA4_PROT_RW) != 0) ::_exit(95);

        uint32_t scr_va = gta4_heap_alloc(256u, 1);
        if (!scr_va) ::_exit(96);
        wr32(scr_va + 0x04u, 4242u); /* scrThread::m_ThreadId */
        wr32(scr_va + 0x0Cu, 0u);    /* RUNNING */
        std::memcpy(GTA4_PTR(scr_va + 0x70u), "tenpinbowl", 11u);
        wr32(0x025454DCu, scr_va);

        static CrashWorkerCtx wctx{};
        pthread_t th{};
        if (::pthread_create(&th, nullptr, crash_worker_entry, &wctx) != 0) ::_exit(97);
        (void)::pthread_join(th, nullptr);
        ::_exit(0);
    }

    int st1 = 0;
    CHECK(::waitpid(pid1, &st1, 0) == pid1, "waitpid crash child 1");
    CHECK(WIFSIGNALED(st1) && WTERMSIG(st1) == SIGSEGV,
          "crash child 1 re-raised fatal SIGSEGV for OS/tombstoned");
    CHECK(count_files_in_dir(saves_dir) == 0u, "zero files written inside saves/");
    CHECK(read_file_str(marker_path) == "OK\n", "previous sigaction handler chained before re-raise");

    std::string crash1_path = find_first_matching_file(crashes_dir, "crash_");
    CHECK(!crash1_path.empty(), "crash_*.json created in crashes_dir");
    std::string j1 = read_file_str(crash1_path);
    CHECK(j1.find("\"signal\": 11") != std::string::npos, "crash json signal==11");
    CHECK(j1.find("\"signal_name\": \"SIGSEGV\"") != std::string::npos, "crash json signal_name");
    CHECK(j1.find("\"on_altstack\": true") != std::string::npos, "crash ran on per-thread sigaltstack");
    CHECK(j1.find("\"guest_eip\": \"0x0129BEEF\"") != std::string::npos, "crash json guest_eip");
    CHECK(j1.find("\"scr_thread_id\": 4242") != std::string::npos, "crash json scr_thread_id");
    CHECK(j1.find("\"scr_thread_name\": \"tenpinbowl\"") != std::string::npos, "crash json scr_thread_name");
    CHECK(j1.find("\"pc_rel\": \"0x0000000000000000\"") == std::string::npos &&
          j1.find("\"pc_rel\": \"0x") != std::string::npos, "crash json non-zero pc_rel");
    CHECK(j1.find("\"lr_rel\": \"0x") != std::string::npos, "crash json lr_rel present");
    CHECK(j1.find("\"build_id\": \"unknown\"") == std::string::npos &&
          j1.find("\"build_id\": \"") != std::string::npos, "crash json non-unknown build_id");

    /* Count 64 breadcrumbs capped from 70 pushed */
    size_t bc_hits = 0u;
    size_t pos = 0u;
    while ((pos = j1.find("\"tag\": \"vk_draw_minigame\"", pos)) != std::string::npos) {
        ++bc_hits;
        pos += 20u;
    }
    CHECK(bc_hits == 64u, "crash json capped to latest 64 breadcrumbs");

    if (crash_json_copy_out && crash_json_copy_out[0]) {
        FILE *out_fp = std::fopen(crash_json_copy_out, "wb");
        CHECK(out_fp != nullptr, "open crash_json_copy_out");
        CHECK(std::fwrite(j1.data(), 1u, j1.size(), out_fp) == j1.size(), "write crash_json_copy_out");
        std::fclose(out_fp);
    }

    /* 1c. Forked crash with PROT_NONE unmapped scrThread* (0x00002000) & unmapped CPU* -> zero double-fault */
    pid_t pid2 = ::fork();
    CHECK(pid2 >= 0, "fork crash child 2 (self-pipe EFAULT safety)");
    if (pid2 == 0) {
        ::setenv("GTA4_CRASH_DIR", crashes2_dir.c_str(), 1);
        if (gta4_fr_init(telem_dir.c_str()) != 0) ::_exit(91);
        if (gta4_mem_init() != 0) ::_exit(92);
        if (gta4_mem_commit(0x02545000u, 0x1000u, GTA4_PROT_RW) != 0) ::_exit(93);
        /* Point 0x025454DC and CPU* into PROT_NONE 64 KiB null guard [0x00000000..0x00010000)
         * and uncommitted high address 0x03000000 (PROT_NONE) */
        wr32(0x025454DCu, 0x03000000u);
        CPU *unmapped_cpu = reinterpret_cast<CPU *>(g_gta4_mem_base + 0x00001000ULL);
        if (gta4_fr_register_thread("GTA4_FaultProbe", unmapped_cpu) < 0) ::_exit(94);
        trigger_deliberate_abort_unmapped_probe();
        ::_exit(0);
    }
    int st2 = 0;
    CHECK(::waitpid(pid2, &st2, 0) == pid2, "waitpid crash child 2");
    CHECK(WIFSIGNALED(st2) && WTERMSIG(st2) == SIGBUS, "crash child 2 terminated cleanly with SIGBUS");
    std::string crash2_path = find_first_matching_file(crashes2_dir, "crash_");
    CHECK(!crash2_path.empty(), "self-pipe EFAULT guard survived unmapped pointers and wrote crash_*.json");
    std::string j2 = read_file_str(crash2_path);
    CHECK(j2.find("\"scr_thread_id\": 0") != std::string::npos &&
          j2.find("\"scr_thread_name\": \"\"") != std::string::npos &&
          j2.find("\"guest_eip\": \"0x00000000\"") != std::string::npos,
          "unmapped scrThread* and CPU* safely defaulted to 0 via self-pipe EFAULT");

    std::printf("[PASS] 1. Crash handler per-thread sigaltstack, self-pipe EFAULT guard, chaining & saves/ isolation\n");
    return 0;
}

static int test_rolling_5bak_crypt_v1_v2_and_debrand(CPU *c) {
    char tmpl[] = "/tmp/gta4_d12_save_XXXXXX";
    char *root_raw = ::mkdtemp(tmpl);
    CHECK(root_raw != nullptr, "mkdtemp save sandbox");
    const std::string root(root_raw);
    gta4_win32_set_docs_dir(root.c_str());

    char save_dir_buf[1024];
    gta4_win32_get_save_dir(save_dir_buf, sizeof(save_dir_buf));
    const std::string save_dir(save_dir_buf);
    const std::string save_path = save_dir + "/SGTA400";

    /* 2a. GTA4RP6C v1 deterministic + v2 container read/write & tamper rejection */
    ::unsetenv("GTA4_SAVE_PORTABLE_RAW");
    ::unsetenv("GTA4_SAVE_CONTAINER_VER");
    uint8_t plain[2053];
    for (size_t i = 0u; i < sizeof(plain); ++i) plain[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
    static const uint8_t kEnt[] = "Y700_PHASED_TEST_ENTROPY";

    uint8_t *v1_a = nullptr, *v1_b = nullptr, *dec = nullptr;
    uint32_t v1_a_len = 0u, v1_b_len = 0u, dec_len = 0u;
    int fb = 0;
    CHECK(gta4_crypt_protect_bytes(plain, sizeof(plain), kEnt, sizeof(kEnt), &v1_a, &v1_a_len) == 0, "v1 protect a");
    CHECK(gta4_crypt_protect_bytes(plain, sizeof(plain), kEnt, sizeof(kEnt), &v1_b, &v1_b_len) == 0, "v1 protect b");
    CHECK(v1_a_len == v1_b_len && std::memcmp(v1_a, "GTA4RP6C", 8u) == 0 &&
          std::memcmp(v1_a, v1_b, v1_a_len) == 0, "v1 deterministic output preserved");
    uint32_t insp_ver = 0u, insp_pt = 0u;
    CHECK(gta4_crypt_inspect_container(v1_a, v1_a_len, &insp_ver, &insp_pt, nullptr, nullptr, nullptr) == 0 &&
          insp_ver == 1u && insp_pt == sizeof(plain), "inspect v1 container");
    CHECK(gta4_crypt_unprotect_bytes(v1_a, v1_a_len, kEnt, sizeof(kEnt), &dec, &dec_len, &fb) == 0 &&
          fb == 0 && dec_len == sizeof(plain) && std::memcmp(dec, plain, sizeof(plain)) == 0,
          "v1 unprotect exact");
    std::free(dec); dec = nullptr;

    uint8_t *v2_a = nullptr;
    uint32_t v2_a_len = 0u;
    CHECK(gta4_crypt_protect_bytes_v2(plain, sizeof(plain), kEnt, sizeof(kEnt),
                                      2u /* TBoGT */, 1735300000123ULL, &v2_a, &v2_a_len) == 0,
          "v2 protect");
    CHECK(v2_a_len == v1_a_len + 16u && std::memcmp(v2_a, "GTA4RP6C", 8u) == 0, "v2 header +16B");
    uint32_t v2_ver = 0u, v2_pt = 0u, v2_crc = 0u, v2_ep = 0u;
    uint64_t v2_ts = 0ULL;
    CHECK(gta4_crypt_inspect_container(v2_a, v2_a_len, &v2_ver, &v2_pt, &v2_crc, &v2_ep, &v2_ts) == 0 &&
          v2_ver == 2u && v2_pt == sizeof(plain) && v2_crc != 0u &&
          v2_ep == 2u && v2_ts == 1735300000123ULL, "inspect v2 metadata");
    CHECK(gta4_crypt_unprotect_bytes(v2_a, v2_a_len, kEnt, sizeof(kEnt), &dec, &dec_len, &fb) == 0 &&
          fb == 0 && dec_len == sizeof(plain) && std::memcmp(dec, plain, sizeof(plain)) == 0,
          "v2 unprotect exact");
    std::free(dec); dec = nullptr;

    /* Tamper v2 episode metadata byte (offset 20) -> HMAC must reject */
    v2_a[20] ^= 0x01u;
    CHECK(gta4_crypt_unprotect_bytes(v2_a, v2_a_len, kEnt, sizeof(kEnt), &dec, &dec_len, &fb) != 0,
          "v2 metadata tamper rejected by HMAC");
    std::free(v1_a);
    std::free(v1_b);
    std::free(v2_a);

    /* Also test GTA4_SAVE_CONTAINER_VER=2 via Win32 CryptProtectData -> CryptUnprotectData */
    ::setenv("GTA4_SAVE_CONTAINER_VER", "2", 1);
    gta4_trilogy_set_episode(GTA4_EPISODE_TLAD);
    uint8_t *v2_env = nullptr;
    uint32_t v2_env_len = 0u;
    CHECK(gta4_crypt_protect_bytes(plain, sizeof(plain), nullptr, 0u, &v2_env, &v2_env_len) == 0,
          "GTA4_SAVE_CONTAINER_VER=2 protect");
    CHECK(gta4_crypt_inspect_container(v2_env, v2_env_len, &v2_ver, nullptr, nullptr, &v2_ep, nullptr) == 0 &&
          v2_ver == 2u && v2_ep == 1u, "env v2 episode==TLAD");
    CHECK(gta4_crypt_unprotect_bytes(v2_env, v2_env_len, nullptr, 0u, &dec, &dec_len, &fb) == 0 &&
          dec_len == sizeof(plain) && std::memcmp(dec, plain, sizeof(plain)) == 0, "env v2 unprotect");
    std::free(dec);
    std::free(v2_env);
    ::unsetenv("GTA4_SAVE_CONTAINER_VER");
    gta4_trilogy_set_episode(GTA4_EPISODE_IV);

    /* 2b. Rolling 5-backup rotation (.bak.1..5) & multi-tier ordered recovery */
    std::vector<uint8_t *> enc_gens(8, nullptr);
    std::vector<uint32_t>  enc_lens(8, 0u);
    for (uint32_t g = 1u; g <= 7u; ++g) {
        uint8_t gbuf[256];
        std::memset(gbuf, static_cast<int>(g), sizeof(gbuf));
        CHECK(gta4_crypt_protect_bytes_v2(gbuf, sizeof(gbuf), nullptr, 0u, 0u, g * 1000ULL,
                                          &enc_gens[g], &enc_lens[g]) == 0, "encrypt gen");
        CHECK(gta4_atomic_write_file(save_path.c_str(), enc_gens[g], enc_lens[g]) == 0,
              "atomic write gen");
    }

    auto read_gen_at = [](const std::string &p) -> int {
        std::string raw = read_file_str(p);
        if (raw.empty()) return -1;
        uint8_t *pt = nullptr;
        uint32_t pt_len = 0u;
        int fb_unused = 0;
        if (gta4_crypt_unprotect_bytes(reinterpret_cast<const uint8_t *>(raw.data()),
                                       static_cast<uint32_t>(raw.size()),
                                       nullptr, 0u, &pt, &pt_len, &fb_unused) != 0 ||
            pt_len != 256u) {
            return -2;
        }
        int g = pt[0];
        std::free(pt);
        return g;
    };

    CHECK(read_gen_at(save_path) == 7, "target == gen 7");
    CHECK(read_gen_at(save_path + ".bak.1") == 6, ".bak.1 == gen 6");
    CHECK(read_gen_at(save_path + ".bak.2") == 5, ".bak.2 == gen 5");
    CHECK(read_gen_at(save_path + ".bak.3") == 4, ".bak.3 == gen 4");
    CHECK(read_gen_at(save_path + ".bak.4") == 3, ".bak.4 == gen 3");
    CHECK(read_gen_at(save_path + ".bak.5") == 2, ".bak.5 == gen 2");
    struct stat st_bak6{};
    CHECK(::stat((save_path + ".bak.6").c_str(), &st_bak6) != 0, "capped at 5 backups (.bak.6 absent)");

    /* Create legacy .bak (gen 1) and orphaned .tmp.999999.1.1 to test FindFirstFileA filtering */
    {
        FILE *lfp = std::fopen((save_path + ".bak").c_str(), "wb");
        CHECK(lfp != nullptr, "create legacy .bak");
        std::fwrite(enc_gens[1], 1u, enc_lens[1], lfp);
        std::fclose(lfp);

        FILE *tfp = std::fopen((save_path + ".tmp.999999.1.1").c_str(), "wb");
        CHECK(tfp != nullptr, "create sidecar .tmp.999999.1.1");
        std::fwrite("TMP", 1u, 3u, tfp);
        std::fclose(tfp);
    }

    /* Enumerate save directory via Win32 FindFirstFileA / FindNextFileA -> ONLY SGTA400 visible! */
    {
        std::string wild = save_dir + "/*";
        uint32_t g_wild = gta4_guest_strdup(wild.c_str());
        uint32_t g_ffd  = gta4_heap_alloc(320u, 1);
        uint32_t f_args[2] = { g_wild, g_ffd };
        uint32_t hfind = call_stdcall(c, "KERNEL32.dll", "FindFirstFileA", f_args, 2u);
        CHECK(hfind != 0xFFFFFFFFu, "FindFirstFileA save_dir");
        std::vector<std::string> seen;
        do {
            char fname[260];
            gta4_read_cstr(g_ffd + 44u, fname, sizeof(fname));
            if (std::strcmp(fname, ".") != 0 && std::strcmp(fname, "..") != 0) {
                seen.emplace_back(fname);
            }
            uint32_t n_args[2] = { hfind, g_ffd };
            if (call_stdcall(c, "KERNEL32.dll", "FindNextFileA", n_args, 2u) == 0u) break;
        } while (true);
        (void)call_stdcall(c, "KERNEL32.dll", "FindClose", &hfind, 1u);
        (void)gta4_heap_free(g_wild);
        (void)gta4_heap_free(g_ffd);
        CHECK(seen.size() == 1u && seen[0] == "SGTA400",
              "FindFirstFileA/FindNextFileA hides all .tmp.<digits> and .bak / .bak.1..5 sidecars");
    }

    /* Delete target + .bak.1, corrupt .bak.2 (truncate to 12 bytes) -> must recover gen 4 from .bak.3 */
    ::unlink(save_path.c_str());
    ::unlink((save_path + ".bak.1").c_str());
    CHECK(::truncate((save_path + ".bak.2").c_str(), 12) == 0, "truncate .bak.2");
    CHECK(gta4_atomic_recover_file(save_path.c_str()) == 1, "recover from .bak.3");
    CHECK(read_gen_at(save_path) == 4, "recovered gen 4 from .bak.3");

    /* Delete target + .bak.3 + .bak.4 -> must recover gen 2 from .bak.5 */
    ::unlink(save_path.c_str());
    ::unlink((save_path + ".bak.3").c_str());
    ::unlink((save_path + ".bak.4").c_str());
    CHECK(gta4_atomic_recover_file(save_path.c_str()) == 1, "recover from .bak.5");
    CHECK(read_gen_at(save_path) == 2, "recovered gen 2 from .bak.5");

    /* Delete target + .bak.5 -> must recover gen 1 from legacy .bak */
    ::unlink(save_path.c_str());
    ::unlink((save_path + ".bak.5").c_str());
    CHECK(gta4_atomic_recover_file(save_path.c_str()) == 1, "recover from legacy .bak");
    CHECK(read_gen_at(save_path) == 1, "recovered gen 1 from legacy .bak");

    for (uint32_t g = 1u; g <= 7u; ++g) std::free(enc_gens[g]);

    /* 2c. Verify Y700 / Adreno (TM) 840 / Snapdragon 8 Elite Gen 5 / 4608 MHz debranding */
    {
        uint32_t g_in  = gta4_guest_strdup("%LOCALAPPDATA%");
        uint32_t g_out = gta4_heap_alloc(260u, 1);
        uint32_t e_args[3] = { g_in, g_out, 260u };
        CHECK(call_stdcall(c, "KERNEL32.dll", "ExpandEnvironmentStringsA", e_args, 3u) > 0u,
              "ExpandEnvironmentStringsA");
        char expanded[260];
        gta4_read_cstr(g_out, expanded, sizeof(expanded));
        CHECK(std::strcmp(expanded, "C:\\Users\\Y700\\AppData\\Local") == 0,
              "ExpandEnvironmentStringsA -> C:\\Users\\Y700\\AppData\\Local");

        uint32_t sh_args[5] = { 0u, 0x1Cu /* CSIDL_LOCAL_APPDATA */, 0u, 0u, g_out };
        CHECK(call_stdcall(c, "SHELL32.dll", "SHGetFolderPathA", sh_args, 5u) == 0u, "SHGetFolderPathA");
        gta4_read_cstr(g_out, expanded, sizeof(expanded));
        CHECK(std::strcmp(expanded, "C:\\Users\\Y700\\AppData\\Local") == 0,
              "SHGetFolderPathA -> C:\\Users\\Y700\\AppData\\Local");

        uint32_t g_wsa = gta4_heap_alloc(400u, 1);
        uint32_t wsa_args[2] = { 0x0202u, g_wsa };
        CHECK(call_stdcall(c, "WS2_32.dll", "Ordinal_115", wsa_args, 2u) == 0u, "WSAStartup");
        char wsa_desc[256];
        gta4_read_cstr(g_wsa + 4u, wsa_desc, sizeof(wsa_desc));
        CHECK(std::strcmp(wsa_desc, "Y700 Offline WinSock2") == 0, "WSAStartup -> Y700 Offline WinSock2");

        uint32_t hn_args[2] = { g_out, 260u };
        CHECK(call_stdcall(c, "WS2_32.dll", "gethostname", hn_args, 2u) == 0u, "gethostname");
        gta4_read_cstr(g_out, expanded, sizeof(expanded));
        CHECK(std::strcmp(expanded, "y700-tablet") == 0, "gethostname -> y700-tablet");

        /* DXGI Adapter GetDesc -> "Adreno (TM) 840", VendorId=0x5143, DeviceId=0x44050A31 */
        uint32_t g_riid = gta4_heap_alloc(16u, 1);
        uint32_t g_pp   = gta4_heap_alloc(4u, 1);
        uint32_t dx_args[2] = { g_riid, g_pp };
        CHECK(call_stdcall(c, "dxgi.dll", "CreateDXGIFactory", dx_args, 2u) == 0u, "CreateDXGIFactory");
        uint32_t fac_va = rd32(g_pp);
        uint32_t g_adp_pp = gta4_heap_alloc(4u, 1);
        uint32_t ea_args[2] = { 0u, g_adp_pp };
        CHECK(call_thiscall_stdcall_com(c, fac_va, 7u, ea_args, 2u) == 0u, "IDXGIAdapter EnumAdapters");
        uint32_t adp_va = rd32(g_adp_pp);
        uint32_t g_desc = gta4_heap_alloc(300u, 1);
        CHECK(call_thiscall_stdcall_com(c, adp_va, 8u, &g_desc, 1u) == 0u, "IDXGIAdapter GetDesc");
        char gpu_name[128];
        gta4_read_wstr_utf8(g_desc, gpu_name, sizeof(gpu_name));
        CHECK(std::strcmp(gpu_name, "Adreno (TM) 840") == 0, "DXGI description == Adreno (TM) 840");
        CHECK(rd32(g_desc + 256u) == 0x5143u && rd32(g_desc + 260u) == 0x44050A31u,
              "DXGI VendorId==0x5143 & DeviceId==0x44050A31");

        /* POWRPROF CallNtPowerInformation -> 4608 MHz */
        uint32_t g_pinfo = gta4_heap_alloc(192u, 1);
        uint32_t pi_args[5] = { 11u, 0u, 0u, g_pinfo, 192u };
        CHECK(call_stdcall(c, "POWRPROF.dll", "CallNtPowerInformation", pi_args, 5u) == 0u,
              "CallNtPowerInformation");
        CHECK(rd32(g_pinfo + 4u) == 4608u, "POWRPROF MaxMhz == 4608");

        (void)gta4_heap_free(g_pinfo);
        (void)gta4_heap_free(g_desc);
        (void)gta4_heap_free(g_adp_pp);
        (void)gta4_heap_free(g_pp);
        (void)gta4_heap_free(g_riid);
        (void)gta4_heap_free(g_wsa);
        (void)gta4_heap_free(g_out);
        (void)gta4_heap_free(g_in);
    }

    std::printf("[PASS] 2. Rolling 5-backup atomic save recovery, GTA4RP6C v1/v2 & Y700/Adreno 840 debranding\n");
    return 0;
}

static int test_font_3k_16x10_and_minigame_sco_bits() {
    /* 3a. 3K 8.8" 16:10 font wrapping & line_h_norm == (36.0f * scale_y) / 1080.0f */
    char fpak[512], mbin[512];
    CHECK(find_repo_asset("build/assets/rp6_fonts.pak", fpak, sizeof(fpak)) &&
          find_repo_asset("build/assets/rp6_font_metrics.bin", mbin, sizeof(mbin)),
          "locate rp6_fonts.pak & rp6_font_metrics.bin");
    CHECK(gta4_font_init_from_files(fpak, mbin) == 0 && gta4_font_is_ready(),
          "gta4_font_init_from_files");

    static const uint16_t kLongSub[] = {
        0x5C3C, 0x79D1, 0xFF0C, 0x6211, 0x4EEC, 0x53BB, 0x6253, 0x4FDD, 0x9F84, 0x7403,
        '~', 'n', '~',
        'L', 'e', 't', '\'', 's', ' ', 'g', 'o', ' ', 'b', 'o', 'w', 'l', 'i', 'n', 'g',
        ' ', 'a', 't', ' ', 'M', 'e', 'm', 'o', 'r', 'y', ' ', 'L', 'a', 'n', 'e', 's', '!', 0
    };
    const float test_scales[3] = { 0.48f, 1.00f, 1.25f };
    const int test_res[2][2] = { { 3040, 1904 }, { 1520, 952 } };
    for (float sy : test_scales) {
        for (const auto &wh : test_res) {
            gta4_wrap_params_t wp{};
            wp.min_x = 0.0f;
            wp.max_x = 1.0f;
            wp.scale_x = 0.48f;
            wp.scale_y = sy;
            wp.is_subtitle = 1;
            gta4_wrapped_lines_t lines{};
            CHECK(gta4_font_wrap_utf16(kLongSub, 64u, &wp, wh[0], wh[1], &lines) == 0,
                  "gta4_font_wrap_utf16 3K 16:10");
            CHECK(lines.line_count >= 2u, "multi-line wrap produced >=2 lines");
            const float expected_line_h = (36.0f * sy) / 1080.0f;
            const float expected_total_h = static_cast<float>(lines.line_count) * expected_line_h;
            CHECK(std::fabs(lines.total_height_norm - expected_total_h) < 1e-6f,
                  "line_h_norm == (36.0f * scale_y) / 1080.0f decoupled from 3D/3K screen_h");
            CHECK(lines.max_line_width_norm <= (0.94f - 0.06f) + 1e-4f,
                  "8.8-inch 16:10 subtitle span respected");
        }
    }

    gta4_pill_backdrop_t pill{};
    gta4_font_compute_pill_rect(0.001f, 0.001f, 0.999f, 0.999f, 0xFFFFFFFFu, 3040, 1904, &pill);
    CHECK(pill.x * 3040.0f >= 28.0f - 1e-3f && pill.y * 1904.0f >= 28.0f - 1e-3f,
          "pill backdrop enforces >=28px corner inset at 3040x1904");
    CHECK(pill.contrast_ratio >= 7.0f, "pill WCAG contrast >= 7.0");

    /* 3b. Real trilogy 6-minigame .sco classifier & g_touch_context_word bits 48..51 */
    struct MinigameCase {
        const char *sco_file;
        const char *stem;
        uint32_t    expected_id;
    };
    static const MinigameCase kCases[6] = {
        { "tenpinbowl.sco",    "tenpinbowl",    GTA4_MINIGAME_BOWLING },
        { "pool_game.sco",     "pool_game",     GTA4_MINIGAME_POOL },
        { "darts.sco",         "darts",         GTA4_MINIGAME_DARTS },
        { "golf.sco",          "golf",          GTA4_MINIGAME_GOLF },
        { "arm_wrestling.sco", "arm_wrestling", GTA4_MINIGAME_ARM_WRESTLING },
        { "dancing.sco",       "dancing",       GTA4_MINIGAME_CLUB_DANCE },
    };
    for (const auto &mc : kCases) {
        CHECK(gta4_classify_minigame_sco(mc.sco_file) == mc.expected_id, "classify .sco filename");
        CHECK(gta4_classify_minigame_sco(mc.stem) == mc.expected_id, "classify scrThread stem");
    }
    static const char *const kNonMinigames[] = {
        nullptr, "", "main.sco", "roman1", "bowl_trigger.sco", "bowling_lane.sco",
        "pool_table.sco", "darts_launcher.sco", "darts_trigger.sco", "golf_launcher.sco",
        "e1armwrestleblips.sco", "ambnightclubm92.sco"
    };
    for (const char *nm : kNonMinigames) {
        CHECK(gta4_classify_minigame_sco(nm) == GTA4_MINIGAME_NONE,
              "non-minigame / trigger scripts return GTA4_MINIGAME_NONE");
    }

    /* Populate guest memory to exercise update_touch_context_snapshot() end-to-end */
    CHECK(gta4_mem_commit(0x01930000u, 0x00C20000u, GTA4_PROT_RW) == 0,
          "commit guest globals for touch context test");
    wr32(0x01933688u, 0x61A90B24u); /* GTA4_VA_EXE_SENTINEL */
    wr32(0x01B66FD4u, 2u);          /* Episode = TBoGT (bits 4..5) */
    wr32(0x019C6F14u, 0u);          /* PlayerInFocus = 0 */

    uint32_t pinfo_va = gta4_heap_alloc(0x600u, 1);
    uint32_t ped_va   = gta4_heap_alloc(0x1000u, 1);
    uint32_t scr_cur  = gta4_heap_alloc(0x100u, 1);
    uint32_t scr_arr  = gta4_heap_alloc(16u, 1);
    uint32_t scr_bg   = gta4_heap_alloc(0x100u, 1);
    uint32_t scr_mg   = gta4_heap_alloc(0x100u, 1);
    CHECK(pinfo_va && ped_va && scr_cur && scr_arr && scr_bg && scr_mg, "guest structs alloc");

    wr32(0x01B38808u, pinfo_va);
    wr32(pinfo_va + 0x598u, ped_va);
    /* Populate CPedInventory slot 1 (Pistol, weapon id 7) so bits 20..47 are non-trivial */
    wr32(ped_va + 0x2B0u, 1u);
    wr32(ped_va + 0x2B0u + (1u + 3u) * 12u, 7u);
    wr32(ped_va + 0x2B0u + (3u + 3u) * 12u, 12u);

    wr32(0x025454DCu, 0u);
    wr32(0x024DAF04u, 0u);
    wr16(0x024DAF08u, 0u);
    gta4_fixes_refresh_touch_context_now();
    const uint64_t baseline_word  = gta4_fixes_get_touch_context_word();
    const uint64_t baseline_low48 = baseline_word & 0x0000FFFFFFFFFFFFULL;
    CHECK(baseline_low48 != 0ULL && ((baseline_word >> 48) & 0xFULL) == 0ULL,
          "baseline touch context low48 populated & minigame==0");

    /* Path A: active via scrThread::sm_CurrentThread (0x025454DC) */
    for (const auto &mc : kCases) {
        std::memset(GTA4_PTR(scr_cur), 0, 0x100u);
        wr32(scr_cur + 0x04u, 100u + mc.expected_id);
        wr32(scr_cur + 0x0Cu, 0u);
        std::strncpy(static_cast<char *>(GTA4_PTR(scr_cur + 0x70u)), mc.stem, 23u);
        wr32(0x025454DCu, scr_cur);
        gta4_fixes_refresh_touch_context_now();
        uint64_t w = gta4_fixes_get_touch_context_word();
        CHECK(((w >> 48) & 0xFULL) == mc.expected_id, "sm_CurrentThread bits 48..51 match");
        CHECK((w & 0x0000FFFFFFFFFFFFULL) == baseline_low48,
              "bits 0..47 completely preserved when writing bits 48..51");
    }

    /* Path B: Present-time realistic state (0x025454DC == 0, thread in sm_Threads with m_State == 1) */
    wr32(0x025454DCu, 0u);
    wr32(scr_bg + 0x04u, 1u);
    wr32(scr_bg + 0x0Cu, 1u);
    std::strcpy(static_cast<char *>(GTA4_PTR(scr_bg + 0x70u)), "main");
    wr32(scr_arr + 0u, scr_bg);
    wr32(scr_arr + 4u, scr_mg);
    wr32(0x024DAF04u, scr_arr);
    wr16(0x024DAF08u, 2u);

    for (const auto &mc : kCases) {
        std::memset(GTA4_PTR(scr_mg), 0, 0x100u);
        wr32(scr_mg + 0x04u, 200u + mc.expected_id);
        wr32(scr_mg + 0x0Cu, 1u); /* state=1 (WAIT(0) between frames) */
        std::strncpy(static_cast<char *>(GTA4_PTR(scr_mg + 0x70u)), mc.stem, 23u);
        gta4_fixes_refresh_touch_context_now();
        uint64_t w = gta4_fixes_get_touch_context_word();
        CHECK(((w >> 48) & 0xFULL) == mc.expected_id, "sm_Threads WAIT(0) bits 48..51 match");
        CHECK((w & 0x0000FFFFFFFFFFFFULL) == baseline_low48, "sm_Threads preserves bits 0..47");
    }

    /* Killed thread (m_State == 2) must NOT report active minigame */
    wr32(scr_mg + 0x0Cu, 2u);
    gta4_fixes_refresh_touch_context_now();
    CHECK(((gta4_fixes_get_touch_context_word() >> 48) & 0xFULL) == 0ULL,
          "killed minigame thread clears bits 48..51 back to 0");

    gta4_font_shutdown();
    std::printf("[PASS] 3. 3K 8.8\" 16:10 font scaling & real 6-minigame .sco bits 48..51 verified\n");
    return 0;
}

static int test_stream_trim_and_uuid_cache_heal() {
    /* 4a. Streaming pool MADV_DONTNEED trim */
    gta4_stream_stats_t s0{}, s1{};
    gta4_stream_get_stats(&s0);
    uint32_t b0 = gta4_stream_alloc(192u * 1024u, 0);
    uint32_t p0 = gta4_stream_alloc(64u, 1);
    uint32_t b1 = gta4_stream_alloc(192u * 1024u, 0);
    uint32_t p1 = gta4_stream_alloc(64u, 1);
    CHECK(b0 && p0 && b1 && p1, "stream allocs");
    std::memset(GTA4_PTR(b0), 0xA5, 192u * 1024u);
    std::memset(GTA4_PTR(b1), 0x5A, 192u * 1024u);
    CHECK(gta4_stream_free(b0) == 1 && gta4_stream_free(b1) == 1, "stream frees");
    uint64_t reclaimed = gta4_stream_trim_free_pages();
    gta4_stream_get_stats(&s1);
    CHECK(reclaimed > 0ULL &&
          s1.dontneed_calls > s0.dontneed_calls &&
          (s1.dontneed_bytes - s0.dontneed_bytes) >= reclaimed,
          "gta4_stream_trim_free_pages MADV_DONTNEED updates dontneed_calls/bytes");
    (void)gta4_stream_free(p0);
    (void)gta4_stream_free(p1);

    /* 4b. .g4spv / .g4vk / VkPipelineCache UUID mismatch & one-shot GTA4_QA_SIMULATE_UUID_MISMATCH=1 */
    char tmpl[] = "/tmp/gta4_d12_uuid_XXXXXX";
    char *cdir_raw = ::mkdtemp(tmpl);
    CHECK(cdir_raw != nullptr, "mkdtemp uuid cache sandbox");
    const std::string cdir(cdir_raw);

    gta4::vk_cache_guard::G4CacheIdentity id{};
    id.translator_abi = 8u;
    id.vendor_id      = 0x5143u;
    id.device_id      = 0x44050A31u;
    id.driver_version = 0x8034A01Fu;
    for (uint32_t i = 0u; i < 16u; ++i) id.pipeline_cache_uuid[i] = static_cast<uint8_t>(0xA0u + i);

    auto seed_caches = [&](const gta4::vk_cache_guard::G4CacheIdentity &src) {
        uint8_t spv_hdr[56]{};
        const uint32_t spv_magic = 0x56505334u, ver1 = 1u, zero = 0u;
        std::memcpy(spv_hdr + 0u,  &spv_magic, 4u);
        std::memcpy(spv_hdr + 4u,  &ver1, 4u);
        std::memcpy(spv_hdr + 8u,  &src.translator_abi, 4u);
        std::memcpy(spv_hdr + 12u, &zero, 4u);
        std::memcpy(spv_hdr + 16u, &src.vendor_id, 4u);
        std::memcpy(spv_hdr + 20u, &src.device_id, 4u);
        std::memcpy(spv_hdr + 24u, &src.driver_version, 4u);
        std::memcpy(spv_hdr + 32u, src.pipeline_cache_uuid, 16u);
        FILE *f1 = std::fopen((cdir + "/shaders_v1.g4spv").c_str(), "wb");
        std::fwrite(spv_hdr, 1u, sizeof(spv_hdr), f1);
        std::fclose(f1);

        FILE *fw = std::fopen((cdir + "/shaders_v1.g4spv.wal").c_str(), "wb");
        std::fwrite("4WAL", 1u, 4u, fw);
        std::fclose(fw);

        uint8_t vk_hdr[64]{};
        const uint32_t vk_magic = 0x4B563447u, lay2 = 2u;
        std::memcpy(vk_hdr + 0u,  &vk_magic, 4u);
        std::memcpy(vk_hdr + 4u,  &ver1, 4u);
        std::memcpy(vk_hdr + 8u,  &src.translator_abi, 4u);
        std::memcpy(vk_hdr + 12u, &lay2, 4u);
        std::memcpy(vk_hdr + 16u, &src.vendor_id, 4u);
        std::memcpy(vk_hdr + 20u, &src.device_id, 4u);
        std::memcpy(vk_hdr + 24u, &src.driver_version, 4u);
        std::memcpy(vk_hdr + 32u, src.pipeline_cache_uuid, 16u);
        FILE *f2 = std::fopen((cdir + "/gta4_vk_recipes_v1.g4vk").c_str(), "wb");
        std::fwrite(vk_hdr, 1u, sizeof(vk_hdr), f2);
        std::fclose(f2);

        uint8_t pso_hdr[32]{};
        const uint32_t hlen = 32u;
        std::memcpy(pso_hdr + 0u,  &hlen, 4u);
        std::memcpy(pso_hdr + 4u,  &ver1, 4u);
        std::memcpy(pso_hdr + 8u,  &src.vendor_id, 4u);
        std::memcpy(pso_hdr + 12u, &src.device_id, 4u);
        std::memcpy(pso_hdr + 16u, src.pipeline_cache_uuid, 16u);
        FILE *f3 = std::fopen((cdir + "/gta4_vk_pso_v7.cache").c_str(), "wb");
        std::fwrite(pso_hdr, 1u, sizeof(pso_hdr), f3);
        std::fclose(f3);
    };

    seed_caches(id);
    CHECK(gta4::vk_cache_guard::validate_or_heal_cache_dir(cdir.c_str(), id, false) == 0u,
          "matching cache identity preserved");

    /* Real driver/UUID OTA mismatch -> all 3 files + WAL purged */
    auto ota_id = id;
    ota_id.pipeline_cache_uuid[15] ^= 0x01u;
    CHECK(gta4::vk_cache_guard::validate_or_heal_cache_dir(cdir.c_str(), ota_id, false) == 3u,
          "UUID mismatch purges .g4spv, .g4vk, and VkPipelineCache");
    struct stat st_wal{};
    CHECK(::stat((cdir + "/shaders_v1.g4spv.wal").c_str(), &st_wal) != 0,
          "UUID mismatch also purges .g4spv.wal");

    /* One-shot GTA4_QA_SIMULATE_UUID_MISMATCH=1 self-healing */
    seed_caches(id);
    gta4::vk_cache_guard::reset_qa_simulate_uuid_mismatch_for_test();
    ::setenv("GTA4_QA_SIMULATE_UUID_MISMATCH", "1", 1);
    bool sim1 = gta4::vk_cache_guard::consume_qa_simulate_uuid_mismatch();
    CHECK(sim1, "first consume_qa_simulate_uuid_mismatch fires");
    CHECK(gta4::vk_cache_guard::validate_or_heal_cache_dir(cdir.c_str(), id, sim1) == 3u,
          "simulated UUID mismatch purges caches");

    /* Rebuild with real UUID -> second check in same process must NOT purge (one-shot!) */
    seed_caches(id);
    bool sim2 = gta4::vk_cache_guard::consume_qa_simulate_uuid_mismatch();
    CHECK(!sim2, "second consume_qa_simulate_uuid_mismatch is false (one-shot)");
    CHECK(gta4::vk_cache_guard::validate_or_heal_cache_dir(cdir.c_str(), id, sim2) == 0u,
          "rebuilt cache survives subsequent load in same process");
    ::unsetenv("GTA4_QA_SIMULATE_UUID_MISMATCH");

    std::printf("[PASS] 4. Stream MADV_DONTNEED trim & one-shot UUID mismatch cache self-healing verified\n");
    return 0;
}

} /* namespace */

int main(int argc, char **argv) {
    const char *crash_json_out = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--crash-json-out") == 0 && (i + 1) < argc) {
            crash_json_out = argv[++i];
        }
    }

    /* Pre-init trim call must safely return 0 (simulates early Android onTrimMemory) */
    CHECK(gta4_stream_trim_free_pages() == 0ULL, "pre-init gta4_stream_trim_free_pages safe");

    if (test_crash_handler_altstack_and_probe(crash_json_out) != 0) return 1;

    CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    CHECK(gta4_tls_init() == 0, "gta4_tls_init");
    CHECK(gta4_sched_init() == 0, "gta4_sched_init");
    CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    gta4_register_all_shims();

    uint32_t stack_bottom = 0u;
    uint32_t stack_top    = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va       = gta4_tib_alloc(1000u, stack_top, stack_bottom);
    CHECK(stack_top != 0u && tib_va != 0u, "main stack & tib alloc");

    CPU cpu{};
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    if (test_rolling_5bak_crypt_v1_v2_and_debrand(&cpu) != 0) return 1;
    if (test_font_3k_16x10_and_minigame_sco_bits() != 0) return 1;
    if (test_stream_trim_and_uuid_cache_heal() != 0) return 1;

    gta4_win32_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    /* Post-shutdown trim call must also safely return 0 */
    CHECK(gta4_stream_trim_free_pages() == 0ULL, "post-shutdown gta4_stream_trim_free_pages safe");

    std::printf("=== ALL MD.1.2 OPS_CRASH_SAVE_FONT TESTS PASSED ===\n");
    return 0;
}
