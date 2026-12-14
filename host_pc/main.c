/*
 * host_pc/main.c
 *
 * Desktop PC / headless bring-up host for gta4-recomp.
 * Usage: gta4_host [--trace] [--rp6-sim] [--max-frames N] [--episode=iv|tlad|tbogt]
 *                  [--ui-scale=original|default|large] [--headless]
 *                  [--dump-frame N out.ppm ...] [--input-script "..."]
 *                  [--report-json out.json] [--docs-dir DIR] [--writable-dir DIR]
 *                  <path-to-GTAIV-dir>
 */
#define _GNU_SOURCE
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/d3d9_bridge/rp6_glyphs.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/win32/win32_common.h"
#include "../runtime/audio/audio_backend.h"
#include "../runtime/video/binkw32_shim.h"
#include "../runtime/input/sdl_rp6_input.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
#include <ucontext.h>
#define GTA4_PROF_MAX_SAMPLES 1048576u
static void    *g_prof_pcs[GTA4_PROF_MAX_SAMPLES];
static uint32_t g_prof_count = 0;
static char     g_prof_out_path[512] = "";
static CPU     *g_prof_main_cpu = NULL;
static int      g_prof_main_only = 0;
static int      g_prof_render_only = 0;
static uint32_t g_prof_min_frame = 0u;
static int      g_prof_tid_armed = 0;
static timer_t  g_prof_tid_timer;

static void gta4_prof_handler(int sig, siginfo_t *info, void *uctx) {
    (void)sig; (void)info;
    ucontext_t *uc = (ucontext_t *)uctx;
    if (g_prof_main_only && gta4_tls_get_current_cpu() != g_prof_main_cpu) return;
    if (!g_prof_render_only && g_prof_min_frame > 0u && gta4_d3d9_get_frame_count() < g_prof_min_frame) return;
    uint32_t idx = __atomic_fetch_add(&g_prof_count, 1u, __ATOMIC_RELAXED);
    if (idx < GTA4_PROF_MAX_SAMPLES && uc) {
        g_prof_pcs[idx] = (void *)(uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    }
}

void gta4_prof_on_render_frame(uint32_t frame) {
    if (!g_prof_render_only || !g_prof_out_path[0]) return;
    if (frame < g_prof_min_frame) return;
    if (__atomic_exchange_n(&g_prof_tid_armed, 1, __ATOMIC_ACQ_REL) != 0) return;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGPROF;
    sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &g_prof_tid_timer) == 0) {
        struct itimerspec its;
        its.it_interval.tv_sec = 0;
        its.it_interval.tv_nsec = 1000000L; /* 1 kHz */
        its.it_value = its.it_interval;
        timer_settime(g_prof_tid_timer, 0, &its, NULL);
        fprintf(stderr, "[prof] Armed 1 kHz thread-CPU timer on render tid=%d at frame=%u\n",
                (int)sev._sigev_un._tid, frame);
    }
}

static void gta4_prof_dump(void) {
    struct itimerval z;
    memset(&z, 0, sizeof(z));
    setitimer(ITIMER_PROF, &z, NULL);
    if (__atomic_load_n(&g_prof_tid_armed, __ATOMIC_ACQUIRE)) {
        struct itimerspec zs;
        memset(&zs, 0, sizeof(zs));
        timer_settime(g_prof_tid_timer, 0, &zs, NULL);
        timer_delete(g_prof_tid_timer);
        __atomic_store_n(&g_prof_tid_armed, 0, __ATOMIC_RELEASE);
    }
    if (!g_prof_out_path[0]) return;
    uint32_t n = __atomic_load_n(&g_prof_count, __ATOMIC_RELAXED);
    if (n > GTA4_PROF_MAX_SAMPLES) n = GTA4_PROF_MAX_SAMPLES;
    FILE *fp = fopen(g_prof_out_path, "w");
    if (!fp) return;
    g_prof_out_path[0] = '\0';
    fprintf(fp, "# total_samples=%u\n", n);
    for (uint32_t i = 0; i < n; ++i) {
        Dl_info dli;
        if (dladdr(g_prof_pcs[i], &dli)) {
            if (dli.dli_sname) {
                fprintf(fp, "%s\n", dli.dli_sname);
            } else if (dli.dli_fname) {
                const char *bn = strrchr(dli.dli_fname, '/');
                bn = bn ? (bn + 1) : dli.dli_fname;
                fprintf(fp, "%s+0x%llx\n", bn,
                        (unsigned long long)((uintptr_t)g_prof_pcs[i] - (uintptr_t)dli.dli_fbase));
            } else {
                fprintf(fp, "0x%llx\n", (unsigned long long)(uintptr_t)g_prof_pcs[i]);
            }
        } else {
            fprintf(fp, "0x%llx\n", (unsigned long long)(uintptr_t)g_prof_pcs[i]);
        }
    }
    fclose(fp);
}

