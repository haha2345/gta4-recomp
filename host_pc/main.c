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
#include "../runtime/d3d9_bridge/d3d9_backend.h"
#include "../runtime/d3d9_bridge/d3d9_api_telem.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/d3d9_bridge/rp6_glyphs.h"
#include "../runtime/qa/qa_autopilot.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/win32/win32_common.h"
#include "../runtime/audio/audio_backend.h"
#include "../runtime/video/binkw32_shim.h"
#include "../runtime/input/sdl_rp6_input.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <pthread/qos.h>
#include <sys/stat.h>
#endif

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
    const char *sname = (sig == SIGSEGV) ? "SIGSEGV" :
                        (sig == SIGBUS)  ? "SIGBUS"  :
                        (sig == SIGILL)  ? "SIGILL"  :
                        (sig == SIGFPE)  ? "SIGFPE"  : "SIGNAL";
    uintptr_t fault = info ? (uintptr_t)info->si_addr : 0;
    uintptr_t base  = (uintptr_t)g_gta4_mem_base;
#if defined(__APPLE__) && defined(__aarch64__)
    unsigned long long crash_pc = ucontext
        ? (unsigned long long)((const ucontext_t *)ucontext)->uc_mcontext->__ss.__pc
        : 0ull;
#else
    (void)ucontext;
#endif

    char msg[512];
    int len = 0;
    if (base != 0 && fault >= base && (fault - base) < (uintptr_t)GTA4_MEM_WINDOW_SIZE) {
        uint32_t guest_va = (uint32_t)(fault - base);
#if defined(__APPLE__) && defined(__aarch64__)
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) PC=0x%llx host_addr=0x%llx mem_base=0x%llx -> guest_va=0x%08X\n",
                       sname, info ? info->si_code : 0, crash_pc,
                       (unsigned long long)fault, (unsigned long long)base, guest_va);
#else
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx -> guest_va=0x%08X\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base, guest_va);
#endif
    } else {
#if defined(__APPLE__) && defined(__aarch64__)
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) PC=0x%llx host_addr=0x%llx mem_base=0x%llx (outside 4 GiB guest window)\n",
                       sname, info ? info->si_code : 0, crash_pc,
                       (unsigned long long)fault, (unsigned long long)base);
#else
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx (outside 4 GiB guest window)\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base);
#endif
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

static int try_load_rp6_assets_dir(const char *dir) {
    if (!dir || !dir[0]) return 0;
    char fpak[1024], mbin[1024], bpak[1024];
    snprintf(fpak, sizeof(fpak), "%s/rp6_fonts.pak", dir);
    snprintf(mbin, sizeof(mbin), "%s/rp6_font_metrics.bin", dir);
    snprintf(bpak, sizeof(bpak), "%s/rp6_buttons.pak", dir);
    if (access(fpak, R_OK) == 0 && access(mbin, R_OK) == 0) {
        (void)gta4_font_init_from_files(fpak, mbin);
        (void)gta4_rp6_load_fonts_pak(fpak);
        if (access(bpak, R_OK) == 0) {
            (void)gta4_rp6_load_buttons_pak(bpak);
        }
        return 1;
    }
    return 0;
}