static void gta4_install_profiler_if_enabled(void) {
    const char *out = getenv("GTA4_PROFILE_OUT");
    if (!out || !out[0]) return;
    const char *mo = getenv("GTA4_PROFILE_MAIN_ONLY");
    if (mo && mo[0] == '1') g_prof_main_only = 1;
    const char *ro = getenv("GTA4_PROFILE_RENDER_ONLY");
    if (ro && ro[0] == '1') g_prof_render_only = 1;
    const char *mf = getenv("GTA4_PROFILE_MIN_FRAME");
    if (mf && mf[0]) g_prof_min_frame = (uint32_t)strtoul(mf, NULL, 10);
    snprintf(g_prof_out_path, sizeof(g_prof_out_path), "%s", out);
    atexit(gta4_prof_dump);
    struct sigaction sp;
    memset(&sp, 0, sizeof(sp));
    sp.sa_sigaction = gta4_prof_handler;
    sp.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sp.sa_mask);
    sigaction(SIGPROF, &sp, NULL);
    if (!g_prof_render_only) {
        struct itimerval it;
        it.it_interval.tv_sec = 0;
        it.it_interval.tv_usec = 1000;
        it.it_value = it.it_interval;
        setitimer(ITIMER_PROF, &it, NULL);
    }
    fprintf(stderr, "[prof] Enabled 1 kHz SIGPROF PC profiler (render_only=%d min_frame=%u) -> %s\n",
            g_prof_render_only, g_prof_min_frame, g_prof_out_path);
}
#else
static void gta4_install_profiler_if_enabled(void) {}
#endif

static void gta4_crash_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    const char *sname = (sig == SIGSEGV) ? "SIGSEGV" :
                        (sig == SIGBUS)  ? "SIGBUS"  :
                        (sig == SIGILL)  ? "SIGILL"  :
                        (sig == SIGFPE)  ? "SIGFPE"  : "SIGNAL";
    uintptr_t fault = info ? (uintptr_t)info->si_addr : 0;
    uintptr_t base  = (uintptr_t)g_gta4_mem_base;

    char msg[512];
    int len = 0;
    if (base != 0 && fault >= base && (fault - base) < (uintptr_t)GTA4_MEM_WINDOW_SIZE) {
        uint32_t guest_va = (uint32_t)(fault - base);
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx -> guest_va=0x%08X\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base, guest_va);
    } else {
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx (outside 4 GiB guest window)\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base);
    }
    if (len > 0) (void)write(STDERR_FILENO, msg, (size_t)len);

    const CPU *cur_cpu = gta4_tls_get_current_cpu();
    gta4_dispatch_dump_crash_info(STDERR_FILENO, cur_cpu);

#if !defined(__ANDROID__)
    void *bt[32];
    int n = backtrace(bt, 32);
    if (n > 0) {
        const char *hdr = "[CRASH] Native backtrace:\n";
        (void)write(STDERR_FILENO, hdr, strlen(hdr));
        backtrace_symbols_fd(bt, n, STDERR_FILENO);
    }
#endif
    _exit(128 + sig);
}

static void gta4_install_crash_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = gta4_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