static void try_load_rp6_assets(const char *game_dir) {
    if (game_dir && game_dir[0]) {
        char whm_path[1024], custom_path[1024];
        snprintf(whm_path, sizeof(whm_path), "%s/plugins/GTA4.CHS/whm_table.dat", game_dir);
        snprintf(custom_path, sizeof(custom_path), "%s/plugins/GTA4.CHS/custom_translations.json", game_dir);
        (void)gta4_font_load_chs_tables(whm_path, custom_path);
        char btn_wtd[1024], fe_wtd[1024];
        snprintf(btn_wtd, sizeof(btn_wtd), "%s/pc/textures/buttons_360.wtd", game_dir);
        snprintf(fe_wtd, sizeof(fe_wtd), "%s/pc/textures/frontend_360.wtd", game_dir);
        (void)gta4_rp6_register_button_hashes_from_wtd(btn_wtd);
        (void)gta4_rp6_register_button_hashes_from_wtd(fe_wtd);
    }
    const char *asset_dirs[] = {
        "build/assets",
        "../build/assets",
        "../../build/assets",
        "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/assets",
        NULL
    };
    for (int i = 0; asset_dirs[i]; ++i) {
        if (try_load_rp6_assets_dir(asset_dirs[i])) return;
    }
    if (game_dir && game_dir[0]) {
        char gd_cand[1024];
        snprintf(gd_cand, sizeof(gd_cand), "%s/../gta4-recomp/build/assets", game_dir);
        if (try_load_rp6_assets_dir(gd_cand)) return;
        snprintf(gd_cand, sizeof(gd_cand), "%s/build/assets", game_dir);
        if (try_load_rp6_assets_dir(gd_cand)) return;
    }
#ifdef __APPLE__
    {
        char exe_buf[1024];
        uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
        if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
            char *slash = strrchr(exe_buf, '/');
            if (slash) {
                *slash = '\0';
                char cand[1200];
                snprintf(cand, sizeof(cand), "%s/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
                snprintf(cand, sizeof(cand), "%s/../Resources/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
                snprintf(cand, sizeof(cand), "%s/../build/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
                snprintf(cand, sizeof(cand), "%s/../../build/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
            }
        }
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    {
        char exe_buf[1024];
        ssize_t rlen = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
        if (rlen > 0) {
            exe_buf[rlen] = '\0';
            char *slash = strrchr(exe_buf, '/');
            if (slash) {
                *slash = '\0';
                char cand[1200];
                snprintf(cand, sizeof(cand), "%s/../build/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
                snprintf(cand, sizeof(cand), "%s/../../build/assets", exe_buf);
                if (try_load_rp6_assets_dir(cand)) return;
            }
        }
    }
#endif
}

static char g_report_json_path[1024] = "";
static int  g_report_rp6_sim = 0;
static int  g_report_benchmark = 0;
static int  g_report_frame_pacer = 1;
static gta4_episode_t g_report_episode = GTA4_EPISODE_IV;
#if defined(__ANDROID__)
static gta4_ui_scale_mode_t g_report_ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
#else
static gta4_ui_scale_mode_t g_report_ui_scale = GTA4_UI_SCALE_ORIGINAL;
#endif
static uint32_t g_report_disp_w  = 1920u;
static uint32_t g_report_disp_h  = 1080u;
static uint32_t g_report_disp_hz = 60u;
static int  g_report_written = 0;

static void write_rp6_report_json(void) {
    (void)gta4_d3d9_api_telem_flush_env();
    (void)gta4_qa_autopilot_flush_env();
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
            "  \"display_mode\": \"%ux%u@%uHz\",\n"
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
            "  }",
            g_report_rp6_sim ? "true" : "false",
            g_report_benchmark ? "true" : "false",
            gta4_win32_get_benchmark_txt_written(),
            g_report_frame_pacer,
            ep_str,
            g_report_disp_w, g_report_disp_h, g_report_disp_hz,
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
#ifdef GTA4_ENABLE_METAL_BACKEND
    {
        gta4_metal_drs_perf_stats_t mp;
        memset(&mp, 0, sizeof(mp));
        gta4_metal_get_drs_perf_stats(&mp);
        fprintf(fp,
                ",\n"
                "  \"metal_perf\": {\n"
                "    \"drs_mode\": %d,\n"
                "    \"active_tier\": %u,\n"
                "    \"cur_3d_w\": %u,\n"
                "    \"cur_3d_h\": %u,\n"
                "    \"tier_switches\": %llu,\n"
                "    \"tier_frames\": [%llu, %llu, %llu, %llu],\n"
                "    \"avg_gpu_ms\": %.3f,\n"
                "    \"p95_gpu_ms\": %.3f,\n"
                "    \"last_gpu_ema_ms\": %.3f,\n"
                "    \"l0_pso_hits\": %llu,\n"
                "    \"l1_pso_hits\": %llu,\n"
                "    \"pso_misses\": %llu,\n"
                "    \"const_ring_uploads\": %llu,\n"
                "    \"const_ring_skips\": %llu,\n"
                "    \"prepass_upload_cbs\": %llu,\n"
                "    \"async_encode\": %d,\n"
                "    \"async_pso\": %d,\n"
                "    \"spsc_packets\": %llu,\n"
                "    \"spsc_frames\": %llu,\n"
                "    \"offthread_uploads\": %llu,\n"
                "    \"async_pso_jobs\": %llu,\n"
                "    \"async_pso_skips\": %llu,\n"
                "    \"prewarmed_psos\": %u,\n"
                "    \"prewarm_ms\": %.3f\n"
                "  }\n"
                "}\n",
                mp.drs_mode,
                mp.active_tier,
                mp.cur_3d_w,
                mp.cur_3d_h,
                (unsigned long long)mp.tier_switches,
                (unsigned long long)mp.tier_frames[0],
                (unsigned long long)mp.tier_frames[1],
                (unsigned long long)mp.tier_frames[2],
                (unsigned long long)mp.tier_frames[3],
                isfinite(mp.avg_gpu_ms) ? mp.avg_gpu_ms : 0.0,
                isfinite(mp.p95_gpu_ms) ? mp.p95_gpu_ms : 0.0,
                isfinite(mp.last_gpu_ema_ms) ? mp.last_gpu_ema_ms : 0.0,
                (unsigned long long)mp.l0_pso_hits,
                (unsigned long long)mp.l1_pso_hits,
                (unsigned long long)mp.pso_misses,
                (unsigned long long)mp.const_ring_uploads,
                (unsigned long long)mp.const_ring_skips,
                (unsigned long long)mp.prepass_upload_cbs,
                mp.async_encode,
                mp.async_pso,
                (unsigned long long)mp.spsc_packets,
                (unsigned long long)mp.spsc_frames,
                (unsigned long long)mp.offthread_uploads,
                (unsigned long long)mp.async_pso_jobs,
                (unsigned long long)mp.async_pso_skips,
                mp.prewarmed_psos,
                isfinite(mp.prewarm_ms) ? mp.prewarm_ms : 0.0);
    }
#else
    fprintf(fp, "\n}\n");
#endif
    fclose(fp);
    fprintf(stderr, "[rp6-sim] Wrote gameplay report -> %s\n", g_report_json_path);
}

#ifdef __APPLE__
typedef struct {
    CPU         *cpu;
    uint32_t     entry_va;
    int          exit_code;
    volatile int guest_done;
} mac_guest_main_args_t;

static void *mac_guest_main_thread(void *arg) {
    mac_guest_main_args_t *m = (mac_guest_main_args_t *)arg;
    pthread_setname_np("GTA4_Main");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    gta4_tls_set_current_cpu(m->cpu);
    gta4_tls_run_callbacks(m->cpu, GTA4_DLL_PROCESS_ATTACH);

    push32(m->cpu, 0x0EFFFFFEu); /* sentinel return address */

    jmp_buf main_exit_jb;
    gta4_win32_set_main_exit_jmpbuf(&main_exit_jb, 1);
    if (setjmp(main_exit_jb) == 0) {
        dispatch(m->cpu, m->entry_va);
        m->exit_code = (int)m->cpu->eax;
        fprintf(stderr, "[host] Main thread returned cleanly: EAX=0x%08X\n", m->cpu->eax);
    } else {
        m->exit_code = 0;
        fprintf(stderr, "[host] Main thread exited cooperatively via ExitProcess\n");
    }
    gta4_win32_set_main_exit_jmpbuf(NULL, 0);
    gta4_mac_notify_guest_done();
    return NULL;
}
#endif

static void host_pre_exit_hook(void) {
    (void)gta4_d3d9_api_telem_flush_env();
    (void)gta4_qa_autopilot_flush_env();
    if (g_report_json_path[0]) {
        write_rp6_report_json();
    }
    gta4_bink_shutdown();
    gta4_wmvcore_shutdown();
    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
}

static int parse_on_off_str(const char *v) {
    if (!v || !v[0]) return -1;
    if (strcasecmp(v, "on") == 0 || strcmp(v, "1") == 0 ||
        strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0) {
        return 1;
    }
    if (strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0 ||
        strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0) {
        return 0;
    }
    return -1;
}

#ifdef __APPLE__
static int has_gtaiv_exe(const char *dir) {
    if (!dir || !dir[0]) return 0;
    char exe[1200];
    snprintf(exe, sizeof(exe), "%s/GTAIV.exe", dir);
    return access(exe, R_OK) == 0;
}

static void trim_trailing_ws_slash(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
    while (n > 1 && s[n - 1] == '/') {
        s[--n] = '\0';
    }
}

static const char *resolve_macos_default_game_dir(int allow_gui_prompt) {
    static char resolved[1024] = "";
    const char *env_gd = getenv("GTA4_GAME_DIR");
    if (env_gd && env_gd[0]) {
        snprintf(resolved, sizeof(resolved), "%s", env_gd);
        trim_trailing_ws_slash(resolved);
        if (has_gtaiv_exe(resolved)) return resolved;
    }

    const char *home = getenv("HOME");
    char cfg_dir[1024] = "";
    char cfg_file[1088] = "";
    if (home && home[0]) {
        snprintf(cfg_dir, sizeof(cfg_dir), "%s/Library/Application Support/gta4-recomp", home);
        snprintf(cfg_file, sizeof(cfg_file), "%s/game_dir.txt", cfg_dir);
        FILE *fp = fopen(cfg_file, "r");
        if (fp) {
            if (fgets(resolved, (int)sizeof(resolved), fp) != NULL) {
                trim_trailing_ws_slash(resolved);
                if (has_gtaiv_exe(resolved)) {
                    fclose(fp);
                    return resolved;
                }
            }
            fclose(fp);
        }
    }

    char exe_buf[1024];
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
        char *slash = strrchr(exe_buf, '/');
        if (slash) {
            *slash = '\0';
            snprintf(resolved, sizeof(resolved), "%s/Grand Theft Auto IV-TCE", exe_buf);
            if (has_gtaiv_exe(resolved)) return resolved;
            snprintf(resolved, sizeof(resolved), "%s/../../../Grand Theft Auto IV-TCE", exe_buf);
            if (has_gtaiv_exe(resolved)) return resolved;
        }
    }

    if (has_gtaiv_exe("Grand Theft Auto IV-TCE")) {
        snprintf(resolved, sizeof(resolved), "Grand Theft Auto IV-TCE");
        return resolved;
    }

    if (allow_gui_prompt) {
        FILE *pp = popen(
            "/usr/bin/osascript -e 'POSIX path of (choose folder with prompt "
            "\"请选择 GTA IV: The Complete Edition (v1.2.0.59) 游戏目录（需包含 GTAIV.exe）：\")' 2>/dev/null",
            "r");
        if (pp) {
            char chosen[1024] = "";
            int got = (fgets(chosen, (int)sizeof(chosen), pp) != NULL);
            int rc = pclose(pp);
            if (got && rc == 0) {
                trim_trailing_ws_slash(chosen);
                if (has_gtaiv_exe(chosen)) {
                    snprintf(resolved, sizeof(resolved), "%s", chosen);
                    if (home && home[0]) {
                        char app_sup[1024];
                        snprintf(app_sup, sizeof(app_sup), "%s/Library/Application Support", home);
                        (void)mkdir(app_sup, 0755);
                        (void)mkdir(cfg_dir, 0755);
                        FILE *wfp = fopen(cfg_file, "w");
                        if (wfp) {
                            fprintf(wfp, "%s\n", resolved);
                            fclose(wfp);
                        }
                    }
                    return resolved;
                }
                (void)system(
                    "/usr/bin/osascript -e 'display alert \"GTA4Recomp\" message "
                    "\"所选目录中未找到 GTAIV.exe，请选择包含 GTAIV.exe (v1.2.0.59) 的合法 PC 游戏目录。\" "
                    "as warning' >/dev/null 2>&1");
            }
        }
    }
    return NULL;
}
#endif

static int parse_drs_mode_str(const char *v) {
    if (!v || !v[0]) return -1;
    if (strcasecmp(v, "auto") == 0 || strcmp(v, "1") == 0) return 1;
    if (strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0) return 0;
    if (strcasecmp(v, "t0") == 0) return 10;
    if (strcasecmp(v, "t1") == 0) return 11;
    if (strcasecmp(v, "t2") == 0) return 12;
    if (strcasecmp(v, "t3") == 0) return 13;
    return -1;
}

int main(int argc, char **argv) {
    const char *game_dir = NULL;
    const char *docs_dir = NULL;
    const char *save_dir_cli = NULL;
    const char *writable_dir = NULL;
    int trace = 0;
    int headless = 0;
    int test_window = 0;
    int test_win_w = 320;
    int test_win_h = 180;
    const char *env_tw = getenv("GTA4_TEST_WINDOW");
    if (env_tw && env_tw[0] == '1') test_window = 1;
    int rp6_sim = 0;
    int benchmark = 0;
    int benchmark_auto_exit = 1;
    int frame_pacer = -1;
    int target_fps_cli = -1;
    uint32_t cli_width = 0u;
    uint32_t cli_height = 0u;
#ifdef __APPLE__
    gta4_d3d9_backend_kind_t  backend_mode   = GTA4_BACKEND_METAL;
    gta4_d3d9_upscaler_mode_t upscaler_mode  = GTA4_UPSCALER_METALFX;
    int                       hud_native_res = 1;
#else
    gta4_d3d9_backend_kind_t  backend_mode   = GTA4_BACKEND_DXVK;
    gta4_d3d9_upscaler_mode_t upscaler_mode  = GTA4_UPSCALER_OFF;
    int                       hud_native_res = 0;
#endif
    int drs_mode = -1;
    int async_encode = 1;
    int async_pso = 1;
#ifdef GTA4_DEFAULT_Y700_SIM
    int y700_sim = 1;
#else
    int y700_sim = 0;
#endif
    int y700_preset = 0;
    if (y700_sim) {
        backend_mode = GTA4_BACKEND_VULKAN;
        upscaler_mode = GTA4_UPSCALER_SGSR2;
        hud_native_res = 1;
    }
    {
        const char *env_y700 = getenv("GTA4_Y700_SIM");
        if (env_y700 && env_y700[0] && env_y700[0] != '0') {
            y700_sim = 1;
            backend_mode = GTA4_BACKEND_VULKAN;
            upscaler_mode = GTA4_UPSCALER_SGSR2;
            hud_native_res = 1;
        }
        const char *env_sp = getenv("GTA4_3D_SCALE_PRESET");
        if (env_sp && env_sp[0]) {
            int sp = atoi(env_sp);
            if (sp >= 0 && sp <= 2) y700_preset = sp;
        }
        const char *env_be = getenv("GTA4_BACKEND");
        if (env_be && env_be[0]) {
            if (strcasecmp(env_be, "dxvk") == 0) backend_mode = GTA4_BACKEND_DXVK;
            else if (strcasecmp(env_be, "metal") == 0) backend_mode = GTA4_BACKEND_METAL;
            else if (strcasecmp(env_be, "vulkan") == 0 || strcasecmp(env_be, "adreno") == 0) {
                backend_mode = GTA4_BACKEND_VULKAN;
            }
        }
        const char *env_up = getenv("GTA4_UPSCALER");
        if (env_up && env_up[0]) {
            if (strcasecmp(env_up, "sgsr2") == 0) upscaler_mode = GTA4_UPSCALER_SGSR2;
            else if (strcasecmp(env_up, "sgsr") == 0 || strcasecmp(env_up, "sgsr1") == 0) upscaler_mode = GTA4_UPSCALER_SGSR;
            else if (strcasecmp(env_up, "fsr1") == 0 || strcasecmp(env_up, "rcas") == 0) upscaler_mode = GTA4_UPSCALER_FSR1;
            else if (strcasecmp(env_up, "off") == 0 || strcmp(env_up, "0") == 0) upscaler_mode = GTA4_UPSCALER_OFF;
        }
        const char *env_drs = getenv("GTA4_DRS");
        int parsed_drs = parse_drs_mode_str(env_drs);
        if (parsed_drs >= 0) drs_mode = parsed_drs;
        int parsed_ae = parse_on_off_str(getenv("GTA4_ASYNC_ENCODE"));
        if (parsed_ae >= 0) async_encode = parsed_ae;
        int parsed_ap = parse_on_off_str(getenv("GTA4_ASYNC_PSO"));
        if (parsed_ap >= 0) async_pso = parsed_ap;
    }
    int boot_verify_only = 0;
    uint32_t max_frames = 0;
    gta4_episode_t episode = GTA4_EPISODE_IV;
#if defined(__ANDROID__)
    gta4_ui_scale_mode_t ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
#else
    gta4_ui_scale_mode_t ui_scale = GTA4_UI_SCALE_ORIGINAL;
#endif
    int ui_scale_explicit = 0;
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
        } else if (strcmp(argv[i], "--y700-sim") == 0) {
            y700_sim = 1;
            backend_mode = GTA4_BACKEND_VULKAN;
            upscaler_mode = GTA4_UPSCALER_SGSR2;
            hud_native_res = 1;
            setenv("GTA4_Y700_SIM", "1", 1);
        } else if (strncmp(argv[i], "--y700-preset=", 14) == 0) {
            int p = atoi(argv[i] + 14);
            if (p >= 0 && p <= 2) y700_preset = p;
        } else if (strcmp(argv[i], "--benchmark") == 0) {
            benchmark = 1;
        } else if (strcmp(argv[i], "--skip-intro") == 0) {
            setenv("GTA4_SKIP_INTRO", "1", 1);
            gta4_fixes_set_skip_intro(1);
        } else if (strcmp(argv[i], "--no-skip-intro") == 0) {
            setenv("GTA4_SKIP_INTRO", "0", 1);
            gta4_fixes_set_skip_intro(0);
        } else if (strcmp(argv[i], "--load-save") == 0 && i + 1 < argc) {
            setenv("GTA4_LOAD_SAVE", argv[++i], 1);
        } else if (strncmp(argv[i], "--load-save=", 12) == 0) {
            setenv("GTA4_LOAD_SAVE", argv[i] + 12, 1);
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
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            target_fps_cli = (int)strtol(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--fps=", 6) == 0) {
            target_fps_cli = (int)strtol(argv[i] + 6, NULL, 10);
        } else if (strcmp(argv[i], "--fps-limit") == 0 && i + 1 < argc) {
            target_fps_cli = (int)strtol(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--fps-limit=", 12) == 0) {
            target_fps_cli = (int)strtol(argv[i] + 12, NULL, 10);
        } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcasecmp(v, "dxvk") == 0) backend_mode = GTA4_BACKEND_DXVK;
            else if (strcasecmp(v, "metal") == 0) backend_mode = GTA4_BACKEND_METAL;
            else if (strcasecmp(v, "vulkan") == 0 || strcasecmp(v, "adreno") == 0) backend_mode = GTA4_BACKEND_VULKAN;
        } else if (strncmp(argv[i], "--backend=", 10) == 0) {
            const char *v = argv[i] + 10;
            if (strcasecmp(v, "dxvk") == 0) backend_mode = GTA4_BACKEND_DXVK;
            else if (strcasecmp(v, "metal") == 0) backend_mode = GTA4_BACKEND_METAL;
            else if (strcasecmp(v, "vulkan") == 0 || strcasecmp(v, "adreno") == 0) backend_mode = GTA4_BACKEND_VULKAN;
        } else if (strcmp(argv[i], "--upscaler") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcasecmp(v, "metalfx") == 0) upscaler_mode = GTA4_UPSCALER_METALFX;
            else if (strcasecmp(v, "sgsr2") == 0) upscaler_mode = GTA4_UPSCALER_SGSR2;
            else if (strcasecmp(v, "sgsr") == 0 || strcasecmp(v, "sgsr1") == 0) upscaler_mode = GTA4_UPSCALER_SGSR;
            else if (strcasecmp(v, "fsr1") == 0) upscaler_mode = GTA4_UPSCALER_FSR1;
            else if (strcasecmp(v, "rcas") == 0) upscaler_mode = GTA4_UPSCALER_RCAS;
            else if (strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0) upscaler_mode = GTA4_UPSCALER_OFF;
        } else if (strncmp(argv[i], "--upscaler=", 11) == 0) {
            const char *v = argv[i] + 11;
            if (strcasecmp(v, "metalfx") == 0) upscaler_mode = GTA4_UPSCALER_METALFX;
            else if (strcasecmp(v, "sgsr2") == 0) upscaler_mode = GTA4_UPSCALER_SGSR2;
            else if (strcasecmp(v, "sgsr") == 0 || strcasecmp(v, "sgsr1") == 0) upscaler_mode = GTA4_UPSCALER_SGSR;
            else if (strcasecmp(v, "fsr1") == 0) upscaler_mode = GTA4_UPSCALER_FSR1;
            else if (strcasecmp(v, "rcas") == 0) upscaler_mode = GTA4_UPSCALER_RCAS;
            else if (strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0) upscaler_mode = GTA4_UPSCALER_OFF;
        } else if (strcmp(argv[i], "--drs") == 0 && i + 1 < argc) {
            int parsed = parse_drs_mode_str(argv[++i]);
            if (parsed >= 0) drs_mode = parsed;
        } else if (strncmp(argv[i], "--drs=", 6) == 0) {
            int parsed = parse_drs_mode_str(argv[i] + 6);
            if (parsed >= 0) drs_mode = parsed;
        } else if (strcmp(argv[i], "--async-encode") == 0 && i + 1 < argc) {
            int parsed = parse_on_off_str(argv[++i]);
            if (parsed >= 0) async_encode = parsed;
        } else if (strncmp(argv[i], "--async-encode=", 15) == 0) {
            int parsed = parse_on_off_str(argv[i] + 15);
            if (parsed >= 0) async_encode = parsed;
        } else if (strcmp(argv[i], "--async-pso") == 0 && i + 1 < argc) {
            int parsed = parse_on_off_str(argv[++i]);
            if (parsed >= 0) async_pso = parsed;
        } else if (strncmp(argv[i], "--async-pso=", 12) == 0) {
            int parsed = parse_on_off_str(argv[i] + 12);
            if (parsed >= 0) async_pso = parsed;
        } else if (strcmp(argv[i], "--hud-native-res") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            hud_native_res = (strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 || strcasecmp(v, "false") == 0) ? 0 : 1;
        } else if (strncmp(argv[i], "--hud-native-res=", 17) == 0) {
            const char *v = argv[i] + 17;
            hud_native_res = (strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 || strcasecmp(v, "false") == 0) ? 0 : 1;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            cli_width = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--width=", 8) == 0) {
            cli_width = (uint32_t)strtoul(argv[i] + 8, NULL, 10);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            cli_height = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--height=", 9) == 0) {
            cli_height = (uint32_t)strtoul(argv[i] + 9, NULL, 10);
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
        } else if (strcmp(argv[i], "--test-window") == 0) {
            test_window = 1;
        } else if (strncmp(argv[i], "--test-window=", 14) == 0) {
            int pw = 0, ph = 0;
            test_window = 1;
            if (sscanf(argv[i] + 14, "%dx%d", &pw, &ph) == 2 && pw >= 160 && ph >= 90) {
                test_win_w = pw;
                test_win_h = ph;
            }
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
            ui_scale_explicit = 1;
        } else if (strcmp(argv[i], "--ui-scale=default") == 0) {
            ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
            ui_scale_explicit = 1;
        } else if (strcmp(argv[i], "--ui-scale=large") == 0) {
            ui_scale = GTA4_UI_SCALE_LARGE;
            ui_scale_explicit = 1;
        } else if (strcmp(argv[i], "--docs-dir") == 0 && i + 1 < argc) {
            docs_dir = argv[++i];
        } else if (strncmp(argv[i], "--docs-dir=", 11) == 0) {
            docs_dir = argv[i] + 11;
        } else if (strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) {
            save_dir_cli = argv[++i];
        } else if (strncmp(argv[i], "--save-dir=", 11) == 0) {
            save_dir_cli = argv[i] + 11;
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
        } else if (strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            game_dir = argv[++i];
        } else if (strncmp(argv[i], "--game-dir=", 11) == 0) {
            game_dir = argv[i] + 11;
        } else if (strncmp(argv[i], "-psn_", 5) == 0) {
            /* Ignore macOS LaunchServices Finder process serial number argument */
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: %s [--trace] [--rp6-sim] [--benchmark] [--frame-pacer=on|off] "
                    "[--backend=metal|dxvk] [--upscaler=metalfx|rcas|off] [--drs=auto|off] [--hud-native-res=1|0] "
                    "[--async-encode=on|off] [--async-pso=on|off] "
                    "[--fps-limit=N] [--headless] [--boot-verify-only] [--max-frames N] "
                    "[--episode=iv|tlad|tbogt] [--ui-scale=original|default|large] "
                    "[--dump-frame N out.ppm ...] [--input-script \"...\"] "
                    "[--docs-dir DIR] [--save-dir DIR] [--writable-dir DIR] "
                    "[--game-dir DIR] [--report-json out.json] <path-to-GTAIV-dir>\n",
                    argv[0]);
            return 0;
        } else if (!game_dir && argv[i][0] != '-') {
            game_dir = argv[i];
        }
    }

#ifdef __APPLE__
    if (!game_dir) {
        int allow_gui_prompt = (!boot_verify_only && !headless && !test_window && !isatty(STDIN_FILENO));
        game_dir = resolve_macos_default_game_dir(allow_gui_prompt);
    }
#endif

    if (!game_dir) {
        fprintf(stderr,
                "Usage: %s [--trace] [--rp6-sim] [--benchmark] [--frame-pacer=on|off] "
                "[--backend=metal|dxvk] [--upscaler=metalfx|rcas|off] [--drs=auto|off] [--hud-native-res=1|0] "
                "[--async-encode=on|off] [--async-pso=on|off] "
                "[--fps-limit=N] [--headless] [--boot-verify-only] [--max-frames N] "
                "[--episode=iv|tlad|tbogt] [--ui-scale=original|default|large] "
                "[--dump-frame N out.ppm ...] [--input-script \"...\"] "
                "[--docs-dir DIR] [--writable-dir DIR] "
                "[--game-dir DIR] [--report-json out.json] <path-to-GTAIV-dir>\n",
                argv[0]);
        return 1;
    }

#ifndef GTA4_ENABLE_METAL_BACKEND
    if (backend_mode == GTA4_BACKEND_METAL) {
#ifdef GTA4_ENABLE_VULKAN_BACKEND
        backend_mode = y700_sim ? GTA4_BACKEND_VULKAN : GTA4_BACKEND_DXVK;
#else
        backend_mode = GTA4_BACKEND_DXVK;
#endif
    }
    if (backend_mode != GTA4_BACKEND_VULKAN) {
        upscaler_mode = GTA4_UPSCALER_OFF;
        hud_native_res = 0;
    }
#endif
    int is_metal = (backend_mode == GTA4_BACKEND_METAL);
    int is_vk_adreno = (backend_mode == GTA4_BACKEND_VULKAN);
    if (!is_metal && !is_vk_adreno) {
        upscaler_mode = GTA4_UPSCALER_OFF;
        hud_native_res = 0;
    }
#ifdef GTA4_ENABLE_METAL_BACKEND
    if (drs_mode < 0) {
        drs_mode = (is_metal && upscaler_mode == GTA4_UPSCALER_METALFX) ? GTA4_DRS_AUTO : GTA4_DRS_OFF;
    }
    if (!is_metal || upscaler_mode == GTA4_UPSCALER_OFF) {
        drs_mode = GTA4_DRS_OFF;
    }
    gta4_metal_set_drs_mode(drs_mode);
    gta4_metal_set_async_encode(async_encode);
    gta4_metal_set_async_pso(async_pso);
#else
    (void)drs_mode;
    (void)async_encode;
    (void)async_pso;
#endif
    gta4_d3d9_set_backend_mode(backend_mode);
    gta4_sdl_set_use_metal_window(is_metal);

    if (rp6_sim && !ui_scale_explicit) {
        ui_scale = GTA4_UI_SCALE_RP6_DEFAULT;
    }
    gta4_sdl_set_mouse_enabled(rp6_sim ? 0 : 1);

    if (test_window) {
        gta4_sdl_set_test_window_mode(1, test_win_w, test_win_h);
        setenv("ALSOFT_DRIVERS", "null", 0);
        fprintf(stderr, "[host] Non-intrusive test window enabled (%dx%d background mode)\n",
                test_win_w, test_win_h);
    }

    if (headless) {
        setenv("ALSOFT_DRIVERS", "null", 0);
    }
#ifdef __APPLE__
    if (!headless) {
        setenv("GTA4_FORCE_WINDOWED", "1", 0);
        if (!is_metal) {
            setenv("DXVK_WSI_DRIVER", "SDL2", 0);
        }
    }
#endif
    if (rp6_sim || benchmark) {
        setenv("GTA4_FORCE_WINDOWED", "1", 0);
        if (!is_metal) {
            setenv("DXVK_WSI_DRIVER", "SDL2", 0);
        }
    }

    int effective_pacer = (frame_pacer >= 0) ? frame_pacer : (benchmark ? 0 : (rp6_sim ? 1 : 1));
    if (target_fps_cli == 0) effective_pacer = 0;
    /* Always run the rage_fixes frame hook so dt stays intact; for --benchmark set
       GTA4_PRESENT_IMMEDIATE=1 so DXVK FIFO vsync never double-paces the timer. */
    gta4_d3d9_set_frame_pacer(1);
#ifdef __APPLE__
    if (!is_metal) {
        /* MoltenVK VK_PRESENT_MODE_FIFO_KHR stalls/times out with VK_ERROR_DEVICE_LOST when
           the window is backgrounded or occluded; rely on rage_fixes' mach_wait_until pacer. */
        setenv("GTA4_PRESENT_IMMEDIATE", "1", 0);
    }
#endif
    if (benchmark || !effective_pacer) {
        setenv("GTA4_PRESENT_IMMEDIATE", "1", 0);
    }

    g_report_rp6_sim     = rp6_sim;
    g_report_benchmark   = benchmark;
    g_report_frame_pacer = effective_pacer;
    g_report_episode     = episode;
    g_report_ui_scale    = ui_scale;
    gta4_d3d9_set_pre_exit_hook(host_pre_exit_hook);
    if (g_report_json_path[0]) {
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
    char default_mac_app_support[1024] = "";
#ifdef __APPLE__
    const char *home_dir = getenv("HOME");
    if (home_dir && home_dir[0]) {
        snprintf(default_mac_app_support, sizeof(default_mac_app_support),
                 "%s/Library/Application Support/gta4-recomp", home_dir);
    }
#endif
    if (writable_dir && writable_dir[0]) {
        gta4_win32_set_writable_base_dir(writable_dir);
    } else if (rp6_sim) {
        gta4_win32_set_writable_base_dir("/tmp/gta4_rp6_writable");
    } else if (default_mac_app_support[0]) {
        gta4_win32_set_writable_base_dir(default_mac_app_support);
    } else if (strstr(game_dir, "Grand Theft Auto IV-TCE") != NULL) {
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
            } else if (default_mac_app_support[0]) {
                snprintf(default_bench_docs, sizeof(default_bench_docs), "%s/qa/documents", default_mac_app_support);
            } else {
                snprintf(default_bench_docs, sizeof(default_bench_docs),
                         "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/qa/documents");
            }
        } else if (default_mac_app_support[0]) {
            snprintf(default_bench_docs, sizeof(default_bench_docs), "%s/qa/documents", default_mac_app_support);
        } else {
            snprintf(default_bench_docs, sizeof(default_bench_docs),
                     "/mnt/d/BaiduNetdiskDownload/gta4-recomp/build/qa/documents");
        }
        gta4_win32_set_docs_dir(default_bench_docs);
    } else if (rp6_sim) {
        gta4_win32_set_docs_dir("/tmp/gta4_rp6_docs");
    } else if (default_mac_app_support[0]) {
        gta4_win32_set_docs_dir(default_mac_app_support);
    } else if (strstr(game_dir, "Grand Theft Auto IV-TCE") != NULL) {
        gta4_win32_set_docs_dir("/tmp/gta4_rp6_docs");
    }
    if (save_dir_cli && save_dir_cli[0]) {
        gta4_win32_set_save_override_dir(save_dir_cli);
    }
    gta4_qa_autopilot_init();
    {
        char active_save_dir[1024] = "";
        char active_prof_id[16] = "";
        if (gta4_win32_get_profile_save_dir(active_save_dir, sizeof(active_save_dir),
                                            active_prof_id, sizeof(active_prof_id),
                                            !boot_verify_only)) {
            fprintf(stderr, "[host] Offline Savegame Dir: %s (profile=%s, cross-platform SGTA400..15 ready)\n",
                    active_save_dir, active_prof_id);
        }
    }

    gta4_trilogy_set_episode(episode);
    gta4_win32_set_ui_scale(ui_scale);
    gta4_fixes_set_ui_scale_mode((int)ui_scale);
    if (!effective_pacer || target_fps_cli >= 0) {
        gta4_rage_fixes_config_t rf_cfg;
        gta4_fixes_get_config(&rf_cfg);
        rf_cfg.target_fps = effective_pacer ? ((target_fps_cli > 0) ? target_fps_cli : 60) : 0;
        gta4_fixes_set_config(&rf_cfg);
    }
    try_load_rp6_assets(game_dir);

    if (rp6_sim) {
        gta4_input_set_hw_retro_mode(1);
        gta4_input_set_pad_connected(0, 1);
        gta4_rp6_set_hw_retro_swap(1);
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_AUTO);
    }