static void try_load_rp6_assets(const char *game_dir) {
    if (game_dir && game_dir[0]) {
        char whm_path[1024], custom_path[1024];
        snprintf(whm_path, sizeof(whm_path), "%s/plugins/GTA4.CHS/whm_table.dat", game_dir);
        snprintf(custom_path, sizeof(custom_path), "%s/plugins/GTA4.CHS/custom_translations.json", game_dir);
        (void)gta4_font_load_chs_tables(whm_path, custom_path);
    }
    const char *asset_dirs[] = {
        "build/assets",
        "../build/assets",
        "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/assets",
        NULL
    };
    for (int i = 0; asset_dirs[i]; ++i) {
        char fpak[1024], mbin[1024], bpak[1024];
        snprintf(fpak, sizeof(fpak), "%s/rp6_fonts.pak", asset_dirs[i]);
        snprintf(mbin, sizeof(mbin), "%s/rp6_font_metrics.bin", asset_dirs[i]);
        snprintf(bpak, sizeof(bpak), "%s/rp6_buttons.pak", asset_dirs[i]);
        if (access(fpak, R_OK) == 0 && access(mbin, R_OK) == 0) {
            (void)gta4_font_init_from_files(fpak, mbin);
            (void)gta4_rp6_load_fonts_pak(fpak);
            if (access(bpak, R_OK) == 0) {
                (void)gta4_rp6_load_buttons_pak(bpak);
            }
            return;
        }
    }
}

static char g_report_json_path[1024] = "";
static int  g_report_rp6_sim = 0;
static int  g_report_benchmark = 0;
static int  g_report_frame_pacer = 1;
static gta4_episode_t g_report_episode = GTA4_EPISODE_IV;
static gta4_ui_scale_mode_t g_report_ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
static int  g_report_written = 0;