#ifdef __APPLE__
    else {
        gta4_fixes_set_rp6_preset_mode(is_metal ? 3 : 2);
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_XBOX);
    }
    gta4_fixes_set_upscaler_mode((int)upscaler_mode);
    gta4_fixes_set_hud_native_res(hud_native_res);
    {
        uint32_t desk_w = 1920u, desk_h = 1080u;
        if (!rp6_sim && !boot_verify_only && !headless) {
            gta4_mac_init_main_thread_sdl(0);
            uint32_t nw = 0u, nh = 0u;
            if (gta4_sdl_get_desktop_pixel_size(&nw, &nh) == 0 && nw >= 640u && nh >= 480u) {
                desk_w = nw;
                desk_h = nh;
            }
        }
        uint32_t def_w = desk_w;
        uint32_t def_h = desk_h;
        if (desk_w > 1920u) {
            if (is_metal && upscaler_mode != GTA4_UPSCALER_OFF) {
                def_w = ((desk_w * 3u) / 4u) & ~1u;
                def_h = ((desk_h * 3u) / 4u) & ~1u;
            } else {
                def_w = ((desk_w * 9u) / 16u) & ~1u;
                def_h = ((desk_h * 9u) / 16u) & ~1u;
            }
        }
        uint32_t req_w = (cli_width >= 640u) ? cli_width : def_w;
        uint32_t req_h = (cli_height >= 480u) ? cli_height : def_h;
        uint32_t req_hz = (effective_pacer && target_fps_cli > 0) ? (uint32_t)target_fps_cli : 60u;
        uint32_t out_w = req_w;
        uint32_t out_h = req_h;
        if (is_metal && upscaler_mode != GTA4_UPSCALER_OFF) {
            if (desk_w > 1920u && cli_width < 640u && cli_height < 480u) {
                out_w = desk_w;
                out_h = desk_h;
            } else if (desk_w > req_w && desk_h > req_h) {
                out_w = desk_w;
                out_h = desk_h;
            }
            gta4_d3d9_set_upscale_config(upscaler_mode, hud_native_res, out_w, out_h);
        } else {
            gta4_d3d9_set_upscale_config(GTA4_UPSCALER_OFF, 0, req_w, req_h);
        }
#else
    if (y700_sim || is_vk_adreno) {
        gta4_fixes_set_rp6_preset_mode(y700_preset);
        gta4_d3d9_set_drs_tier(y700_preset);
        gta4_fixes_set_upscaler_mode((int)upscaler_mode);
        gta4_fixes_set_hud_native_res(hud_native_res);
        setenv("GTA4_FORCE_WINDOWED", "1", 0);
        setenv("GTA4_16X_AF", "1", 0);
        setenv("GTA4_MAX_AF", (y700_preset == 2) ? "16" : "8", 0);
        setenv("GTA4_NATIVE_UI_W", "3040", 0);
        setenv("GTA4_NATIVE_UI_H", "1904", 0);
    }
    if (rp6_sim || benchmark || y700_sim || is_vk_adreno) {
        uint32_t def_host_w = (y700_sim || is_vk_adreno) ? 3040u : 1920u;
        uint32_t def_host_h = (y700_sim || is_vk_adreno) ? 1904u : 1080u;
        uint32_t req_w = (y700_sim || is_vk_adreno) ? 3040u : ((cli_width >= 640u) ? cli_width : def_host_w);
        uint32_t req_h = (y700_sim || is_vk_adreno) ? 1904u : ((cli_height >= 480u) ? cli_height : def_host_h);
        uint32_t req_hz = (effective_pacer && target_fps_cli > 0) ? (uint32_t)target_fps_cli : 60u;
        uint32_t out_w = (y700_sim || is_vk_adreno) ? 3040u : req_w;
        uint32_t out_h = (y700_sim || is_vk_adreno) ? 1904u : req_h;
        if (y700_sim || is_vk_adreno) {
            gta4_d3d9_set_upscale_config(upscaler_mode, hud_native_res, out_w, out_h);
            gta4_d3d9_refresh_env_config();
        }
#endif
        g_report_disp_w  = req_w;
        g_report_disp_h  = req_h;
        g_report_disp_hz = req_hz;
        const char *ep_flag = (episode == GTA4_EPISODE_TLAD)  ? " --episode=tlad" :
                              (episode == GTA4_EPISODE_TBOGT) ? " --episode=tbogt" : "";
        const char *bench_flag = benchmark ? " -benchmark" : "";
        char cmdline[1024];
        if (y700_sim || is_vk_adreno) {
            /* Match jni_bridge.cpp Y700 Gen 5 preset command line 1:1 for workload parity */
            const char *hrs_env = getenv("GTA4_HIGH_RES_SHADOWS");
            unsigned sh_q = (y700_preset == 0)
                ? ((hrs_env && hrs_env[0]) ? ((hrs_env[0] == '1') ? 3u : 2u) : 1u)
                : ((hrs_env && hrs_env[0]) ? ((hrs_env[0] == '1') ? 3u : 2u) : 2u);
            unsigned vd = (y700_preset == 1) ? 15u : 12u;
            unsigned dq = (y700_preset == 1) ? 12u : 10u;
            unsigned wq = (y700_preset == 2) ? 2u : 1u;
            snprintf(cmdline, sizeof(cmdline),
                     "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 "
                     "-availablevidmem 2048 -width %u -height %u -refreshrate %u "
                     "-texturequality 2 -renderquality 2 -shadowquality %u -reflectionquality 1 -waterquality %u "
                     "-viewdistance %u -detailquality %u -noswapdelay -novblank -windowed%s%s",
                     out_w, out_h, req_hz, sh_q, wq, vd, dq, ep_flag, bench_flag);
        } else if (!rp6_sim && is_metal) {
            snprintf(cmdline, sizeof(cmdline),
                     "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 "
                     "-availablevidmem 3072 -width %u -height %u -refreshrate %u "
                     "-texturequality 2 -renderquality 4 -shadowquality 3 -shadowdensity 0 "
                     "-viewdistance 40 -detailquality 50 -reflectionresolution 4 -waterquality 3 -windowed%s%s",
                     req_w, req_h, req_hz, ep_flag, bench_flag);
        } else if (!rp6_sim) {
            snprintf(cmdline, sizeof(cmdline),
                     "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 "
                     "-availablevidmem 1792 -width %u -height %u -refreshrate %u "
                     "-texturequality 2 -renderquality 4 -shadowquality 3 -shadowdensity 0 "
                     "-viewdistance 25 -detailquality 35 -windowed%s%s",
                     req_w, req_h, req_hz, ep_flag, bench_flag);
        } else {
            snprintf(cmdline, sizeof(cmdline),
                     "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 "
                     "-availablevidmem 2048 -width %u -height %u -refreshrate %u "
                     "-texturequality 2 -renderquality 4 -shadowquality 3 -shadowdensity 0 "
                     "-viewdistance 25 -detailquality 35 -windowed%s%s",
                     req_w, req_h, req_hz, ep_flag, bench_flag);
        }
        gta4_win32_set_command_line(cmdline);
        if (is_metal) {
            if (upscaler_mode != GTA4_UPSCALER_OFF) {
                fprintf(stderr,
                        "[host] Graphics Backend: Native Apple Metal (%s %ux%u -> %ux%u, Native HUD=%s)\n",
                        (upscaler_mode == GTA4_UPSCALER_METALFX) ? "MetalFX" : "RCAS",
                        req_w, req_h, out_w, out_h, hud_native_res ? "on" : "off");
            } else {
                fprintf(stderr,
                        "[host] Graphics Backend: Native Apple Metal (Upscaler=off %ux%u, Native HUD=%s)\n",
                        req_w, req_h, hud_native_res ? "on" : "off");
            }
        } else if (is_vk_adreno) {
            fprintf(stderr,
                    "[host] Graphics Backend: Y700 Adreno 840 Native Vulkan 1.4 Sim (preset=%d, Native UI=%ux%u, SGSR2=%s)\n",
                    y700_preset, out_w, out_h, (upscaler_mode != GTA4_UPSCALER_OFF) ? "on" : "off");
        } else {
            fprintf(stderr, "[host] Graphics Backend: dxvk-native Vulkan (%ux%u)\n", req_w, req_h);
        }
        fprintf(stderr,
                "[host] %s ACTIVE: %ux%u@%uHz, pacer=%s, episode=%s, UI=%.2fx, fonts=%d, buttons=%d\n",
                (rp6_sim && benchmark) ? "RP6+Benchmark" :
                (benchmark ? "Official Benchmark" : (rp6_sim ? "RP6 Sim" :
                                                     (is_metal ? "M4 Retina Ultra" : "Desktop macOS Ultra"))),
                req_w, req_h, req_hz,
                effective_pacer ? "on" : "uncapped",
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
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    g_prof_main_cpu = &cpu;
#endif

    fprintf(stderr,
            "[host] Main thread ready: ESP=0x%08X FS_BASE=0x%08X TLS_ARR0=0x%08X "
            "Entry=0x%08X (lifted=%u)\n",
            cpu.esp, cpu.fs_base, rd32(tib_va + GTA4_TIB_OFF_TLS_ARRAY),
            pe.entry_point_va, g_gta4_lifted_count);

    int exit_code = 0;
#ifdef __APPLE__
    if (!boot_verify_only) {
        gta4_mac_init_main_thread_sdl(headless ? 1 : 0);

        mac_guest_main_args_t margs;
        margs.cpu        = &cpu;
        margs.entry_va   = pe.entry_point_va;
        margs.exit_code  = 0;
        margs.guest_done = 0;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        pthread_t guest_thr;
        if (pthread_create(&guest_thr, &attr, mac_guest_main_thread, &margs) != 0) {
            pthread_attr_destroy(&attr);
            fprintf(stderr, "[host] Failed to spawn GTA4_Main pthread\n");
            return 1;
        }
        pthread_attr_destroy(&attr);

        gta4_mac_run_main_event_loop(&margs.guest_done);
        pthread_join(guest_thr, NULL);
        exit_code = margs.exit_code;
    } else
#endif
    {
        gta4_tls_set_current_cpu(&cpu);
        gta4_tls_run_callbacks(&cpu, GTA4_DLL_PROCESS_ATTACH);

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
    }

    gta4_win32_request_process_exit(exit_code);
    write_rp6_report_json();
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    gta4_prof_dump();
#endif
    if (!boot_verify_only) {
        gta4_qa_autopilot_shutdown();
        (void)gta4_d3d9_api_telem_flush_env();
        gta4_audio_shutdown();
        fflush(stderr);
        fflush(stdout);
        gta4_pgo_flush_profile();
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