static void write_rp6_report_json(void) {
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    gta4_prof_dump();
#endif
    if (!g_report_json_path[0] || g_report_written) return;
    g_report_written = 1;

    gta4_d3d9_telemetry_t d3d;
    gta4_d3d9_get_telemetry(&d3d);
    gta4_audio_stats_t aud;
    gta4_audio_get_stats(&aud);
    gta4_bink_stats_t bink;
    gta4_bink_get_stats(&bink);
    gta4_heap_stats_t heap;
    gta4_heap_get_stats(&heap);
    gta4_stream_stats_t strm;
    gta4_stream_get_stats(&strm);

    uint64_t path_lookups = 0, path_hits = 0;
    uint32_t fadv = 0;
    gta4_win32_get_path_cache_stats(&path_lookups, &path_hits, &fadv);

    const char *ep_str = (g_report_episode == GTA4_EPISODE_TLAD)  ? "tlad" :
                         (g_report_episode == GTA4_EPISODE_TBOGT) ? "tbogt" : "iv";
    FILE *fp = fopen(g_report_json_path, "w");
    if (!fp) return;

    fprintf(fp,
            "{\n"
            "  \"rp6_sim\": %s,\n"
            "  \"benchmark\": %s,\n"
            "  \"benchmark_txt_written\": %d,\n"
            "  \"frame_pacer\": %d,\n"
            "  \"episode\": \"%s\",\n"
            "  \"display_mode\": \"1920x1080@60Hz\",\n"
            "  \"fw_mode\": \"%s\",\n"
            "  \"ui_scale_mode\": %d,\n"
            "  \"rp6_fonts_pak_loaded\": %d,\n"
            "  \"rp6_buttons_pak_loaded\": %d,\n"
            "  \"d3d9\": {\n"
            "    \"frames\": %u,\n"
            "    \"avg_fps\": %.2f,\n"
            "    \"avg_frame_ms\": %.3f,\n"
            "    \"avg_cpu_frame_ms\": %.3f,\n"
            "    \"p95_cpu_frame_ms\": %.3f,\n"
            "    \"p99_cpu_frame_ms\": %.3f,\n"
            "    \"cpu_frame_samples\": %u,\n"
            "    \"bench_avg_fps\": %.2f,\n"
            "    \"bench_avg_cpu_frame_ms\": %.3f,\n"
            "    \"bench_p95_cpu_frame_ms\": %.3f,\n"
            "    \"bench_p99_cpu_frame_ms\": %.3f,\n"
            "    \"bench_1pct_low_cpu_ms\": %.3f,\n"
            "    \"rolling_1s_min_fps\": %.2f,\n"
            "    \"state_hit_pct\": %.2f,\n"
            "    \"rp6_modeled_board_watts\": %.3f,\n"
            "    \"rp6_sweetspot_est_fps\": %.2f,\n"
            "    \"bench_cpu_frame_samples\": %u,\n"
            "    \"total_draws\": %u,\n"
            "    \"last_frame_draws\": %u,\n"
            "    \"peak_frame_draws\": %u,\n"
            "    \"peak_frame_num\": %u,\n"
            "    \"textures\": %u,\n"
            "    \"vertex_buffers\": %u,\n"
            "    \"index_buffers\": %u,\n"
            "    \"render_targets\": %u,\n"
            "    \"vertex_shaders\": %u,\n"
            "    \"pixel_shaders\": %u,\n"
            "    \"vertex_decls\": %u,\n"
            "    \"state_calls\": %llu,\n"
            "    \"state_hits\": %llu,\n"
            "    \"const_writes\": %llu,\n"
            "    \"const_skipped\": %llu,\n"
            "    \"const_flushes\": %llu\n"
            "  },\n"
            "  \"audio\": {\n"
            "    \"initialized\": %d,\n"
            "    \"sample_rate\": %d,\n"
            "    \"efx_supported\": %d,\n"
            "    \"eax_reverb_active\": %d,\n"
            "    \"active_secondary_buffers\": %d,\n"
            "    \"xrun_count\": %u,\n"
            "    \"notify_events_fired\": %llu,\n"
            "    \"device_name\": \"%s\"\n"
            "  },\n"
            "  \"bink\": {\n"
            "    \"open_calls\": %u,\n"
            "    \"close_calls\": %u,\n"
            "    \"frames_decoded\": %u,\n"
            "    \"frames_skipped\": %u,\n"
            "    \"audio_frames_decoded\": %llu\n"
            "  },\n"
            "  \"memory\": {\n"
            "    \"heap_committed_bytes\": %llu,\n"
            "    \"heap_free_bytes\": %llu,\n"
            "    \"stream_committed_bytes\": %llu,\n"
            "    \"stream_alloc_bytes\": %llu,\n"
            "    \"stream_peak_bytes\": %llu\n"
            "  },\n"
            "  \"vfs\": {\n"
            "    \"path_lookups\": %llu,\n"
            "    \"path_hits\": %llu,\n"
            "    \"fadvise_willneed\": %u\n"
            "  }\n"
            "}\n",
            g_report_rp6_sim ? "true" : "false",
            g_report_benchmark ? "true" : "false",
            gta4_win32_get_benchmark_txt_written(),
            g_report_frame_pacer,
            ep_str,
            gta4_rp6_get_hw_retro_swap() ? "Retro" : "Xbox",
            (int)g_report_ui_scale,
            gta4_rp6_is_fonts_pak_loaded(),
            gta4_rp6_is_buttons_pak_loaded(),
            d3d.frames, d3d.avg_fps, d3d.avg_frame_ms,
            d3d.avg_cpu_frame_ms, d3d.p95_cpu_frame_ms, d3d.p99_cpu_frame_ms, d3d.cpu_frame_samples,
            d3d.bench_avg_fps, d3d.bench_avg_cpu_frame_ms, d3d.bench_p95_cpu_frame_ms,
            d3d.bench_p99_cpu_frame_ms, d3d.bench_1pct_low_cpu_ms,
            d3d.rolling_1s_min_fps, d3d.state_hit_pct,
            d3d.rp6_modeled_board_watts, d3d.rp6_sweetspot_est_fps,
            d3d.bench_cpu_frame_samples,
            d3d.total_draws, d3d.last_frame_draws, d3d.peak_frame_draws, d3d.peak_frame_num,
            d3d.textures, d3d.vertex_buffers, d3d.index_buffers, d3d.render_targets,
            d3d.vertex_shaders, d3d.pixel_shaders, d3d.vertex_decls,
            (unsigned long long)d3d.state_calls, (unsigned long long)d3d.state_hits,
            (unsigned long long)d3d.const_writes, (unsigned long long)d3d.const_skipped,
            (unsigned long long)d3d.const_flushes,
            aud.initialized, aud.sample_rate, aud.efx_supported, aud.eax_reverb_active,
            aud.active_secondary_buffers, aud.xrun_count,
            (unsigned long long)aud.notify_events_fired, aud.device_name,
            bink.open_calls, bink.close_calls, bink.frames_decoded, bink.frames_skipped,
            (unsigned long long)bink.audio_frames_decoded,
            (unsigned long long)(heap.committed_va - GTA4_HEAP_BASE),
            (unsigned long long)heap.free_bytes,
            (unsigned long long)(strm.committed_va - GTA4_STREAM_POOL_BASE),
            (unsigned long long)strm.alloc_bytes,
            (unsigned long long)strm.peak_bytes,
            (unsigned long long)path_lookups, (unsigned long long)path_hits, fadv);
    fclose(fp);
    fprintf(stderr, "[rp6-sim] Wrote gameplay report -> %s\n", g_report_json_path);
}

int main(int argc, char **argv) {
    const char *game_dir = NULL;
    const char *docs_dir = NULL;
    const char *writable_dir = NULL;
    int trace = 0;
    int headless = 0;
    int rp6_sim = 0;
    int benchmark = 0;
    int benchmark_auto_exit = 1;
    int frame_pacer = -1;
    int boot_verify_only = 0;
    uint32_t max_frames = 0;
    gta4_episode_t episode = GTA4_EPISODE_IV;
    gta4_ui_scale_mode_t ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
    struct { uint32_t frame; const char *path; } dumps[32];
    int num_dumps = 0;
    const char *input_scripts[16];
    int num_scripts = 0;

    const char *env_rep = getenv("GTA4_RP6_REPORT_JSON");
    if (env_rep && env_rep[0]) {
        snprintf(g_report_json_path, sizeof(g_report_json_path), "%s", env_rep);
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) {
            trace = 1;
        } else if (strcmp(argv[i], "--rp6-sim") == 0) {
            rp6_sim = 1;
        } else if (strcmp(argv[i], "--benchmark") == 0) {
            benchmark = 1;
        } else if (strcmp(argv[i], "--no-auto-exit") == 0) {
            benchmark_auto_exit = 0;
        } else if (strcmp(argv[i], "--frame-pacer") == 0 ||
                   strcmp(argv[i], "--frame-pacer=on") == 0 ||
                   strcmp(argv[i], "--frame-pacer=60") == 0) {
            frame_pacer = 1;
        } else if (strcmp(argv[i], "--no-frame-pacer") == 0 ||
                   strcmp(argv[i], "--frame-pacer=off") == 0 ||
                   strcmp(argv[i], "--frame-pacer=0") == 0) {
            frame_pacer = 0;
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
        } else if (strcmp(argv[i], "--boot-verify-only") == 0) {
            boot_verify_only = 1;
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--max-frames=", 13) == 0) {
            max_frames = (uint32_t)strtoul(argv[i] + 13, NULL, 10);
        } else if (strcmp(argv[i], "--episode=tlad") == 0) {
            episode = GTA4_EPISODE_TLAD;
        } else if (strcmp(argv[i], "--episode=tbogt") == 0) {
            episode = GTA4_EPISODE_TBOGT;
        } else if (strcmp(argv[i], "--episode=iv") == 0) {
            episode = GTA4_EPISODE_IV;
        } else if (strcmp(argv[i], "--ui-scale=original") == 0) {
            ui_scale = GTA4_UI_SCALE_ORIGINAL;
        } else if (strcmp(argv[i], "--ui-scale=default") == 0) {
            ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
        } else if (strcmp(argv[i], "--ui-scale=large") == 0) {
            ui_scale = GTA4_UI_SCALE_LARGE;
        } else if (strcmp(argv[i], "--docs-dir") == 0 && i + 1 < argc) {
            docs_dir = argv[++i];
        } else if (strncmp(argv[i], "--docs-dir=", 11) == 0) {
            docs_dir = argv[i] + 11;
        } else if (strcmp(argv[i], "--writable-dir") == 0 && i + 1 < argc) {
            writable_dir = argv[++i];
        } else if (strncmp(argv[i], "--writable-dir=", 15) == 0) {
            writable_dir = argv[i] + 15;
        } else if (strcmp(argv[i], "--report-json") == 0 && i + 1 < argc) {
            snprintf(g_report_json_path, sizeof(g_report_json_path), "%s", argv[++i]);
        } else if (strncmp(argv[i], "--report-json=", 14) == 0) {
            snprintf(g_report_json_path, sizeof(g_report_json_path), "%s", argv[i] + 14);
        } else if (strcmp(argv[i], "--dump-frame") == 0 && i + 2 < argc) {
            uint32_t df = (uint32_t)strtoul(argv[++i], NULL, 10);
            const char *dp = argv[++i];
            if (df > 0 && dp && num_dumps < 32) {
                dumps[num_dumps].frame = df;
                dumps[num_dumps].path  = dp;
                num_dumps++;
            }
        } else if (strcmp(argv[i], "--input-script") == 0 && i + 1 < argc) {
            if (num_scripts < 16) input_scripts[num_scripts++] = argv[++i];
        } else if (strncmp(argv[i], "--input-script=", 15) == 0) {
            if (num_scripts < 16) input_scripts[num_scripts++] = argv[i] + 15;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: %s [--trace] [--rp6-sim] [--benchmark] [--frame-pacer=on|off] "
                    "[--headless] [--boot-verify-only] [--max-frames N] "
                    "[--episode=iv|tlad|tbogt] [--ui-scale=original|default|large] "
                    "[--dump-frame N out.ppm ...] [--input-script \"...\"] "
                    "[--docs-dir DIR] [--writable-dir DIR] "
                    "[--report-json out.json] <path-to-GTAIV-dir>\n",
                    argv[0]);
            return 0;
        } else if (!game_dir && argv[i][0] != '-') {
            game_dir = argv[i];
        }
    }

    if (!game_dir) {
        fprintf(stderr,
                "Usage: %s [--trace] [--rp6-sim] [--benchmark] [--frame-pacer=on|off] "
                "[--headless] [--boot-verify-only] [--max-frames N] "
                "[--episode=iv|tlad|tbogt] [--ui-scale=original|default|large] "
                "[--dump-frame N out.ppm ...] [--input-script \"...\"] "
                "[--docs-dir DIR] [--writable-dir DIR] "
                "[--report-json out.json] <path-to-GTAIV-dir>\n",
                argv[0]);
        return 1;
    }

    if (headless) {
        setenv("ALSOFT_DRIVERS", "null", 0);
    }
    if (rp6_sim || benchmark) {
        setenv("GTA4_FORCE_WINDOWED", "1", 0);
        setenv("DXVK_WSI_DRIVER", "SDL2", 0);
    }

    int effective_pacer = (frame_pacer >= 0) ? frame_pacer : (benchmark ? 0 : (rp6_sim ? 1 : 1));
    /* Always run the rage_fixes frame hook so dt stays intact; for --benchmark set
       GTA4_PRESENT_IMMEDIATE=1 so DXVK FIFO vsync never double-paces the 60Hz timer. */
    gta4_d3d9_set_frame_pacer(1);
    if (benchmark || !effective_pacer) {
        setenv("GTA4_PRESENT_IMMEDIATE", "1", 0);
    }

    g_report_rp6_sim     = rp6_sim;
    g_report_benchmark   = benchmark;
    g_report_frame_pacer = effective_pacer;
    g_report_episode     = episode;
    g_report_ui_scale    = ui_scale;
    if (g_report_json_path[0]) {
        gta4_d3d9_set_pre_exit_hook(write_rp6_report_json);
        atexit(write_rp6_report_json);
    }

    gta4_install_crash_handler();
    gta4_install_profiler_if_enabled();

    if (gta4_mem_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize 4 GiB guest memory window\n");
        return 1;
    }
    if (gta4_tls_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize TLS/SafeSEH subsystem\n");
        return 1;
    }
    (void)gta4_sched_init();

    gta4_win32_set_game_dir(game_dir);
    /* Never write into Grand Theft Auto IV-TCE; isolate writable/docs dirs when unspecified */
    if (writable_dir && writable_dir[0]) {
        gta4_win32_set_writable_base_dir(writable_dir);
    } else if (rp6_sim || strstr(game_dir, "Grand Theft Auto IV-TCE") != NULL) {
        gta4_win32_set_writable_base_dir("/tmp/gta4_rp6_writable");
    }
    char default_bench_docs[1024] = "";
    if (docs_dir && docs_dir[0]) {
        gta4_win32_set_docs_dir(docs_dir);
    } else if (benchmark) {
        char cwd[800] = "";
        if (getcwd(cwd, sizeof(cwd)) != NULL) {
            if (access("build", F_OK) == 0) {
                snprintf(default_bench_docs, sizeof(default_bench_docs), "%s/build/qa/documents", cwd);
            } else if (access("../build", F_OK) == 0) {
                snprintf(default_bench_docs, sizeof(default_bench_docs), "%s/../build/qa/documents", cwd);
            } else {
                snprintf(default_bench_docs, sizeof(default_bench_docs),
                         "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/qa/documents");
            }
        } else {
            snprintf(default_bench_docs, sizeof(default_bench_docs),
                     "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/qa/documents");
        }
        gta4_win32_set_docs_dir(default_bench_docs);
    } else if (rp6_sim || strstr(game_dir, "Grand Theft Auto IV-TCE") != NULL) {
        gta4_win32_set_docs_dir("/tmp/gta4_rp6_docs");
    }

    gta4_trilogy_set_episode(episode);
    gta4_win32_set_ui_scale(ui_scale);
    gta4_fixes_set_ui_scale_mode((int)ui_scale);
    if (!effective_pacer) {
        gta4_rage_fixes_config_t rf_cfg;
        gta4_fixes_get_config(&rf_cfg);
        rf_cfg.target_fps = 0;
        gta4_fixes_set_config(&rf_cfg);
    }
    try_load_rp6_assets(game_dir);

    if (rp6_sim || benchmark) {
        if (rp6_sim) {
            gta4_input_set_hw_retro_mode(1);
            gta4_input_set_pad_connected(0, 1);
            gta4_rp6_set_hw_retro_swap(1);
            gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_AUTO);
        }
        const char *ep_flag = (episode == GTA4_EPISODE_TLAD)  ? " --episode=tlad" :
                              (episode == GTA4_EPISODE_TBOGT) ? " --episode=tbogt" : "";
        const char *bench_flag = benchmark ? " -benchmark" : "";
        char cmdline[1024];
        snprintf(cmdline, sizeof(cmdline),
                 "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 "
                 "-availablevidmem 2048 -width 1920 -height 1080 -refreshrate 60 "
                 "-texturequality 2 -renderquality 4 -shadowquality 3 -shadowdensity 0 "
                 "-viewdistance 25 -detailquality 35 -windowed%s%s",
                 ep_flag, bench_flag);
        gta4_win32_set_command_line(cmdline);
        fprintf(stderr,
                "[host] %s ACTIVE: 1920x1080@60Hz, pacer=%s, episode=%s, UI=%.2fx, fonts=%d, buttons=%d\n",
                (rp6_sim && benchmark) ? "RP6+Benchmark" : (benchmark ? "Official Benchmark" : "RP6 Sim"),
                effective_pacer ? "60Hz" : "uncapped",
                (episode == GTA4_EPISODE_TLAD) ? "tlad" : (episode == GTA4_EPISODE_TBOGT) ? "tbogt" : "iv",
                (ui_scale == GTA4_UI_SCALE_LARGE) ? 1.40 :
                (ui_scale == GTA4_UI_SCALE_ORIGINAL) ? 1.00 : 1.25,
                gta4_rp6_is_fonts_pak_loaded(), gta4_rp6_is_buttons_pak_loaded());
    }

    gta4_d3d9_set_max_frames(max_frames);
    if (benchmark && benchmark_auto_exit) {
        gta4_d3d9_set_benchmark_auto_exit(30u);
    }
    for (int i = 0; i < num_dumps; ++i) {
        gta4_d3d9_add_dump_frame(dumps[i].frame, dumps[i].path);
    }
    for (int i = 0; i < num_scripts; ++i) {
        gta4_input_script_parse(input_scripts[i]);
    }

    if (gta4_dispatch_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize dispatcher\n");
        return 1;
    }
    if (trace) gta4_dispatch_set_trace(1);

    gta4_register_all_shims();

    char exe_path[1200];
    snprintf(exe_path, sizeof(exe_path), "%s/GTAIV.exe", game_dir);

    gta4_pe_info_t pe;
    if (gta4_pe_load(exe_path, &pe) != 0) {
        fprintf(stderr, "[host] Failed to load %s\n", exe_path);
        return 1;
    }

    fprintf(stderr,
            "[host] Loaded GTAIV.exe: ImageBase=0x%08X Entry=0x%08X "
            "Sections=%u (skipped=%u) DLLs=%u Imports=%u/%u resolved (unresolved=%u) "
            "TLS=0x%X SafeSEH=%u\n",
            pe.image_base, pe.entry_point_va,
            pe.loaded_sections, pe.skipped_sections,
            pe.dll_count, pe.resolved_imports, pe.total_imports, pe.unresolved_imports,
            pe.tls_raw_size, pe.safeseh_count);

    uint32_t stack_bottom = 0;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1000u, stack_top, stack_bottom);
    if (!stack_top || !tib_va) {
        fprintf(stderr, "[host] Failed to allocate main thread stack/TIB\n");
        return 1;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;
    cpu.eip     = pe.entry_point_va;
    gta4_tls_set_current_cpu(&cpu);
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    g_prof_main_cpu = &cpu;
#endif

    fprintf(stderr,
            "[host] Main thread ready: ESP=0x%08X FS_BASE=0x%08X TLS_ARR0=0x%08X "
            "Entry=0x%08X (lifted=%u)\n",
            cpu.esp, cpu.fs_base, rd32(tib_va + GTA4_TIB_OFF_TLS_ARRAY),
            pe.entry_point_va, g_gta4_lifted_count);

    gta4_tls_run_callbacks(&cpu, GTA4_DLL_PROCESS_ATTACH);

    int exit_code = 0;
    if (!boot_verify_only) {
        push32(&cpu, 0x0EFFFFFEu); /* sentinel return address */

        jmp_buf main_exit_jb;
        gta4_win32_set_main_exit_jmpbuf(&main_exit_jb, 1);
        if (setjmp(main_exit_jb) == 0) {
            dispatch(&cpu, pe.entry_point_va);
            exit_code = (int)cpu.eax;
            fprintf(stderr, "[host] Main thread returned cleanly: EAX=0x%08X\n", cpu.eax);
        } else {
            exit_code = 0;
            fprintf(stderr, "[host] Main thread exited cooperatively via ExitProcess\n");
        }
        gta4_win32_set_main_exit_jmpbuf(NULL, 0);
    } else {
        fprintf(stderr, "[host] Boot verification complete (--boot-verify-only)\n");
    }

    gta4_win32_request_process_exit(exit_code);
    write_rp6_report_json();
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    gta4_prof_dump();
#endif
    if (!boot_verify_only) {
        fflush(stderr);
        fflush(stdout);
        _exit(exit_code);
    }
    gta4_bink_shutdown();
    gta4_wmvcore_shutdown();
    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
    gta4_d3d9_shutdown();
    gta4_dinput8_shutdown();
    gta4_input_shutdown();
    gta4_font_shutdown();
    gta4_sched_shutdown();
    gta4_win32_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();
    return exit_code;
}
