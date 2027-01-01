/*
 * runtime/win32/kernel32_shim.c
 *
 * Clean-room Win32 KERNEL32.dll HLE covering all 167 static imports of
 * GTAIV.exe (v1.2.0.59) + runtime VFS / atomic save / VirtualAlloc / SLIST /
 * TLS / SafeSEH / tri-cluster affinity integration.
 *
 * Portable across Linux x86_64 and Android ARM64 (POSIX + pthreads + 64-bit off_t).
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include "win32_common.h"
#include "semaphore_wake.h"
#include "../core/dispatch.h"
#include "../core/flight_recorder.h"
#include "../core/mem.h"
#include "../core/tls_seh.h"
#include "../vcomp/sched_rp6.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Global process / path / UI scale state
 * ============================================================================ */
static char g_game_dir[1024]          = ".";
static char g_game_writable_dir[1024] = ".";
static int  g_writable_dir_explicit   = 0;
static char g_docs_dir[1024]          = "";
static char g_save_override_dir[1024] = "";
static char g_cwd_win[1024]           = "C:\\GTAIV";
static char g_exe_win[1024]           = "C:\\GTAIV\\GTAIV.exe";
static char g_cmdline_override[2048]  = "";

static uint32_t g_cmdline_a_va   = 0u;
static uint32_t g_cmdline_w_va   = 0u;
static uint32_t g_env_w_va       = 0u;
static uint32_t g_process_heap   = 0x00100000u;
static uint32_t g_std_handles[3] = { 0xFFFFFF01u, 0xFFFFFF02u, 0xFFFFFF03u };

static _Thread_local uint32_t g_tls_last_error      = 0u;
static _Thread_local uint32_t g_tls_tid             = 0u;
static _Thread_local int      g_tls_thread_priority = 0;
static _Thread_local uint32_t g_tls_tib_va          = 0u;
static _Thread_local uint32_t g_tls_stack_bottom    = 0u;
static _Thread_local uint32_t g_tls_stack_size      = 0u;
static uint32_t               g_next_tid            = 2000u;

static int                    g_shutting_down       = 0;
static int                    g_exit_code           = 0;
static int                    g_has_main_exit_jmpbuf = 0;
static _Thread_local jmp_buf *g_tls_main_exit_jmpbuf = NULL;
static _Thread_local jmp_buf *g_tls_worker_exit_jmpbuf = NULL;

static inline void gta4_win32_maybe_unwind_worker(void) {
    if (__builtin_expect(gta4_win32_is_shutting_down() != 0, 0) &&
        g_tls_worker_exit_jmpbuf != NULL &&
        g_tls_main_exit_jmpbuf == NULL) {
        jmp_buf *jb = g_tls_worker_exit_jmpbuf;
        g_tls_worker_exit_jmpbuf = NULL;
        longjmp(*jb, 1);
    }
}

#ifdef __APPLE__
__attribute__((weak)) int gta4_fr_register_thread(const char *name, CPU *cpu_ptr) {
    (void)name;
    (void)cpu_ptr;
    return -1;
}
__attribute__((weak)) void gta4_fr_unregister_thread(int slot_idx) {
    (void)slot_idx;
}
static inline int k32_fr_register_worker(const char *name, CPU *cpu_ptr) {
    return gta4_fr_register_thread(name, cpu_ptr);
}
static inline void k32_fr_unregister_worker(int slot_idx) {
    gta4_fr_unregister_thread(slot_idx);
}
#else
__attribute__((weak)) extern int  gta4_fr_register_thread(const char *name, CPU *cpu_ptr);
__attribute__((weak)) extern void gta4_fr_unregister_thread(int slot_idx);
static inline int k32_fr_register_worker(const char *name, CPU *cpu_ptr) {
    return gta4_fr_register_thread ? gta4_fr_register_thread(name, cpu_ptr) : -1;
}
static inline void k32_fr_unregister_worker(int slot_idx) {
    if (gta4_fr_unregister_thread) {
        gta4_fr_unregister_thread(slot_idx);
    }
}
#endif

static int                    g_app_paused          = 0;
static pthread_mutex_t        g_pause_lock          = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t         g_pause_cv;
static pthread_once_t         g_pause_cv_once       = PTHREAD_ONCE_INIT;

static pthread_mutex_t        g_active_threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t         g_active_threads_cv;
static pthread_once_t         g_active_threads_cv_once = PTHREAD_ONCE_INIT;
static uint32_t               g_active_guest_threads = 0u;

static gta4_episode_t         g_episode             = GTA4_EPISODE_IV;
#if defined(__ANDROID__)
static gta4_ui_scale_mode_t   g_ui_scale            = GTA4_UI_SCALE_RP6_DEFAULT;
#else
static gta4_ui_scale_mode_t   g_ui_scale            = GTA4_UI_SCALE_ORIGINAL;
#endif

static void init_monotonic_cond(pthread_cond_t *cv) {
#ifdef __APPLE__
    pthread_cond_init(cv, NULL);
#else
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &attr);
    pthread_condattr_destroy(&attr);
#endif
}

static int cond_timedwait_monotonic_abs(pthread_cond_t *cv, pthread_mutex_t *mtx,
                                        const struct timespec *deadline) {
#ifdef __APPLE__
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > deadline->tv_sec ||
        (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec)) {
        return ETIMEDOUT;
    }
    struct timespec rel;
    rel.tv_sec  = deadline->tv_sec - now.tv_sec;
    rel.tv_nsec = deadline->tv_nsec - now.tv_nsec;
    if (rel.tv_nsec < 0) {
        rel.tv_sec  -= 1;
        rel.tv_nsec += 1000000000L;
    }
    return pthread_cond_timedwait_relative_np(cv, mtx, &rel);
#else
    return pthread_cond_timedwait(cv, mtx, deadline);
#endif
}

static void pause_init_cv_once(void) { init_monotonic_cond(&g_pause_cv); }
static inline void pause_ensure_cv_init(void) { pthread_once(&g_pause_cv_once, pause_init_cv_once); }
static void active_threads_init_cv_once(void) { init_monotonic_cond(&g_active_threads_cv); }
static inline void active_threads_ensure_cv_init(void) { pthread_once(&g_active_threads_cv_once, active_threads_init_cv_once); }

/* ============================================================================
 * 2-Way Set-Associative Case-Insensitive Path Resolution Cache (4096 x 2)
 * ============================================================================ */
#define GTA4_PATH_CACHE_SETS 4096u
#define GTA4_PATH_CACHE_WAYS 2u
#define GTA4_PATH_KEY_CAP    192u
#define GTA4_PATH_VAL_CAP    308u

typedef struct {
    uint32_t gen;
    uint32_t hash;
    uint8_t  is_abs;
    uint8_t  not_found;
    uint8_t  pad[2];
    char     key_lower[GTA4_PATH_KEY_CAP];
    char     host_path[GTA4_PATH_VAL_CAP];
} path_cache_slot_t;

_Static_assert(sizeof(path_cache_slot_t) == 512, "path_cache_slot_t must be 512 bytes");

static pthread_mutex_t   g_path_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static path_cache_slot_t g_path_cache[GTA4_PATH_CACHE_SETS][GTA4_PATH_CACHE_WAYS];
static uint8_t           g_path_cache_victim[GTA4_PATH_CACHE_SETS];
static uint32_t          g_path_cache_gen     = 1u;
static uint64_t          g_path_cache_lookups = 0ull;
static uint64_t          g_path_cache_hits    = 0ull;
static uint32_t          g_fadvise_willneed_count = 0u;

void gta4_win32_invalidate_path_cache(void) {
    pthread_mutex_lock(&g_path_cache_lock);
    g_path_cache_gen++;
    if (g_path_cache_gen == 0u) {
        memset(g_path_cache, 0, sizeof(g_path_cache));
        g_path_cache_gen = 1u;
    }
    pthread_mutex_unlock(&g_path_cache_lock);
}

void gta4_win32_get_path_cache_stats(uint64_t *out_lookups, uint64_t *out_hits, uint32_t *out_fadv_willneed) {
    pthread_mutex_lock(&g_path_cache_lock);
    if (out_lookups) *out_lookups = g_path_cache_lookups;
    if (out_hits)    *out_hits    = g_path_cache_hits;
    pthread_mutex_unlock(&g_path_cache_lock);
    if (out_fadv_willneed) {
        *out_fadv_willneed = __atomic_load_n(&g_fadvise_willneed_count, __ATOMIC_RELAXED);
    }
}

static int path_cache_make_key(const char *rel_path, uint8_t is_abs,
                               char out_key[GTA4_PATH_KEY_CAP], uint32_t *out_hash) {
    const char *p = rel_path;
    while (*p == '/') p++;
    uint32_t h = 2166136261u ^ (is_abs ? 0x9E3779B9u : 0u);
    size_t k = 0;
    int prev_slash = 0;
    for (; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '/') {
            if (prev_slash) continue;
            prev_slash = 1;
        } else {
            prev_slash = 0;
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + ('a' - 'A'));
        }
        if (k + 1 >= GTA4_PATH_KEY_CAP) return 0;
        out_key[k++] = (char)ch;
        h ^= (uint32_t)ch;
        h *= 16777619u;
    }
    while (k > 0 && out_key[k - 1] == '/') k--;
    out_key[k] = '\0';
    if (h == 0u) h = 1u;
    *out_hash = h;
    return 1;
}

static int path_cache_lookup(uint8_t is_abs, uint32_t hash, const char *key_lower,
                             int for_write, char *out, size_t cap) {
    uint32_t set_idx = hash & (GTA4_PATH_CACHE_SETS - 1u);
    pthread_mutex_lock(&g_path_cache_lock);
    g_path_cache_lookups++;
    for (uint32_t w = 0; w < GTA4_PATH_CACHE_WAYS; ++w) {
        path_cache_slot_t *s = &g_path_cache[set_idx][w];
        if (s->gen == g_path_cache_gen && s->hash == hash && s->is_abs == is_abs &&
            strcmp(s->key_lower, key_lower) == 0) {
            if (s->not_found && for_write) {
                s->gen = 0u;
                pthread_mutex_unlock(&g_path_cache_lock);
                return 0;
            }
            g_path_cache_victim[set_idx] = (uint8_t)(1u - w);
            snprintf(out, cap, "%s", s->host_path);
            g_path_cache_hits++;
            pthread_mutex_unlock(&g_path_cache_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_path_cache_lock);
    return 0;
}

static void path_cache_store(uint8_t is_abs, uint32_t hash, const char *key_lower,
                             const char *resolved_host, uint8_t not_found) {
    size_t hlen = strlen(resolved_host);
    if (hlen == 0 || hlen >= GTA4_PATH_VAL_CAP) return;

    uint32_t set_idx = hash & (GTA4_PATH_CACHE_SETS - 1u);
    pthread_mutex_lock(&g_path_cache_lock);
    uint32_t target_way = g_path_cache_victim[set_idx] & 1u;
    for (uint32_t w = 0; w < GTA4_PATH_CACHE_WAYS; ++w) {
        const path_cache_slot_t *s = &g_path_cache[set_idx][w];
        if (s->gen != g_path_cache_gen) {
            target_way = w;
            break;
        }
        if (s->hash == hash && s->is_abs == is_abs && strcmp(s->key_lower, key_lower) == 0) {
            target_way = w;
            break;
        }
    }
    path_cache_slot_t *dst = &g_path_cache[set_idx][target_way];
    dst->gen       = g_path_cache_gen;
    dst->hash      = hash;
    dst->is_abs    = is_abs;
    dst->not_found = not_found;
    snprintf(dst->key_lower, GTA4_PATH_KEY_CAP, "%s", key_lower);
    memcpy(dst->host_path, resolved_host, hlen + 1);
    g_path_cache_victim[set_idx] = (uint8_t)(1u - target_way);
    pthread_mutex_unlock(&g_path_cache_lock);
}

/* ============================================================================
 * Virtual Memory-Backed VFS Overlay Registry
 * (hud.dat / frontend_360.dat / RadioLogo.dat / fonts.dat + custom hooks)
 * ============================================================================ */
#define GTA4_MAX_VIRTUAL_FILES 32

typedef struct {
    int      used;
    char     rel_lower[256];
    uint8_t *data;
    size_t   size;
} vfs_virtual_file_t;

static pthread_mutex_t     g_vfs_lock        = PTHREAD_MUTEX_INITIALIZER;
static vfs_virtual_file_t  g_vfiles[GTA4_MAX_VIRTUAL_FILES];
static gta4_vfs_overlay_cb g_vfs_overlay_cb  = NULL;
static void               *g_vfs_overlay_usr = NULL;

static void normalize_rel_lower(const char *in_path, char *out, size_t cap) {
    if (!in_path || !out || cap == 0u) return;
    const char *p = in_path;
    if (strncmp(p, "\\\\?\\", 4) == 0) p += 4;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') p++;
        if (strncasecmp(p, "GTAIV\\", 6) == 0 || strncasecmp(p, "GTAIV/", 6) == 0) {
            p += 6;
        }
    } else if (g_game_dir[0] && strcmp(g_game_dir, ".") != 0) {
        size_t gl = strlen(g_game_dir);
        if (strncmp(p, g_game_dir, gl) == 0 && (p[gl] == '/' || p[gl] == '\\' || p[gl] == '\0')) {
            p += gl;
            if (*p == '/' || *p == '\\') p++;
        }
    }
    while (*p == '/' || *p == '\\' || (p[0] == '.' && (p[1] == '/' || p[1] == '\\'))) {
        if (p[0] == '.') p += 2;
        else p++;
    }
    size_t k = 0u;
    int prev_slash = 0;
    for (; *p && k + 1u < cap; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\\') ch = '/';
        if (ch == '/') {
            if (prev_slash) continue;
            prev_slash = 1;
        } else {
            prev_slash = 0;
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + ('a' - 'A'));
        }
        out[k++] = (char)ch;
    }
    while (k > 0u && out[k - 1u] == '/') k--;
    out[k] = '\0';
}

static int is_ui_dat_overlay_target(const char *rel_lower) {
    const char *base = strrchr(rel_lower, '/');
    base = base ? (base + 1) : rel_lower;
    return (strcmp(base, "hud.dat") == 0 ||
            strcmp(base, "frontend_360.dat") == 0 ||
            strcmp(base, "radiologo.dat") == 0 ||
            strcmp(base, "visualsettings.dat") == 0 ||
            strcmp(base, "american.gxt") == 0);
}

void gta4_vfs_register_overlay_hook(gta4_vfs_overlay_cb cb, void *user) {
    pthread_mutex_lock(&g_vfs_lock);
    g_vfs_overlay_cb  = cb;
    g_vfs_overlay_usr = user;
    pthread_mutex_unlock(&g_vfs_lock);
}

int gta4_vfs_set_virtual_file(const char *rel_path, const void *data, size_t size) {
    if (!rel_path || (!data && size > 0u)) return -1;
    char key[256];
    normalize_rel_lower(rel_path, key, sizeof(key));
    if (!key[0]) return -1;

    uint8_t *copy = NULL;
    if (size > 0u) {
        copy = (uint8_t *)malloc(size);
        if (!copy) return -1;
        memcpy(copy, data, size);
    }

    pthread_mutex_lock(&g_vfs_lock);
    int slot = -1;
    for (int i = 0; i < GTA4_MAX_VIRTUAL_FILES; ++i) {
        if (g_vfiles[i].used && strcmp(g_vfiles[i].rel_lower, key) == 0) {
            free(g_vfiles[i].data);
            g_vfiles[i].data = copy;
            g_vfiles[i].size = size;
            pthread_mutex_unlock(&g_vfs_lock);
            return 0;
        }
        if (slot < 0 && !g_vfiles[i].used) slot = i;
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_vfs_lock);
        free(copy);
        return -1;
    }
    g_vfiles[slot].used = 1;
    snprintf(g_vfiles[slot].rel_lower, sizeof(g_vfiles[slot].rel_lower), "%s", key);
    g_vfiles[slot].data = copy;
    g_vfiles[slot].size = size;
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

void gta4_vfs_clear_virtual_files(void) {
    pthread_mutex_lock(&g_vfs_lock);
    for (int i = 0; i < GTA4_MAX_VIRTUAL_FILES; ++i) {
        if (g_vfiles[i].used) {
            free(g_vfiles[i].data);
            g_vfiles[i].data = NULL;
            g_vfiles[i].size = 0u;
            g_vfiles[i].used = 0;
        }
    }
    pthread_mutex_unlock(&g_vfs_lock);
}

static int vfs_try_open_memory(const char *win_path, const char *host_path,
                               uint8_t **out_buf, size_t *out_size, int *out_need_free) {
    char rel_lower[256];
    normalize_rel_lower(win_path, rel_lower, sizeof(rel_lower));
    if (!rel_lower[0]) return 0;

    pthread_mutex_lock(&g_vfs_lock);
    gta4_vfs_overlay_cb cb = g_vfs_overlay_cb;
    void *usr = g_vfs_overlay_usr;
    for (int i = 0; i < GTA4_MAX_VIRTUAL_FILES; ++i) {
        if (g_vfiles[i].used && strcmp(g_vfiles[i].rel_lower, rel_lower) == 0) {
            uint8_t *dup = NULL;
            if (g_vfiles[i].size > 0u) {
                dup = (uint8_t *)malloc(g_vfiles[i].size);
                if (!dup) {
                    pthread_mutex_unlock(&g_vfs_lock);
                    return 0;
                }
                memcpy(dup, g_vfiles[i].data, g_vfiles[i].size);
            }
            *out_buf       = dup;
            *out_size      = g_vfiles[i].size;
            *out_need_free = 1;
            pthread_mutex_unlock(&g_vfs_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_vfs_lock);

    if (cb && cb(rel_lower, host_path, out_buf, out_size, out_need_free, usr)) {
        return 1;
    }

    /* Built-in fallback pass-through for hud.dat / frontend_360.dat / RadioLogo.dat / fonts.dat
     * when Y700 UI scaling is active and no external rage_fixes overlay has claimed it yet:
     * keep host disk read so disk modifications or non-hooked runs stay lossless. */
    (void)is_ui_dat_overlay_target;
    return 0;
}

/* ============================================================================
 * Directory & command-line configuration
 * ============================================================================ */
static void mkdir_p(const char *path) {
    if (!path || !path[0]) return;
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static pthread_mutex_t g_dir_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static int  g_docs_dir_ready = 0;
static char g_cached_docs_dir[1024] = "";
static char g_cached_docs_env[1024] = "";
static int  g_save_dir_ready = 0;
static char g_cached_save_dir[1024] = "";
static int  g_prof_dir_ready = 0;
static int  g_prof_dir_created = 0;
static char g_cached_prof_dir[1280] = "";
static char g_cached_prof_id8[16] = "";
static char g_cached_prof_env[1024] = "";

static void invalidate_dir_cache(void) {
    pthread_mutex_lock(&g_dir_cache_lock);
    g_docs_dir_ready = 0;
    g_cached_docs_dir[0] = '\0';
    g_cached_docs_env[0] = '\0';
    g_save_dir_ready = 0;
    g_cached_save_dir[0] = '\0';
    g_prof_dir_ready = 0;
    g_prof_dir_created = 0;
    g_cached_prof_dir[0] = '\0';
    g_cached_prof_id8[0] = '\0';
    g_cached_prof_env[0] = '\0';
    pthread_mutex_unlock(&g_dir_cache_lock);
}

void gta4_win32_set_game_dir(const char *dir) {
    if (!dir || !dir[0]) return;
    snprintf(g_game_dir, sizeof(g_game_dir), "%s", dir);
    size_t n = strlen(g_game_dir);
    while (n > 1u && g_game_dir[n - 1u] == '/') g_game_dir[--n] = '\0';
    if (!g_writable_dir_explicit) {
#ifdef __APPLE__
        const char *home = getenv("HOME");
        if (home && home[0]) {
            snprintf(g_game_writable_dir, sizeof(g_game_writable_dir),
                     "%s/Library/Application Support/gta4-recomp", home);
        } else {
            snprintf(g_game_writable_dir, sizeof(g_game_writable_dir), "%s", g_game_dir);
        }
#else
        snprintf(g_game_writable_dir, sizeof(g_game_writable_dir), "%s", g_game_dir);
#endif
    }
    invalidate_dir_cache();
    gta4_win32_invalidate_path_cache();
}

void gta4_win32_set_writable_base_dir(const char *dir) {
    if (!dir || !dir[0]) return;
    g_writable_dir_explicit = 1;
    snprintf(g_game_writable_dir, sizeof(g_game_writable_dir), "%s", dir);
    size_t n = strlen(g_game_writable_dir);
    while (n > 1u && g_game_writable_dir[n - 1u] == '/') g_game_writable_dir[--n] = '\0';
    mkdir_p(g_game_writable_dir);
    invalidate_dir_cache();
}

const char *gta4_win32_get_game_dir(void) { return g_game_dir; }
const char *gta4_win32_get_writable_base_dir(void) { return g_game_writable_dir; }

void gta4_win32_set_docs_dir(const char *dir) {
    if (dir && dir[0]) {
        snprintf(g_docs_dir, sizeof(g_docs_dir), "%s", dir);
        size_t n = strlen(g_docs_dir);
        while (n > 1u && g_docs_dir[n - 1u] == '/') g_docs_dir[--n] = '\0';
    } else {
        g_docs_dir[0] = '\0';
    }
    invalidate_dir_cache();
}

const char *gta4_win32_get_docs_dir(char *out_dir, size_t cap) {
    if (!out_dir || cap == 0u) return NULL;
    const char *env_raw = (g_docs_dir[0] == '\0') ? getenv("GTA4_DOCS_DIR") : NULL;
    const char *env_chk = (env_raw && env_raw[0]) ? env_raw : "";
    pthread_mutex_lock(&g_dir_cache_lock);
    if (g_docs_dir_ready && strcmp(g_cached_docs_env, env_chk) == 0) {
        snprintf(out_dir, cap, "%s", g_cached_docs_dir);
        pthread_mutex_unlock(&g_dir_cache_lock);
        return out_dir;
    }
    pthread_mutex_unlock(&g_dir_cache_lock);

    const char *env_docs = g_docs_dir[0] ? g_docs_dir : env_raw;
    if (env_docs && env_docs[0]) {
        snprintf(out_dir, cap, "%s", env_docs);
    } else {
#ifdef __APPLE__
        const char *home = getenv("HOME");
        if (!g_writable_dir_explicit && home && home[0]) {
            snprintf(out_dir, cap, "%s/Library/Application Support/gta4-recomp", home);
        } else {
            snprintf(out_dir, cap, "%s/gta4_save", g_game_writable_dir);
        }
#else
        snprintf(out_dir, cap, "%s/gta4_save", g_game_writable_dir);
#endif
    }
    mkdir_p(out_dir);
    pthread_mutex_lock(&g_dir_cache_lock);
    snprintf(g_cached_docs_dir, sizeof(g_cached_docs_dir), "%s", out_dir);
    snprintf(g_cached_docs_env, sizeof(g_cached_docs_env), "%s", env_chk);
    g_docs_dir_ready = 1;
    pthread_mutex_unlock(&g_dir_cache_lock);
    return out_dir;
}

static int copy_file_atomic(const char *src_path, const char *dst_path);

const char *gta4_win32_get_save_dir(char *out_dir, size_t cap) {
    if (!out_dir || cap == 0u) return NULL;
    const char *env_raw = (g_docs_dir[0] == '\0') ? getenv("GTA4_DOCS_DIR") : NULL;
    const char *env_chk = (env_raw && env_raw[0]) ? env_raw : "";
    pthread_mutex_lock(&g_dir_cache_lock);
    if (g_save_dir_ready && g_docs_dir_ready && strcmp(g_cached_docs_env, env_chk) == 0) {
        snprintf(out_dir, cap, "%s", g_cached_save_dir);
        pthread_mutex_unlock(&g_dir_cache_lock);
        return out_dir;
    }
    pthread_mutex_unlock(&g_dir_cache_lock);

    char docs[1024];
    if (!gta4_win32_get_docs_dir(docs, sizeof(docs))) return NULL;
    snprintf(out_dir, cap, "%s/Rockstar Games/GTA IV", docs);
    mkdir_p(out_dir);
    pthread_mutex_lock(&g_dir_cache_lock);
    snprintf(g_cached_save_dir, sizeof(g_cached_save_dir), "%s", out_dir);
    g_save_dir_ready = 1;
    pthread_mutex_unlock(&g_dir_cache_lock);
    return out_dir;
}

void gta4_win32_set_save_override_dir(const char *dir) {
    if (dir && dir[0]) {
        snprintf(g_save_override_dir, sizeof(g_save_override_dir), "%s", dir);
        size_t n = strlen(g_save_override_dir);
        while (n > 1u && (g_save_override_dir[n - 1u] == '/' || g_save_override_dir[n - 1u] == '\\')) {
            g_save_override_dir[--n] = '\0';
        }
        mkdir_p(g_save_override_dir);
    } else {
        g_save_override_dir[0] = '\0';
    }
    invalidate_dir_cache();
    gta4_win32_invalidate_path_cache();
}

const char *gta4_win32_get_save_override_dir(void) {
    if (g_save_override_dir[0]) return g_save_override_dir;
    const char *env = getenv("GTA4_SAVE_DIR");
    return (env && env[0]) ? env : NULL;
}

static int is_atomic_tmp_seq_suffix(const char *s) {
    if (!s || !s[0]) return 0;
    for (const char *p = s; *p; ++p) {
        if (!isdigit((unsigned char)*p) && *p != '.') return 0;
    }
    return 1;
}

static int is_atomic_sidecar_name(const char *name) {
    if (!name || !name[0]) return 0;
    if (strcmp(name, ".DS_Store") == 0) return 1;
    if (name[0] == '.' && name[1] == '_') return 1;
    size_t len = strlen(name);
    if (len >= 4u && (strcasecmp(name + len - 4u, ".tmp") == 0 ||
                      strcasecmp(name + len - 4u, ".bak") == 0)) return 1;
    for (const char *p = name; *p; ++p) {
        if (strncasecmp(p, ".tmp.", 5) == 0 && is_atomic_tmp_seq_suffix(p + 5)) {
            return 1;
        }
        if (strncasecmp(p, ".bak", 4) == 0) {
            char after = p[4];
            if (after == '\0' || after == '.' || isdigit((unsigned char)after)) {
                return 1;
            }
        }
    }
    return 0;
}

static int is_8hex_dir_name(const char *s) {
    if (!s) return 0;
    for (int i = 0; i < 8; ++i) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return s[8] == '\0';
}

static int dir_has_sgta4_files(const char *dir) {
    if (!dir || !dir[0]) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strncasecmp(ent->d_name, "SGTA4", 5) == 0 && !is_atomic_sidecar_name(ent->d_name)) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

const char *gta4_win32_get_profile_save_dir(char *out_dir, size_t cap,
                                            char *out_prof_id8, size_t id_cap,
                                            int create_if_missing) {
    if (!out_dir || cap == 0u) return NULL;
    const char *ovr = gta4_win32_get_save_override_dir();
    const char *ovr_chk = (ovr && ovr[0]) ? ovr : "";
    const char *docs_env_raw = (g_docs_dir[0] == '\0') ? getenv("GTA4_DOCS_DIR") : NULL;
    const char *docs_env_chk = (docs_env_raw && docs_env_raw[0]) ? docs_env_raw : "";
    pthread_mutex_lock(&g_dir_cache_lock);
    if (g_prof_dir_ready && (!create_if_missing || g_prof_dir_created) &&
        strcmp(g_cached_prof_env, ovr_chk) == 0 &&
        strcmp(g_cached_docs_env, docs_env_chk) == 0) {
        snprintf(out_dir, cap, "%s", g_cached_prof_dir);
        if (out_prof_id8 && id_cap > 0u) snprintf(out_prof_id8, id_cap, "%s", g_cached_prof_id8);
        pthread_mutex_unlock(&g_dir_cache_lock);
        return out_dir;
    }
    pthread_mutex_unlock(&g_dir_cache_lock);

    char prof_id[16] = "F0000001";
    if (ovr && ovr[0]) {
        snprintf(out_dir, cap, "%s", ovr);
        size_t n = strlen(out_dir);
        while (n > 1u && (out_dir[n - 1u] == '/' || out_dir[n - 1u] == '\\')) {
            out_dir[--n] = '\0';
        }
        if (create_if_missing) mkdir_p(out_dir);
        if (out_prof_id8 && id_cap > 0u) snprintf(out_prof_id8, id_cap, "%s", prof_id);
        pthread_mutex_lock(&g_dir_cache_lock);
        snprintf(g_cached_prof_dir, sizeof(g_cached_prof_dir), "%s", out_dir);
        snprintf(g_cached_prof_id8, sizeof(g_cached_prof_id8), "%s", prof_id);
        snprintf(g_cached_prof_env, sizeof(g_cached_prof_env), "%s", ovr_chk);
        snprintf(g_cached_docs_env, sizeof(g_cached_docs_env), "%s", docs_env_chk);
        g_prof_dir_ready = 1;
        if (create_if_missing) g_prof_dir_created = 1;
        pthread_mutex_unlock(&g_dir_cache_lock);
        return out_dir;
    }

    char docs[1024];
    if (!gta4_win32_get_docs_dir(docs, sizeof(docs))) return NULL;

    char profiles_root[1200];
    snprintf(profiles_root, sizeof(profiles_root), "%s/Rockstar Games/GTA IV/Profiles", docs);

    char default_dir[1280];
    snprintf(default_dir, sizeof(default_dir), "%s/%s", profiles_root, prof_id);

    /* If default F0000001 has no saves yet, adopt an existing Windows PC <8-hex> profile folder with SGTA4* files. */
    if (!dir_has_sgta4_files(default_dir)) {
        DIR *pd = opendir(profiles_root);
        if (pd) {
            struct dirent *ent;
            while ((ent = readdir(pd)) != NULL) {
                if (!is_8hex_dir_name(ent->d_name)) continue;
                char cand[1280];
                struct stat st;
                snprintf(cand, sizeof(cand), "%s/%s", profiles_root, ent->d_name);
                if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode) && dir_has_sgta4_files(cand)) {
                    for (int i = 0; i < 8; ++i) {
                        prof_id[i] = (char)toupper((unsigned char)ent->d_name[i]);
                    }
                    prof_id[8] = '\0';
                    break;
                }
            }
            closedir(pd);
        }
    }

    snprintf(out_dir, cap, "%s/%s", profiles_root, prof_id);
    if (create_if_missing) {
        mkdir_p(out_dir);

        /* Convenience bridge: <docs_dir>/savegames <-> Profiles/<prof_id> */
        char link_path[1200];
        char rel_target[128];
        snprintf(link_path, sizeof(link_path), "%s/savegames", docs);
        snprintf(rel_target, sizeof(rel_target), "Rockstar Games/GTA IV/Profiles/%s", prof_id);
        struct stat lst;
        if (lstat(link_path, &lst) != 0) {
            (void)symlink(rel_target, link_path);
        } else if (S_ISLNK(lst.st_mode)) {
            char cur_target[512];
            ssize_t rlen = readlink(link_path, cur_target, sizeof(cur_target) - 1u);
            if (rlen >= 0) {
                cur_target[rlen] = '\0';
                if (strcmp(cur_target, rel_target) != 0) {
                    unlink(link_path);
                    (void)symlink(rel_target, link_path);
                }
            }
        } else if (S_ISDIR(lst.st_mode)) {
            /* If user placed SGTA4* files inside a real savegames/ folder, import missing slots into active profile. */
            DIR *sd = opendir(link_path);
            if (sd) {
                struct dirent *ent;
                while ((ent = readdir(sd)) != NULL) {
                    if (strncasecmp(ent->d_name, "SGTA4", 5) != 0 || is_atomic_sidecar_name(ent->d_name)) continue;
                    char src_f[1400], dst_f[1400];
                    struct stat sst, dst;
                    snprintf(src_f, sizeof(src_f), "%s/%s", link_path, ent->d_name);
                    snprintf(dst_f, sizeof(dst_f), "%s/%s", out_dir, ent->d_name);
                    if (stat(src_f, &sst) == 0 && S_ISREG(sst.st_mode) && stat(dst_f, &dst) != 0) {
                        (void)copy_file_atomic(src_f, dst_f);
                    }
                }
                closedir(sd);
            }
        }
    }

    if (out_prof_id8 && id_cap > 0u) snprintf(out_prof_id8, id_cap, "%s", prof_id);
    pthread_mutex_lock(&g_dir_cache_lock);
    snprintf(g_cached_prof_dir, sizeof(g_cached_prof_dir), "%s", out_dir);
    snprintf(g_cached_prof_id8, sizeof(g_cached_prof_id8), "%s", prof_id);
    snprintf(g_cached_prof_env, sizeof(g_cached_prof_env), "%s", ovr_chk);
    g_prof_dir_ready = 1;
    if (create_if_missing) g_prof_dir_created = 1;
    pthread_mutex_unlock(&g_dir_cache_lock);
    return out_dir;
}

static int g_benchmark_txt_written = 0;

int gta4_win32_get_benchmark_txt_written(void) {
    return __atomic_load_n(&g_benchmark_txt_written, __ATOMIC_ACQUIRE);
}

void gta4_win32_set_exe_path(const char *win_path) {
    if (win_path && win_path[0]) {
        snprintf(g_exe_win, sizeof(g_exe_win), "%s", win_path);
    }
}

void gta4_win32_set_command_line(const char *cmdline) {
    if (cmdline) {
        snprintf(g_cmdline_override, sizeof(g_cmdline_override), "%s", cmdline);
        g_cmdline_a_va = 0u;
        g_cmdline_w_va = 0u;
    }
}

const char *gta4_win32_get_command_line(void) {
    return g_cmdline_override;
}

void gta4_trilogy_set_episode(gta4_episode_t ep) {
    g_episode = ep;
}

gta4_episode_t gta4_trilogy_get_episode(void) {
    const char *env = getenv("GTA4_EPISODE");
    if (env && env[0]) {
        if (strcasecmp(env, "tlad") == 0) return GTA4_EPISODE_TLAD;
        if (strcasecmp(env, "tbogt") == 0) return GTA4_EPISODE_TBOGT;
        if (strcasecmp(env, "iv") == 0) return GTA4_EPISODE_IV;
    }
    return g_episode;
}

void gta4_win32_set_ui_scale(gta4_ui_scale_mode_t mode) {
    g_ui_scale = mode;
}

gta4_ui_scale_mode_t gta4_win32_get_ui_scale(void) {
    const char *env = getenv("GTA4_UI_SCALE");
    if (env && env[0]) {
        if (strcmp(env, "1.0") == 0 || strcasecmp(env, "original") == 0) return GTA4_UI_SCALE_ORIGINAL;
        if (strcmp(env, "1.4") == 0 || strcmp(env, "1.40") == 0 || strcasecmp(env, "large") == 0) {
            return GTA4_UI_SCALE_LARGE;
        }
        return GTA4_UI_SCALE_RP6_DEFAULT;
    }
    return g_ui_scale;
}

/* ============================================================================
 * LastError, GUID, Time, and Case-Insensitive Path Resolution
 * ============================================================================ */
void gta4_set_last_error(CPU *c, uint32_t err) {
    g_tls_last_error = err;
    if (c && c->fs_base >= GTA4_TIB_BASE && c->fs_base < GTA4_TIB_END) {
        FS_WR32(c, GTA4_TIB_OFF_LAST_ERROR, err);
    }
}

uint32_t gta4_get_last_error(CPU *c) {
    if (c && c->fs_base >= GTA4_TIB_BASE && c->fs_base < GTA4_TIB_END) {
        return FS_RD32(c, GTA4_TIB_OFF_LAST_ERROR);
    }
    return g_tls_last_error;
}

void gta4_read_guid(uint32_t va, gta4_guid_t *out) {
    out->data1 = rd32(va + 0u);
    out->data2 = rd16(va + 4u);
    out->data3 = rd16(va + 6u);
    for (int i = 0; i < 8; ++i) out->data4[i] = rd8(va + 8u + (uint32_t)i);
}

int gta4_guid_eq(const gta4_guid_t *a, const gta4_guid_t *b) {
    return a->data1 == b->data1 && a->data2 == b->data2 &&
           a->data3 == b->data3 && memcmp(a->data4, b->data4, 8) == 0;
}

void gta4_guid_format(const gta4_guid_t *g, char *buf, size_t cap) {
    snprintf(buf, cap, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             g->data1, g->data2, g->data3,
             g->data4[0], g->data4[1], g->data4[2], g->data4[3],
             g->data4[4], g->data4[5], g->data4[6], g->data4[7]);
}

uint64_t gta4_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint64_t unix_to_filetime(time_t sec, long nsec) {
    const uint64_t EPOCH_DIFF = 11644473600ull;
    if (sec < 0) sec = 0;
    return ((uint64_t)sec + EPOCH_DIFF) * 10000000ull + (uint64_t)(nsec / 100);
}

static void resolve_case_insensitive(const char *base_dir, const char *rel_path,
                                     char *out, size_t cap, int for_write, int use_cache) {
    while (rel_path[0] == '.' && (rel_path[1] == '/' || rel_path[1] == '\\')) {
        rel_path += 2;
    }
    if (rel_path[0] == '\0' || strcmp(rel_path, ".") == 0) {
        snprintf(out, cap, "%s", base_dir);
        return;
    }

    uint8_t is_abs = (rel_path[0] == '/') ? 1u : 0u;
    int has_dot_nav = (strstr(rel_path, "..") != NULL) || (strncmp(rel_path, "./", 2) == 0) ||
                      (strstr(rel_path, "/.") != NULL);
    char cache_key[GTA4_PATH_KEY_CAP];
    uint32_t cache_hash = 0u;
    int cacheable = use_cache && (!has_dot_nav) && path_cache_make_key(rel_path, is_abs, cache_key, &cache_hash);
    if (cacheable && path_cache_lookup(is_abs, cache_hash, cache_key, for_write, out, cap)) {
        return;
    }

    char cur[1024];
    if (rel_path[0] == '/') {
        snprintf(cur, sizeof(cur), "/");
        rel_path++;
    } else {
        snprintf(cur, sizeof(cur), "%s", base_dir);
    }

    int all_existed = 1;
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", rel_path);
    char *saveptr = NULL;
    char *tok = strtok_r(copy, "/", &saveptr);
    while (tok) {
        if (strcmp(tok, ".") == 0) {
            tok = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            char *slash = strrchr(cur, '/');
            if (slash && slash != cur) *slash = '\0';
            tok = strtok_r(NULL, "/", &saveptr);
            continue;
        }

        char cand[1024];
        if (strcmp(cur, "/") == 0) {
            snprintf(cand, sizeof(cand), "/%s", tok);
        } else {
            snprintf(cand, sizeof(cand), "%s/%s", cur, tok);
        }

        struct stat st;
#ifdef __APPLE__
        /* On case-insensitive APFS, stat() succeeds with caller casing; walk readdir for canonical d_name */
        int matched = 0;
        DIR *d = opendir(cur);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcasecmp(ent->d_name, tok) == 0) {
                    if (strcmp(cur, "/") == 0) {
                        snprintf(cur, sizeof(cur), "/%s", ent->d_name);
                    } else {
                        size_t clen = strlen(cur);
                        if (clen + 1 < sizeof(cur)) {
                            snprintf(cur + clen, sizeof(cur) - clen, "/%s", ent->d_name);
                        }
                    }
                    matched = 1;
                    break;
                }
            }
            closedir(d);
        }
        if (!matched && stat(cand, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", cand);
            matched = 1;
        }
        if (!matched) {
            all_existed = 0;
            snprintf(cur, sizeof(cur), "%s", cand);
            if (for_write) {
                char *rest = strtok_r(NULL, "", &saveptr);
                if (rest) {
                    size_t len = strlen(cur);
                    snprintf(cur + len, sizeof(cur) - len, "/%s", rest);
                }
                break;
            }
        }
#else
        if (stat(cand, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", cand);
        } else {
            int matched = 0;
            DIR *d = opendir(cur);
            if (d) {
                struct dirent *ent;
                while ((ent = readdir(d)) != NULL) {
                    if (strcasecmp(ent->d_name, tok) == 0) {
                        if (strcmp(cur, "/") == 0) {
                            snprintf(cur, sizeof(cur), "/%s", ent->d_name);
                        } else {
                            size_t clen = strlen(cur);
                            if (clen + 1 < sizeof(cur)) {
                                snprintf(cur + clen, sizeof(cur) - clen, "/%s", ent->d_name);
                            }
                        }
                        matched = 1;
                        break;
                    }
                }
                closedir(d);
            }
            if (!matched) {
                all_existed = 0;
                snprintf(cur, sizeof(cur), "%s", cand);
                if (for_write) {
                    char *rest = strtok_r(NULL, "", &saveptr);
                    if (rest) {
                        size_t len = strlen(cur);
                        snprintf(cur + len, sizeof(cur) - len, "/%s", rest);
                    }
                    break;
                }
            }
        }
#endif
        tok = strtok_r(NULL, "/", &saveptr);
    }

    if (cacheable) {
        if (all_existed) {
            path_cache_store(is_abs, cache_hash, cache_key, cur, 0u);
        } else if (!for_write) {
            path_cache_store(is_abs, cache_hash, cache_key, cur, 1u);
        }
    }
    snprintf(out, cap, "%s", cur);
}

static const char *strip_game_prefix_rel(const char *win_path, int *out_is_abs) {
    const char *p = win_path;
    if (out_is_abs) *out_is_abs = 0;
    if (!p) return "";
    if (strncmp(p, "\\\\?\\", 4) == 0) p += 4;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        const char *after = p + 2;
        if (*after == '\\' || *after == '/') after++;
        if (strncasecmp(after, "GTAIV\\", 6) == 0 || strncasecmp(after, "GTAIV/", 6) == 0) {
            p = after + 6;
        } else {
            p = after;
        }
    } else if (g_game_dir[0] && strcmp(g_game_dir, ".") != 0) {
        size_t gl = strlen(g_game_dir);
        if (strncmp(p, g_game_dir, gl) == 0 && (p[gl] == '/' || p[gl] == '\\' || p[gl] == '\0')) {
            p += gl;
            if (*p == '/' || *p == '\\') p++;
        } else if (p[0] == '/') {
            if (out_is_abs) *out_is_abs = 1;
        }
    } else if (p[0] == '/') {
        if (out_is_abs) *out_is_abs = 1;
    }
    while (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) p += 2;
    return p;
}

static int is_update_overlay_rel(const char *norm_rel) {
    if (!norm_rel || !norm_rel[0] || norm_rel[0] == '/') return 0;
    if (strncasecmp(norm_rel, "update/", 7) == 0 || strcasecmp(norm_rel, "update") == 0) return 0;
    const char *base = strrchr(norm_rel, '/');
    base = base ? (base + 1) : norm_rel;
    /* Skip update/frontend_menus.xml (ASI-dependent FusionFix options like PREF_RAWINPUT) */
    if (strcasecmp(base, "frontend_menus.xml") == 0) return 0;
    return (strncasecmp(norm_rel, "common/", 7) == 0 || strcasecmp(norm_rel, "common") == 0 ||
            strncasecmp(norm_rel, "pc/", 3) == 0     || strcasecmp(norm_rel, "pc") == 0 ||
            strncasecmp(norm_rel, "tlad/", 5) == 0   || strcasecmp(norm_rel, "tlad") == 0 ||
            strncasecmp(norm_rel, "tbogt/", 6) == 0  || strcasecmp(norm_rel, "tbogt") == 0 ||
            strncasecmp(norm_rel, "movies/", 7) == 0 || strcasecmp(norm_rel, "movies") == 0);
}

int gta4_win32_resolve_path(const char *win_path, char *out_host, size_t cap, int for_write) {
    if (!win_path || !out_host || cap == 0u) return -1;
    char norm[1024];
    const char *p = win_path;
    if (strncmp(p, "\\\\?\\", 4) == 0) p += 4;

    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        const char *after = p + 2;
        if (*after == '\\' || *after == '/') after++;
        if (strncasecmp(after, "GTAIV\\", 6) == 0 || strncasecmp(after, "GTAIV/", 6) == 0) {
            p = after + 6;
        } else if (strncasecmp(after, "GTAIV", 5) == 0 && after[5] == '\0') {
            snprintf(out_host, cap, "%s", for_write ? g_game_writable_dir : g_game_dir);
            return 0;
        } else if (strncasecmp(after, "Users", 5) == 0 || strncasecmp(after, "save", 4) == 0) {
            char docs_dir[1024];
            gta4_win32_get_docs_dir(docs_dir, sizeof(docs_dir));
            /* Normalize backslash copy of 'after' */
            char after_norm[1024];
            size_t ai = 0;
            for (; after[ai] && ai + 1 < sizeof(after_norm); ++ai) {
                after_norm[ai] = (after[ai] == '\\') ? '/' : after[ai];
            }
            after_norm[ai] = '\0';

            char base_root[1056];
            const char *sub_after = NULL;
            const char *ovr = gta4_win32_get_save_override_dir();
            const char *prof_pos = (ovr && ovr[0]) ? strcasestr(after_norm, "Rockstar Games/GTA IV/Profiles/") : NULL;
            if (prof_pos) {
                const char *prof_after = prof_pos + strlen("Rockstar Games/GTA IV/Profiles/");
                const char *slash = strchr(prof_after, '/');
                if (!slash || slash[1] == '\0') {
                    if (for_write) mkdir_p(ovr);
                    snprintf(out_host, cap, "%s", ovr);
                    return 0;
                }
                resolve_case_insensitive(ovr, slash + 1, out_host, cap, for_write, 0);
                return 0;
            }
            const char *app_loc = strcasestr(after_norm, "AppData/Local/");
            const char *docs_sub = strcasestr(after_norm, "Documents/");
            if (app_loc) {
                const char *wbase = g_game_writable_dir[0] ? g_game_writable_dir : docs_dir;
                snprintf(base_root, sizeof(base_root), "%s/LocalAppData", wbase);
                mkdir_p(base_root);
                sub_after = app_loc + strlen("AppData/Local/");
            } else if (docs_sub) {
                sub_after = docs_sub + strlen("Documents/");
                if (strcasestr(sub_after, "ControlMap.dat") != NULL && g_game_writable_dir[0]) {
                    snprintf(base_root, sizeof(base_root), "%s/docs_cfg", g_game_writable_dir);
                    mkdir_p(base_root);
                } else {
                    snprintf(base_root, sizeof(base_root), "%s", docs_dir);
                }
            } else {
                const char *rg = strcasestr(after_norm, "Rockstar Games");
                if (rg) {
                    snprintf(base_root, sizeof(base_root), "%s", docs_dir);
                    sub_after = rg;
                }
            }
            if (sub_after) {
                resolve_case_insensitive(base_root, sub_after, out_host, cap, for_write, 0);
                return 0;
            }
            char save_dir[1024];
            gta4_win32_get_save_dir(save_dir, sizeof(save_dir));
            const char *leaf = strrchr(after_norm, '/');
            snprintf(out_host, cap, "%s/%s", save_dir, leaf ? leaf + 1 : after_norm);
            return 0;
        } else {
            p = after;
        }
    } else if (g_game_dir[0] && strcmp(g_game_dir, ".") != 0) {
        size_t gl = strlen(g_game_dir);
        if (strncmp(p, g_game_dir, gl) == 0) {
            if (p[gl] == '\0') {
                snprintf(out_host, cap, "%s", for_write ? g_game_writable_dir : g_game_dir);
                return 0;
            }
            if (p[gl] == '/' || p[gl] == '\\') {
                p += gl + 1;
            }
        }
    }

    while (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) p += 2;
    size_t j = 0;
    for (; *p && j + 1 < sizeof(norm); ++p) {
        norm[j++] = (*p == '\\') ? '/' : *p;
    }
    norm[j] = '\0';

    const char *base_dir = for_write ? g_game_writable_dir : g_game_dir;
    if (norm[0] == '\0' || strcmp(norm, ".") == 0) {
        snprintf(out_host, cap, "%s", base_dir);
        return 0;
    }

    if (norm[0] == '/') {
        resolve_case_insensitive("/", norm, out_host, cap, for_write, 1);
    } else {
        if (!for_write && strcmp(g_game_writable_dir, g_game_dir) != 0) {
            char cand_w[1024];
            resolve_case_insensitive(g_game_writable_dir, norm, cand_w, sizeof(cand_w), 0, 0);
            struct stat st_w;
            if (stat(cand_w, &st_w) == 0) {
                snprintf(out_host, cap, "%s", cand_w);
                return 0;
            }
        }
        /* Priority update/ overlay for game assets (common/, pc/, TLAD/, TBoGT/, movies/) */
        if (!for_write && is_update_overlay_rel(norm)) {
            char upd_rel[1080];
            char cand_u[1024];
            static int s_prefer_vanilla_shaders = -1;
            if (s_prefer_vanilla_shaders < 0) {
                const char *env = getenv("GTA4_PREFER_VANILLA_SHADERS");
                s_prefer_vanilla_shaders = (env && env[0] == '0') ? 0 : 1;
                fprintf(stderr,
                        "[win32/vfs] GTA4_PREFER_VANILLA_SHADERS=%d "
                        "(1=vanilla win32_30_* Early-Z/LRZ preserved, update/ fallback only for missing .fxc)\n",
                        s_prefer_vanilla_shaders);
            }
            const int is_win32_30_shader = (strncasecmp(norm, "common/shaders/win32_30_", 24) == 0);
            if (is_win32_30_shader && s_prefer_vanilla_shaders) {
                char cand_v[1024];
                struct stat st_v;
                resolve_case_insensitive(base_dir, norm, cand_v, sizeof(cand_v), 0, 1);
                if (stat(cand_v, &st_v) == 0 && S_ISREG(st_v.st_mode)) {
                    snprintf(out_host, cap, "%s", cand_v);
                    return 0;
                }
            }
            snprintf(upd_rel, sizeof(upd_rel), "update/%s", norm);
            resolve_case_insensitive(g_game_dir, upd_rel, cand_u, sizeof(cand_u), 0, 1);
            struct stat st_u;
            if (stat(cand_u, &st_u) == 0 && S_ISREG(st_u.st_mode)) {
                snprintf(out_host, cap, "%s", cand_u);
                return 0;
            }
            /* Map shader variant folders (win32_30_atidx10, win32_30_nv8, etc.) to update/common/shaders/win32_30/ */
            if (is_win32_30_shader) {
                const char *sub = strchr(norm + 24, '/');
                if (sub && sub[1]) {
                    snprintf(upd_rel, sizeof(upd_rel), "update/common/shaders/win32_30/%s", sub + 1);
                    resolve_case_insensitive(g_game_dir, upd_rel, cand_u, sizeof(cand_u), 0, 1);
                    if (stat(cand_u, &st_u) == 0 && S_ISREG(st_u.st_mode)) {
                        snprintf(out_host, cap, "%s", cand_u);
                        return 0;
                    }
                }
            }
        }
        resolve_case_insensitive(base_dir, norm, out_host, cap, for_write, !for_write);
    }
    return 0;
}

/* ============================================================================
 * 4-Step Atomic Save Commit (.tmp.<pid>.<tid>.<seq> -> fsync -> .bak -> rename)
 * + 64-Shard Path RWLock + Active-Writer Registry & Safe Crash Recovery
 * ============================================================================ */
#define GTA4_ATOMIC_PATH_SHARDS      64u
#define GTA4_ATOMIC_STALE_ORPHAN_SEC 60

typedef struct {
    int      in_use;
    uint64_t token;
    uint64_t tid;
    char     target_canon[1024];
    char     tmp_canon[1120];
} atomic_active_writer_t;

static pthread_once_t          g_atomic_rwlocks_once = PTHREAD_ONCE_INIT;
static pthread_rwlock_t        g_atomic_path_rwlocks[GTA4_ATOMIC_PATH_SHARDS];
static pthread_mutex_t         g_active_writers_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_active_writer_t *g_active_writers      = NULL;
static uint32_t                g_active_writers_cap  = 0u;
static uint64_t                g_active_writer_tok   = 0ull;
static uint64_t                g_atomic_tmp_seq      = 0ull;

static void init_atomic_path_rwlocks_once(void) {
    for (uint32_t i = 0u; i < GTA4_ATOMIC_PATH_SHARDS; ++i) {
        pthread_rwlock_init(&g_atomic_path_rwlocks[i], NULL);
    }
}

static inline void ensure_atomic_path_rwlocks(void) {
    pthread_once(&g_atomic_rwlocks_once, init_atomic_path_rwlocks_once);
}

static void canonicalize_atomic_path(const char *in_path, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    if (!in_path || !in_path[0]) {
        out[0] = '\0';
        return;
    }
    const char *p = in_path;
    while (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) {
        p += 2;
    }
    size_t k = 0u;
    int prev_slash = 0;
    for (; *p && k + 1u < cap; ++p) {
        char ch = (*p == '\\') ? '/' : *p;
        if (ch == '/') {
            if (prev_slash) continue;
            if (p[1] == '.' && (p[2] == '/' || p[2] == '\\' || p[2] == '\0')) {
                p += 1;
                continue;
            }
            prev_slash = 1;
        } else {
            prev_slash = 0;
        }
        out[k++] = ch;
    }
    while (k > 1u && out[k - 1u] == '/') {
        k--;
    }
    out[k] = '\0';
}

static uint32_t atomic_path_shard(const char *path) {
    ensure_atomic_path_rwlocks();
    char canon[1120];
    canonicalize_atomic_path(path, canon, sizeof(canon));
    uint32_t h = 2166136261u;
    for (size_t i = 0u; canon[i] != '\0'; ++i) {
        unsigned char ch = (unsigned char)tolower((unsigned char)canon[i]);
        h ^= (uint32_t)ch;
        h *= 16777619u;
    }
    return h & (GTA4_ATOMIC_PATH_SHARDS - 1u);
}

static uint64_t atomic_current_host_tid(void) {
#ifdef __APPLE__
    uint64_t htid = 0ull;
    if (pthread_threadid_np(NULL, &htid) == 0 && htid != 0ull) {
        return htid;
    }
#elif defined(SYS_gettid)
    long ktid = syscall(SYS_gettid);
    if (ktid > 0) return (uint64_t)ktid;
#endif
    if (g_tls_tid != 0u) return (uint64_t)g_tls_tid;
    return (uint64_t)(uintptr_t)pthread_self();
}

static void make_unique_atomic_tmp_path(const char *base_path, char *out_tmp, size_t cap,
                                        uint64_t *out_tid) {
    uint64_t htid = atomic_current_host_tid();
    uint64_t seq  = __atomic_add_fetch(&g_atomic_tmp_seq, 1ull, __ATOMIC_RELAXED);
    if (out_tid) *out_tid = htid;
    snprintf(out_tmp, cap, "%s.tmp.%u.%llu.%llu",
             base_path,
             (unsigned int)getpid(),
             (unsigned long long)htid,
             (unsigned long long)seq);
}

static uint64_t atomic_writer_register(const char *target_path, const char *tmp_path, uint64_t tid) {
    char t_canon[1024];
    char tmp_canon[1120];
    canonicalize_atomic_path(target_path, t_canon, sizeof(t_canon));
    canonicalize_atomic_path(tmp_path, tmp_canon, sizeof(tmp_canon));

    pthread_mutex_lock(&g_active_writers_lock);
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0u; i < g_active_writers_cap; ++i) {
        if (!g_active_writers[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX) {
        uint32_t new_cap = g_active_writers_cap ? (g_active_writers_cap * 2u) : 64u;
        atomic_active_writer_t *grown = (atomic_active_writer_t *)realloc(
            g_active_writers, (size_t)new_cap * sizeof(atomic_active_writer_t));
        if (!grown) {
            pthread_mutex_unlock(&g_active_writers_lock);
            return 0ull;
        }
        memset(grown + g_active_writers_cap, 0,
               (size_t)(new_cap - g_active_writers_cap) * sizeof(atomic_active_writer_t));
        slot = g_active_writers_cap;
        g_active_writers     = grown;
        g_active_writers_cap = new_cap;
    }
    uint64_t tok = ++g_active_writer_tok;
    if (tok == 0ull) tok = ++g_active_writer_tok;
    g_active_writers[slot].in_use = 1;
    g_active_writers[slot].token  = tok;
    g_active_writers[slot].tid    = tid;
    snprintf(g_active_writers[slot].target_canon, sizeof(g_active_writers[slot].target_canon),
             "%s", t_canon);
    snprintf(g_active_writers[slot].tmp_canon, sizeof(g_active_writers[slot].tmp_canon),
             "%s", tmp_canon);
    pthread_mutex_unlock(&g_active_writers_lock);
    return tok;
}

static void atomic_writer_unregister(uint64_t token) {
    if (token == 0ull) return;
    pthread_mutex_lock(&g_active_writers_lock);
    for (uint32_t i = 0u; i < g_active_writers_cap; ++i) {
        if (g_active_writers[i].in_use && g_active_writers[i].token == token) {
            g_active_writers[i].in_use          = 0;
            g_active_writers[i].token           = 0ull;
            g_active_writers[i].tid             = 0ull;
            g_active_writers[i].target_canon[0] = '\0';
            g_active_writers[i].tmp_canon[0]    = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_active_writers_lock);
}

static int atomic_writer_is_active_tmp(const char *cand_tmp_path) {
    char tmp_canon[1120];
    canonicalize_atomic_path(cand_tmp_path, tmp_canon, sizeof(tmp_canon));
    int active = 0;
    pthread_mutex_lock(&g_active_writers_lock);
    for (uint32_t i = 0u; i < g_active_writers_cap; ++i) {
        if (!g_active_writers[i].in_use) continue;
#ifdef __APPLE__
        if (strcasecmp(g_active_writers[i].tmp_canon, tmp_canon) == 0) {
            active = 1;
            break;
        }
#else
        if (strcmp(g_active_writers[i].tmp_canon, tmp_canon) == 0) {
            active = 1;
            break;
        }
#endif
    }
    pthread_mutex_unlock(&g_active_writers_lock);
    return active;
}

static int fsync_parent_dir(const char *path) {
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        if (slash == dir) dir[1] = '\0';
        else *slash = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    int dfd = open(dir, O_RDONLY);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    return 0;
}

static int copy_fd_exact(int src_fd, int dst_fd) {
    uint8_t buf[16384];
    if (lseek(src_fd, 0, SEEK_SET) == (off_t)-1) return -1;
    for (;;) {
        ssize_t n = read(src_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        size_t off = 0u;
        while (off < (size_t)n) {
            ssize_t w = write(dst_fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            off += (size_t)w;
        }
    }
    return 0;
}

static int copy_file_atomic_impl(const char *src_path, const char *dst_path, int lock_dst_shard) {
    char tmp_dst[1120];
    uint64_t tid = 0ull;
    make_unique_atomic_tmp_path(dst_path, tmp_dst, sizeof(tmp_dst), &tid);
    uint64_t w_tok = atomic_writer_register(dst_path, tmp_dst, tid);

    int sfd = open(src_path, O_RDONLY);
    if (sfd < 0) {
        atomic_writer_unregister(w_tok);
        return -1;
    }
    int dfd = open(tmp_dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dfd < 0) {
        close(sfd);
        atomic_writer_unregister(w_tok);
        return -1;
    }
    int rc = copy_fd_exact(sfd, dfd);
    if (rc == 0 && fsync(dfd) != 0 && errno != EINVAL) rc = -1;
    if (close(dfd) != 0) rc = -1;
    close(sfd);
    if (rc != 0) {
        unlink(tmp_dst);
        atomic_writer_unregister(w_tok);
        return -1;
    }

    int ren_ok = 0;
    if (lock_dst_shard) {
        uint32_t shard = atomic_path_shard(dst_path);
        pthread_rwlock_wrlock(&g_atomic_path_rwlocks[shard]);
        if (rename(tmp_dst, dst_path) == 0) {
            (void)fsync_parent_dir(dst_path);
            ren_ok = 1;
        }
        pthread_rwlock_unlock(&g_atomic_path_rwlocks[shard]);
    } else {
        if (rename(tmp_dst, dst_path) == 0) {
            (void)fsync_parent_dir(dst_path);
            ren_ok = 1;
        }
    }
    if (!ren_ok) {
        unlink(tmp_dst);
        atomic_writer_unregister(w_tok);
        return -1;
    }
    atomic_writer_unregister(w_tok);
    return 0;
}

static int copy_file_atomic(const char *src_path, const char *dst_path) {
    return copy_file_atomic_impl(src_path, dst_path, 1);
}

static int copy_file_atomic_under_wrlock(const char *src_path, const char *dst_path) {
    return copy_file_atomic_impl(src_path, dst_path, 0);
}

int gta4_atomic_write_file(const char *target_path, const void *data, size_t size) {
    if (!target_path || (!data && size > 0u)) return -1;

    char parent[1024];
    snprintf(parent, sizeof(parent), "%s", target_path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        mkdir_p(parent);
    }

    char tmp_path[1120];
    uint64_t tid = 0ull;
    make_unique_atomic_tmp_path(target_path, tmp_path, sizeof(tmp_path), &tid);

    uint64_t w_tok = atomic_writer_register(target_path, tmp_path, tid);

    /* Step 1: write to unique .tmp.<pid>.<tid>.<seq> outside path_rwlock */
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        atomic_writer_unregister(w_tok);
        return -1;
    }
    if (size > 0u && fwrite(data, 1u, size, fp) != size) {
        fclose(fp);
        unlink(tmp_path);
        atomic_writer_unregister(w_tok);
        return -1;
    }

    /* Step 2: fflush + fsync outside path_rwlock */
    if (fflush(fp) != 0) {
        fclose(fp);
        unlink(tmp_path);
        atomic_writer_unregister(w_tok);
        return -1;
    }
    int fd = fileno(fp);
    if (fd >= 0 && fsync(fd) != 0 && errno != EINVAL) {
        fclose(fp);
        unlink(tmp_path);
        atomic_writer_unregister(w_tok);
        return -1;
    }
    if (fclose(fp) != 0) {
        unlink(tmp_path);
        atomic_writer_unregister(w_tok);
        return -1;
    }

    /* Steps 3 & 4: short path_rwlock write-lock ONLY around 5-.bak rotation + copy + rename + dir fsync */
    uint32_t shard = atomic_path_shard(target_path);
    pthread_rwlock_wrlock(&g_atomic_path_rwlocks[shard]);
    struct stat st;
    if (stat(target_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        char bak_older[1064];
        char bak_newer[1064];
        /* Rotate .bak.4 -> .bak.5, .bak.3 -> .bak.4, .bak.2 -> .bak.3, .bak.1 -> .bak.2 */
        for (int b = 4; b >= 1; --b) {
            snprintf(bak_older, sizeof(bak_older), "%s.bak.%d", target_path, b + 1);
            snprintf(bak_newer, sizeof(bak_newer), "%s.bak.%d", target_path, b);
            struct stat st_b;
            if (stat(bak_newer, &st_b) == 0 && S_ISREG(st_b.st_mode)) {
                (void)rename(bak_newer, bak_older);
            }
        }
        /* NEVER rename(target_path, .bak.1): copy atomically so target_path never disappears */
        char bak1_path[1064];
        snprintf(bak1_path, sizeof(bak1_path), "%s.bak.1", target_path);
        (void)copy_file_atomic_under_wrlock(target_path, bak1_path);
    }
    int ren_rc = rename(tmp_path, target_path);
    if (ren_rc == 0) {
        (void)fsync_parent_dir(target_path);
    }
    pthread_rwlock_unlock(&g_atomic_path_rwlocks[shard]);

    if (ren_rc != 0) {
        unlink(tmp_path);
        atomic_writer_unregister(w_tok);
        return -1;
    }
    atomic_writer_unregister(w_tok);
    return 0;
}

static int is_matching_target_tmp_entry(const char *d_name, const char *base_name, size_t base_len) {
    if (strncmp(d_name, base_name, base_len) != 0) {
        if (strncasecmp(d_name, base_name, base_len) != 0) return 0;
    }
    const char *tail = d_name + base_len;
    if (strcasecmp(tail, ".tmp") == 0 || strcasecmp(tail, ".bak.tmp") == 0) {
        return 1;
    }
    if (strncasecmp(tail, ".tmp.", 5) == 0 && is_atomic_tmp_seq_suffix(tail + 5)) {
        return 1;
    }
    if (strncasecmp(tail, ".bak.tmp.", 9) == 0 && is_atomic_tmp_seq_suffix(tail + 9)) {
        return 1;
    }
    if (strncasecmp(tail, ".bak.", 5) == 0 && isdigit((unsigned char)tail[5])) {
        const char *btail = tail + 6;
        while (isdigit((unsigned char)*btail)) ++btail;
        if (strcasecmp(btail, ".tmp") == 0) return 1;
        if (strncasecmp(btail, ".tmp.", 5) == 0 && is_atomic_tmp_seq_suffix(btail + 5)) {
            return 1;
        }
    }
    return 0;
}

static int is_healthy_save_candidate_file(const char *cand_path) {
    struct stat st_cand;
    if (stat(cand_path, &st_cand) != 0 || !S_ISREG(st_cand.st_mode) || st_cand.st_size <= 0) {
        return 0;
    }
    if (st_cand.st_size >= 8) {
        int fd = open(cand_path, O_RDONLY);
        if (fd < 0) return 0;
        uint8_t hdr[16];
        memset(hdr, 0, sizeof(hdr));
        ssize_t nr = read(fd, hdr, sizeof(hdr));
        close(fd);
        if (nr >= 8 && memcmp(hdr, "GTA4RP6C", 8u) == 0) {
            if (nr < 16) return 0;
            uint32_t ver = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
                           ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
            uint32_t pt_len = (uint32_t)hdr[12] | ((uint32_t)hdr[13] << 8) |
                              ((uint32_t)hdr[14] << 16) | ((uint32_t)hdr[15] << 24);
            uint64_t overhead = (ver == 1u) ? 64ull : ((ver == 2u) ? 80ull : 0ull);
            if (overhead == 0ull || (uint64_t)st_cand.st_size <= overhead) return 0;
            uint64_t ct_len = (uint64_t)st_cand.st_size - overhead;
            if (ct_len == 0ull || (ct_len & 15ull) != 0ull ||
                (uint64_t)pt_len >= ct_len || (ct_len - (uint64_t)pt_len) > 16ull) {
                return 0;
            }
        }
    }
    return 1;
}

int gta4_atomic_recover_file(const char *target_path) {
    if (!target_path || !target_path[0]) return -1;

    char dir_path[1024];
    const char *slash = strrchr(target_path, '/');
    const char *base_name = target_path;
    if (slash) {
        base_name = slash + 1;
        if (slash == target_path) {
            snprintf(dir_path, sizeof(dir_path), "/");
        } else {
            size_t dlen = (size_t)(slash - target_path);
            if (dlen >= sizeof(dir_path)) dlen = sizeof(dir_path) - 1u;
            memcpy(dir_path, target_path, dlen);
            dir_path[dlen] = '\0';
        }
    } else {
        snprintf(dir_path, sizeof(dir_path), ".");
    }
    if (!base_name[0]) return -1;

    /* 1. Scan <base>.tmp.* / <base>.bak.tmp.* via opendir/readdir; NEVER unlink active or <=60s entries */
    size_t base_len = strlen(base_name);
    DIR *d = opendir(dir_path);
    if (d) {
        time_t now = time(NULL);
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (!is_matching_target_tmp_entry(ent->d_name, base_name, base_len)) continue;
            char cand_full[1280];
            if (strcmp(dir_path, "/") == 0) {
                snprintf(cand_full, sizeof(cand_full), "/%s", ent->d_name);
            } else {
                snprintf(cand_full, sizeof(cand_full), "%s/%s", dir_path, ent->d_name);
            }
            if (atomic_writer_is_active_tmp(cand_full)) {
                continue;
            }
            struct stat st_cand;
            if (stat(cand_full, &st_cand) == 0 && S_ISREG(st_cand.st_mode)) {
                const char *tmp_tag = strcasestr(ent->d_name + base_len, ".tmp.");
                int can_reap = 0;
                if (!tmp_tag) {
                    /* Bare legacy <base>.tmp / <base>.bak.tmp (never produced by active unique writers) */
                    can_reap = 1;
                } else {
                    char *endp = NULL;
                    unsigned long owner_pid = strtoul(tmp_tag + 5, &endp, 10);
                    if (endp != (tmp_tag + 5) && owner_pid > 0ul) {
                        if ((pid_t)owner_pid == getpid()) {
                            /* Same PID and not in g_active_writers -> orphaned */
                            can_reap = 1;
                        } else if (kill((pid_t)owner_pid, 0) != 0 && errno == ESRCH) {
                            /* Owning process is dead -> safe to reap immediately */
                            can_reap = 1;
                        }
                    }
                    if (!can_reap && now > st_cand.st_mtime &&
                        (now - st_cand.st_mtime) > (time_t)GTA4_ATOMIC_STALE_ORPHAN_SEC) {
                        can_reap = 1;
                    }
                }
                if (can_reap) {
                    (void)unlink(cand_full);
                }
            }
        }
        closedir(d);
    }

    /* 2. Fast check: if primary target exists and is healthy/non-empty, no .bak recovery needed */
    if (is_healthy_save_candidate_file(target_path)) {
        return 0;
    }

    /* 3. Under path_rwlock write-lock, re-verify primary and try .bak.1..5, .bak in order */
    static const char *const kBakSuffixes[6] = {
        ".bak.1", ".bak.2", ".bak.3", ".bak.4", ".bak.5", ".bak"
    };

    uint32_t shard = atomic_path_shard(target_path);
    pthread_rwlock_wrlock(&g_atomic_path_rwlocks[shard]);
    int has_target = is_healthy_save_candidate_file(target_path);
    int rc = 0;
    if (!has_target) {
        for (size_t bi = 0u; bi < 6u; ++bi) {
            char bak_path[1064];
            snprintf(bak_path, sizeof(bak_path), "%s%s", target_path, kBakSuffixes[bi]);
            if (is_healthy_save_candidate_file(bak_path)) {
                rc = (copy_file_atomic_under_wrlock(bak_path, target_path) == 0) ? 1 : -1;
                if (rc == 1) {
                    break;
                }
            }
        }
    }
    pthread_rwlock_unlock(&g_atomic_path_rwlocks[shard]);
    return rc;
}

static int is_critical_save_path(const char *host_path) {
    if (!host_path || !host_path[0]) return 0;
    const char *base = strrchr(host_path, '/');
    base = base ? (base + 1) : host_path;
    const char *bslash = strrchr(base, '\\');
    if (bslash) base = bslash + 1;
    if (!base[0] || is_atomic_sidecar_name(base)) return 0;

    if (strcasecmp(base, "ProfileSettings") == 0 ||
        strcasecmp(base, "ControlMap.dat") == 0 ||
        strncasecmp(base, "SGTA4", 5) == 0 ||
        strncasecmp(base, "control", 7) == 0 ||
        strncasecmp(base, "pc_settings", 11) == 0 ||
        strncasecmp(base, "offline_profile", 15) == 0) {
        return 1;
    }
    size_t len = strlen(base);
    if (len >= 4u && (strcasecmp(base + len - 4u, ".sav") == 0 ||
                      strcasecmp(base + len - 4u, ".ini") == 0 ||
                      strcasecmp(base + len - 4u, ".dat") == 0 ||
                      strcasecmp(base + len - 4u, ".cfg") == 0)) {
        return 1;
    }
    if (strcasestr(host_path, "savegames") != NULL ||
        strcasestr(host_path, "Rockstar Games") != NULL) {
        return 1;
    }
    return 0;
}

/* ============================================================================
 * Kernel Object Handle Table (files, mappings, events, mutexes, semaphores, threads, find)
 * ============================================================================ */
typedef enum {
    HOBJ_NONE = 0,
    HOBJ_FILE,
    HOBJ_MAPPING,
    HOBJ_EVENT,
    HOBJ_MUTEX,
    HOBJ_SEMAPHORE,
    HOBJ_THREAD,
    HOBJ_FIND
} hobj_kind_t;

typedef struct {
    char     name[260];
    char     name_lower[260];
    uint32_t attrs;
    uint64_t size;
    uint64_t mtime;
} kobj_find_item_t;

typedef struct {
    hobj_kind_t kind;
    int         in_use;
    int         closed;
    uint32_t    state_ref;
    union {
        struct {
            int      fd;
            int      is_std;
            int      writable;
            int      is_overlapped;
            int32_t  inflight_io;
            int      is_mem_vfs;
            uint8_t *mem_buf;
            size_t   mem_size;
            size_t   mem_pos;
            int      mem_need_free;
            int      is_atomic_save;
            int      is_benchmark_txt;
            int      write_err;
            uint64_t writer_token;
            char     save_target[1024];
            char     save_tmp[1120];
        } file;
        struct {
            int      fd;
            uint64_t max_size;
            uint32_t protect;
            uint8_t *anon_buf;
            char     name[128];
        } mapping;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            int             manual_reset;
            int             signaled;
            uint32_t        pulse_gen;
            uint32_t        pulse_credits;
            uint32_t        waiters;
            uint64_t        io_seq;
        } event;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            uint32_t        owner_tid;
            int             lock_count;
            int             abandoned;
        } mutex;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            int32_t         count;
            int32_t         max_count;
        } sem;
        struct {
            pthread_t       pt;
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            uint32_t        tid;
            uint32_t        start_va;
            uint32_t        param;
            uint32_t        exit_code;
            int             suspended;
            int             exited;
            int             cleanup_ready;
            uint32_t        open_handles;
            int             priority;
            pid_t           ktid;
            int             is_audio_thread;
            int             has_affinity_mask;
            uint32_t        affinity_mask;
            int             desired_prio;
            int             qos_pending;
            int             is_utility_named;
            int             is_protected_thread;
            int             pt_valid;
            uint32_t        real_start_va;
            int             dedicated_role; /* 0=none, 1=render, 2=audio, 3=rage_job, 4=bg */
        } thread;
        struct {
            kobj_find_item_t *items;
            uint32_t          count;
            uint32_t          cap;
            uint32_t          cursor;
        } find;
    } u;
} kobj_t;

#define GTA4_MAX_HANDLES   8192
#define GTA4_HANDLE_BASE   0x00010000u
#define KOBJ_STATE_LIVE    0x80000000u
#define KOBJ_STATE_CLOSING 0x40000000u
#define KOBJ_REF_MASK      0x3FFFFFFFu

static pthread_mutex_t g_htbl_lock   = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_htbl_roving = 1u;
static kobj_t g_htbl[GTA4_MAX_HANDLES];
static _Thread_local kobj_t *g_tls_thread_obj = NULL;

static pthread_mutex_t g_multi_wait_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_multi_wait_cv;
static pthread_once_t  g_multi_wait_cv_once = PTHREAD_ONCE_INIT;
static uint64_t        g_multi_wait_seq     = 0ull;
static uint32_t        g_multi_waiters      = 0u;

static void multi_wait_init_cv_once(void) { init_monotonic_cond(&g_multi_wait_cv); }
static inline void multi_wait_ensure_cv_init(void) { pthread_once(&g_multi_wait_cv_once, multi_wait_init_cv_once); }

static inline void notify_multi_waiters(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&g_multi_waiters, __ATOMIC_RELAXED) != 0u, 0)) {
        multi_wait_ensure_cv_init();
        pthread_mutex_lock(&g_multi_wait_mtx);
        __atomic_fetch_add(&g_multi_wait_seq, 1ull, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&g_multi_wait_cv);
        pthread_mutex_unlock(&g_multi_wait_mtx);
    }
}

static const char *bench_val_after_sep(const char *line) {
    if (!line) return "";
    const char *p = strchr(line, '\x1a');
    if (!p) p = strchr(line, ':');
    if (!p) return "";
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static const char *bench_decode_quality_val(const char *val, char *buf, size_t cap) {
    if (!val || !val[0]) return "N/A";
    const unsigned char *u = (const unsigned char *)val;
    if (strstr(val, "x16") != NULL) return "\xE5\x90\x84\xE5\x90\x91\xE5\xBC\x82\xE6\x80\xA7 x16 / Anisotropic x16";
    if (strstr(val, "x8")  != NULL) return "\xE5\x90\x84\xE5\x90\x91\xE5\xBC\x82\xE6\x80\xA7 x8 / Anisotropic x8";
    if (strstr(val, "x4")  != NULL) return "\xE5\x90\x84\xE5\x90\x91\xE5\xBC\x82\xE6\x80\xA7 x4 / Anisotropic x4";
    if (strstr(val, "x2")  != NULL) return "\xE5\x90\x84\xE5\x90\x91\xE5\xBC\x82\xE6\x80\xA7 x2 / Anisotropic x2";
    if (u[0] == 0x5Eu && u[1] == 0x38u && u[2] == 0xD8u) return "\xE9\x9D\x9E\xE5\xB8\xB8\xE9\xAB\x98 / Very High";
    if (u[0] == 0x00u && u[1] == 0xD8u) return "\xE6\x9C\x80\xE9\xAB\x98 / Highest";
    if (u[0] == 0xD8u && u[1] == 0x00u) return "\xE9\xAB\x98 / High";
    if (u[0] == 0x2Du && u[1] == 0x00u) return "\xE4\xB8\xAD / Medium";
    if (u[0] == 0x4Eu && u[1] == 0x00u) return "\xE4\xBD\x8E / Low";
    if (u[0] == 0x73u && u[1] == 0x00u) return "\xE5\x85\xB3 / Off";
    /* Check if readable ASCII */
    int ascii_ok = 1;
    for (size_t i = 0; val[i]; ++i) {
        if (u[i] < 0x20u || u[i] >= 0x7Fu) { ascii_ok = 0; break; }
    }
    if (ascii_ok) {
        snprintf(buf, cap, "%s", val);
        return buf;
    }
    /* Fallback: inspect last byte for common truncated UTF-16LE Chinese levels */
    size_t len = strlen(val);
    unsigned char last = u[len - 1u];
    if (last == 0xD8u) return (len >= 2u) ? "\xE9\x9D\x9E\xE5\xB8\xB8\xE9\xAB\x98 / Very High" : "\xE9\xAB\x98 / High";
    if (last == 0x2Du) return "\xE4\xB8\xAD / Medium";
    if (last == 0x4Eu) return "\xE4\xBD\x8E / Low";
    if (last == 0x73u) return "\xE5\x85\xB3 / Off";
    snprintf(buf, cap, "%s", val);
    return buf;
}

static void normalize_benchmark_txt_file(const char *path) {
    if (!path || !path[0]) return;
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    char raw[2048];
    size_t n = fread(raw, 1u, sizeof(raw) - 1u, fp);
    fclose(fp);
    if (n == 0u) return;
    raw[n] = '\0';
    if (strstr(raw, "Average FPS:") != NULL) return;

    const char *lines[32];
    size_t nlines = 0u;
    char *cur = raw;
    while (cur && *cur && nlines < 32u) {
        lines[nlines++] = cur;
        char *eol = strpbrk(cur, "\r\n");
        if (!eol) break;
        *eol = '\0';
        cur = eol + 1;
        if (*cur == '\n') cur++;
    }
    if (nlines < 6u) return;

    const char *v_fps  = bench_val_after_sep(lines[1]);
    const char *v_dur  = bench_val_after_sep(lines[2]);
    const char *v_cpu  = bench_val_after_sep(lines[3]);
    const char *v_mem  = bench_val_after_sep(lines[4]);
    const char *v_vram = bench_val_after_sep(lines[5]);
    const char *v_mode = (nlines > 8u)  ? bench_val_after_sep(lines[8])  : "1920 x 1080 (60 Hz)";
    /* Strip stray GXT/control prefix like "!\x0f: 1920 x 1080 (60 Hz)" before resolution digits */
    char v_mode_clean[128];
    if (v_mode && v_mode[0]) {
        const char *m = v_mode;
        if (!(m[0] >= '1' && m[0] <= '9')) {
            const char *colon = strchr(m, ':');
            if (colon) {
                const char *q = colon + 1;
                while (*q == ' ' || *q == '\t') q++;
                if (*q >= '1' && *q <= '9') m = q;
            }
            if (!(m[0] >= '1' && m[0] <= '9')) {
                const char *q = m;
                while (*q && !(*q >= '1' && *q <= '9')) q++;
                if (*q >= '1' && *q <= '9') m = q;
            }
        }
        snprintf(v_mode_clean, sizeof(v_mode_clean), "%s", m);
        char *zero_hz = strstr(v_mode_clean, "(0 Hz)");
        if (zero_hz) {
            memcpy(zero_hz, "(60Hz)", 6);
            /* Preserve exact "(60 Hz)" formatting */
            size_t tail_len = strlen(zero_hz + 6);
            if ((size_t)(zero_hz - v_mode_clean) + 7u + tail_len < sizeof(v_mode_clean)) {
                memmove(zero_hz + 7, zero_hz + 6, tail_len + 1u);
                memcpy(zero_hz, "(60 Hz)", 7);
            }
        }
        v_mode = v_mode_clean;
    }
    char buf_tex[64], buf_shd[64], buf_ref[64], buf_wat[64], buf_rnd[64], buf_ngt[64];
    const char *v_tex  = (nlines > 9u)  ? bench_decode_quality_val(bench_val_after_sep(lines[9]),  buf_tex, sizeof(buf_tex)) : "N/A";
    const char *v_shd  = (nlines > 10u) ? bench_decode_quality_val(bench_val_after_sep(lines[10]), buf_shd, sizeof(buf_shd)) : "N/A";
    const char *v_ref  = (nlines > 11u) ? bench_decode_quality_val(bench_val_after_sep(lines[11]), buf_ref, sizeof(buf_ref)) : "N/A";
    const char *v_wat  = (nlines > 12u) ? bench_decode_quality_val(bench_val_after_sep(lines[12]), buf_wat, sizeof(buf_wat)) : "N/A";
    const char *v_rnd  = (nlines > 13u) ? bench_decode_quality_val(bench_val_after_sep(lines[13]), buf_rnd, sizeof(buf_rnd)) : "N/A";
    const char *v_ngt  = (nlines > 14u) ? bench_decode_quality_val(bench_val_after_sep(lines[14]), buf_ngt, sizeof(buf_ngt)) : "N/A";
    const char *v_view = (nlines > 15u) ? bench_val_after_sep(lines[15]) : "";
    const char *v_det  = (nlines > 16u) ? bench_val_after_sep(lines[16]) : "";
    const char *v_gpu  = (nlines > 21u) ? bench_val_after_sep(lines[21]) : "";
    const char *v_drv  = (nlines > 22u) ? bench_val_after_sep(lines[22]) : "";
    const char *v_aud  = (nlines > 23u) ? bench_val_after_sep(lines[23]) : "";
    const char *v_id   = (nlines > 26u) ? bench_val_after_sep(lines[26]) : "Benchmark.cli";
    if (!v_fps[0]) return;

    FILE *out = fopen(path, "wb");
    if (!out) return;
    fprintf(out,
            "\xE7\xBB\x9F\xE8\xAE\xA1\xE4\xBF\xA1\xE6\x81\xAF (Statistics)\r\n"
            "\xE5\xB9\xB3\xE5\x9D\x87 FPS / Average FPS: %s\r\n"
            "\xE6\x8C\x81\xE7\xBB\xAD\xE6\x97\xB6\xE9\x97\xB4 / Duration: %s\r\n"
            "CPU \xE4\xBD\xBF\xE7\x94\xA8\xE7\x8E\x87 / CPU Usage: %s\r\n"
            "\xE7\xB3\xBB\xE7\xBB\x9F\xE5\x86\x85\xE5\xAD\x98\xE4\xBD\xBF\xE7\x94\xA8\xE7\x8E\x87 / System memory usage: %s\r\n"
            "\xE6\x98\xBE\xE5\xAD\x98\xE4\xBD\xBF\xE7\x94\xA8\xE7\x8E\x87 / Video memory usage: %s\r\n"
            "\r\n"
            "\xE5\x9B\xBE\xE5\x83\x8F\xE8\xAE\xBE\xE7\xBD\xAE (Graphics Settings)\r\n"
            "\xE8\xA7\x86\xE9\xA2\x91\xE6\xA8\xA1\xE5\xBC\x8F / Video Mode: %s\r\n"
            "\xE6\x9D\x90\xE8\xB4\xA8\xE8\xB4\xA8\xE9\x87\x8F / Texture Quality: %s\r\n"
            "\xE9\x98\xB4\xE5\xBD\xB1\xE8\xB4\xA8\xE9\x87\x8F / Shadow Quality: %s\r\n"
            "\xE5\x8F\x8D\xE5\xB0\x84\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87 / Reflection Resolution: %s\r\n"
            "\xE6\xB0\xB4\xE9\x9D\xA2\xE8\xB4\xA8\xE9\x87\x8F / Water Quality: %s\r\n"
            "\xE6\xB8\xB2\xE6\x9F\x93\xE8\xB4\xA8\xE9\x87\x8F / Render Quality: %s\r\n"
            "\xE5\xA4\x9C\xE9\x97\xB4\xE9\x98\xB4\xE5\xBD\xB1 / Night Shadows: %s\r\n"
            "\xE8\xA7\x86\xE8\xB7\x9D / View Distance: %s\r\n"
            "\xE7\xBB\x86\xE8\x8A\x82\xE8\xB7\x9D\xE7\xA6\xBB / Detail Distance: %s\r\n"
            "\r\n"
            "\xE7\xA1\xAC\xE4\xBB\xB6 (Hardware)\r\n"
            "\xE6\x98\xBE\xE5\x8D\xA1 / Graphics Adapter: %s\r\n"
            "\xE9\xA9\xB1\xE5\x8A\xA8\xE7\xA8\x8B\xE5\xBA\x8F\xE7\x89\x88\xE6\x9C\xAC / Video Driver Version: %s\r\n"
            "\xE5\xA3\xB0\xE5\x8D\xA1 / Sound Device: %s\r\n"
            "\xE5\x9F\xBA\xE5\x87\x86\xE6\xB5\x8B\xE8\xAF\x95 ID / Benchmark ID: %s\r\n",
            v_fps, v_dur, v_cpu, v_mem, v_vram,
            v_mode, v_tex, v_shd, v_ref, v_wat, v_rnd, v_ngt, v_view, v_det,
            v_gpu, v_drv, v_aud, v_id);
    fclose(out);
}

typedef struct {
    int      valid;
    int      fd;
    int      is_atomic_save;
    int      is_benchmark_txt;
    int      write_err;
    uint64_t writer_token;
    char     save_target[1024];
    char     save_tmp[1120];
} pending_file_close_t;

/* Must ALWAYS be called AFTER releasing g_htbl_lock (0 AB-BA deadlock). */
static void file_finalize_before_close(pending_file_close_t *fc) {
    if (!fc || !fc->valid) return;
    if (fc->is_atomic_save) {
        int fd = fc->fd;
        int ok = (fc->write_err == 0);
        if (fd >= 0) {
            if (ok && fsync(fd) != 0 && errno != EINVAL) ok = 0;
            if (close(fd) != 0) ok = 0;
            fc->fd = -1;
        }
        if (ok) {
            char bak_path[1060];
            snprintf(bak_path, sizeof(bak_path), "%s.bak", fc->save_target);
            uint32_t shard = atomic_path_shard(fc->save_target);
            pthread_rwlock_wrlock(&g_atomic_path_rwlocks[shard]);
            struct stat st;
            if (stat(fc->save_target, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                (void)copy_file_atomic_under_wrlock(fc->save_target, bak_path);
            }
            if (rename(fc->save_tmp, fc->save_target) == 0) {
                (void)fsync_parent_dir(fc->save_target);
            } else {
                unlink(fc->save_tmp);
            }
            pthread_rwlock_unlock(&g_atomic_path_rwlocks[shard]);
        } else {
            unlink(fc->save_tmp);
        }
        atomic_writer_unregister(fc->writer_token);
    } else if (fc->fd >= 0) {
        close(fc->fd);
        fc->fd = -1;
    }
    if (fc->is_benchmark_txt) {
        normalize_benchmark_txt_file(fc->save_target);
        __atomic_store_n(&g_benchmark_txt_written, 1, __ATOMIC_RELEASE);
    }
    fc->valid = 0;
}

static uint32_t htbl_alloc(hobj_kind_t kind, kobj_t **out_obj) {
    pthread_mutex_lock(&g_htbl_lock);
    uint32_t start = g_htbl_roving;
    if (start == 0u || start >= GTA4_MAX_HANDLES) start = 1u;
    for (uint32_t n = 0; n < GTA4_MAX_HANDLES - 1u; ++n) {
        uint32_t i = start + n;
        if (i >= GTA4_MAX_HANDLES) i -= (GTA4_MAX_HANDLES - 1u);
        if (!g_htbl[i].in_use &&
            __atomic_load_n(&g_htbl[i].state_ref, __ATOMIC_ACQUIRE) == 0u) {
            memset(&g_htbl[i], 0, sizeof(g_htbl[i]));
            g_htbl[i].in_use  = 1;
            g_htbl[i].kind    = kind;
            g_htbl[i].closed  = 0;
            if (kind == HOBJ_FILE) g_htbl[i].u.file.fd = -1;
            if (kind == HOBJ_MAPPING) g_htbl[i].u.mapping.fd = -1;
            __atomic_store_n(&g_htbl[i].state_ref, KOBJ_STATE_LIVE, __ATOMIC_RELEASE);
            g_htbl_roving = (i + 1u >= GTA4_MAX_HANDLES) ? 1u : (i + 1u);
            if (out_obj) *out_obj = &g_htbl[i];
            pthread_mutex_unlock(&g_htbl_lock);
            return GTA4_HANDLE_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    return 0u;
}

static void kobj_detach_locked(kobj_t *obj, pending_file_close_t *out_fc) {
    if (out_fc) out_fc->valid = 0;
    if (!obj || !obj->in_use) return;
    if (obj->kind == HOBJ_FILE) {
        if (obj->u.file.is_mem_vfs) {
            if (obj->u.file.mem_need_free) free(obj->u.file.mem_buf);
            obj->u.file.mem_buf = NULL;
        } else if (!obj->u.file.is_std && obj->u.file.fd >= 0) {
            if (out_fc) {
                out_fc->valid            = 1;
                out_fc->fd               = obj->u.file.fd;
                out_fc->is_atomic_save   = obj->u.file.is_atomic_save;
                out_fc->is_benchmark_txt = obj->u.file.is_benchmark_txt;
                out_fc->write_err        = __atomic_load_n(&obj->u.file.write_err, __ATOMIC_ACQUIRE);
                out_fc->writer_token     = obj->u.file.writer_token;
                snprintf(out_fc->save_target, sizeof(out_fc->save_target), "%s", obj->u.file.save_target);
                snprintf(out_fc->save_tmp, sizeof(out_fc->save_tmp), "%s", obj->u.file.save_tmp);
            } else {
                close(obj->u.file.fd);
                atomic_writer_unregister(obj->u.file.writer_token);
            }
            obj->u.file.fd           = -1;
            obj->u.file.writer_token = 0ull;
        }
    } else if (obj->kind == HOBJ_MAPPING) {
        if (obj->u.mapping.fd >= 0) {
            close(obj->u.mapping.fd);
            obj->u.mapping.fd = -1;
        }
        free(obj->u.mapping.anon_buf);
        obj->u.mapping.anon_buf = NULL;
    } else if (obj->kind == HOBJ_FIND) {
        free(obj->u.find.items);
        obj->u.find.items = NULL;
    } else if (obj->kind == HOBJ_EVENT) {
        pthread_mutex_destroy(&obj->u.event.mtx);
        pthread_cond_destroy(&obj->u.event.cv);
    } else if (obj->kind == HOBJ_MUTEX) {
        pthread_mutex_destroy(&obj->u.mutex.mtx);
        pthread_cond_destroy(&obj->u.mutex.cv);
    } else if (obj->kind == HOBJ_SEMAPHORE) {
        pthread_mutex_destroy(&obj->u.sem.mtx);
        pthread_cond_destroy(&obj->u.sem.cv);
    } else if (obj->kind == HOBJ_THREAD) {
        pthread_mutex_destroy(&obj->u.thread.mtx);
        pthread_cond_destroy(&obj->u.thread.cv);
    }
    obj->in_use  = 0;
    obj->kind    = HOBJ_NONE;
    obj->closed  = 0;
    __atomic_store_n(&obj->state_ref, 0u, __ATOMIC_RELEASE);
}

static void kobj_destroy_locked(kobj_t *obj) {
    kobj_detach_locked(obj, NULL);
}

static inline kobj_t *htbl_acquire(uint32_t h) {
    if (__builtin_expect(h < GTA4_HANDLE_BASE, 0)) return NULL;
    uint32_t idx = h - GTA4_HANDLE_BASE;
    if (__builtin_expect(idx == 0u || idx >= GTA4_MAX_HANDLES, 0)) return NULL;
    kobj_t *obj = &g_htbl[idx];
    uint32_t sr = __atomic_load_n(&obj->state_ref, __ATOMIC_ACQUIRE);
    for (;;) {
        if (__builtin_expect((sr & (KOBJ_STATE_LIVE | KOBJ_STATE_CLOSING)) != KOBJ_STATE_LIVE, 0)) {
            return NULL;
        }
        if (__atomic_compare_exchange_n(&obj->state_ref, &sr, sr + 1u, 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return obj;
        }
    }
}

static inline void htbl_release(kobj_t *obj) {
    if (__builtin_expect(!obj, 0)) return;
    uint32_t prev = __atomic_fetch_sub(&obj->state_ref, 1u, __ATOMIC_ACQ_REL);
    if (__builtin_expect((prev & KOBJ_STATE_CLOSING) == 0u || (prev & KOBJ_REF_MASK) != 1u, 1)) {
        return;
    }
    pending_file_close_t fc;
    fc.valid = 0;
    pthread_mutex_lock(&g_htbl_lock);
    uint32_t cur = __atomic_load_n(&obj->state_ref, __ATOMIC_ACQUIRE);
    if (obj->in_use && obj->closed && (cur & KOBJ_REF_MASK) == 0u) {
        if (obj->kind != HOBJ_THREAD || obj->u.thread.cleanup_ready) {
            kobj_detach_locked(obj, &fc);
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    if (fc.valid) {
        file_finalize_before_close(&fc);
    }
}

static void win32_wake_all_waiters(void) {
    pthread_mutex_lock(&g_htbl_lock);
    for (uint32_t i = 1; i < GTA4_MAX_HANDLES; ++i) {
        kobj_t *obj = &g_htbl[i];
        if (!obj->in_use) continue;
        if (obj->kind == HOBJ_EVENT) {
            pthread_mutex_lock(&obj->u.event.mtx);
            pthread_cond_broadcast(&obj->u.event.cv);
            pthread_mutex_unlock(&obj->u.event.mtx);
        } else if (obj->kind == HOBJ_MUTEX) {
            pthread_mutex_lock(&obj->u.mutex.mtx);
            pthread_cond_broadcast(&obj->u.mutex.cv);
            pthread_mutex_unlock(&obj->u.mutex.mtx);
        } else if (obj->kind == HOBJ_SEMAPHORE) {
            pthread_mutex_lock(&obj->u.sem.mtx);
            pthread_cond_broadcast(&obj->u.sem.cv);
            pthread_mutex_unlock(&obj->u.sem.mtx);
        } else if (obj->kind == HOBJ_THREAD) {
            pthread_mutex_lock(&obj->u.thread.mtx);
            pthread_cond_broadcast(&obj->u.thread.cv);
            pthread_mutex_unlock(&obj->u.thread.mtx);
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    notify_multi_waiters();
}

/* ============================================================================
 * Per-Thread Blocking Wait Diagnostics (zero overhead on uncontended fast path)
 * ============================================================================ */
#define GTA4_MAX_WAIT_DIAG   64
#define GTA4_WK_NONE         0u
#define GTA4_WK_CS           1u
#define GTA4_WK_EVENT        2u
#define GTA4_WK_MUTEX        3u
#define GTA4_WK_SEMAPHORE    4u
#define GTA4_WK_THREAD       5u
#define GTA4_WK_MULTI_ALL    6u
#define GTA4_WK_MULTI_ANY    7u
#define GTA4_WK_OVL_IO       8u

typedef struct {
    int      in_use;
    uint32_t guest_tid;
    int32_t  ktid;
    int      role;
    char     name[16];
    uint32_t wait_kind;
    uint32_t wait_target;
    uint32_t wait_owner_tid;
    uint32_t wait_caller_va;
    uint64_t wait_start_ms;
} wait_diag_slot_t;

static wait_diag_slot_t g_wait_diag[GTA4_MAX_WAIT_DIAG];
static _Thread_local int g_tls_diag_slot = -1;

static inline uint32_t safe_peek_ret_va_k32(CPU *c) {
    if (!c || c->esp < 0x10000u || c->esp > 0xFFFFFFFCu) return 0u;
    int prot = 0;
    if (gta4_mem_query(c->esp, NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ) != 0) {
        return rd32(c->esp);
    }
    return 0u;
}

static const char *wait_kind_str(uint32_t wk) {
    switch (wk) {
        case GTA4_WK_CS:        return "CS";
        case GTA4_WK_EVENT:     return "EVENT";
        case GTA4_WK_MUTEX:     return "MUTEX";
        case GTA4_WK_SEMAPHORE: return "SEM";
        case GTA4_WK_THREAD:    return "THREAD";
        case GTA4_WK_MULTI_ALL: return "MULTI_ALL";
        case GTA4_WK_MULTI_ANY: return "MULTI_ANY";
        case GTA4_WK_OVL_IO:    return "OVL_IO";
        default:                return "RUN";
    }
}

static int wait_diag_claim_slot(uint32_t tid, int role, const char *name) {
    int slot = g_tls_diag_slot;
    if (slot >= 0 && slot < GTA4_MAX_WAIT_DIAG) {
        if (tid != 0u) __atomic_store_n(&g_wait_diag[slot].guest_tid, tid, __ATOMIC_RELAXED);
        if (role != 0) __atomic_store_n(&g_wait_diag[slot].role, role, __ATOMIC_RELAXED);
        if (name && name[0]) {
            snprintf(g_wait_diag[slot].name, sizeof(g_wait_diag[slot].name), "%s", name);
        }
        return slot;
    }
    for (int i = 0; i < GTA4_MAX_WAIT_DIAG; ++i) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_wait_diag[i].in_use, &expected, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            g_wait_diag[i].guest_tid = tid ? tid : g_tls_tid;
#if defined(SYS_gettid) && !defined(__APPLE__)
            g_wait_diag[i].ktid = (int32_t)syscall(SYS_gettid);
#else
            g_wait_diag[i].ktid = 0;
#endif
            g_wait_diag[i].role = role;
            if (name && name[0]) {
                snprintf(g_wait_diag[i].name, sizeof(g_wait_diag[i].name), "%s", name);
            } else {
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
                (void)pthread_getname_np(pthread_self(), g_wait_diag[i].name, sizeof(g_wait_diag[i].name));
#else
                snprintf(g_wait_diag[i].name, sizeof(g_wait_diag[i].name), "tid_%u", g_wait_diag[i].guest_tid);
#endif
            }
            __atomic_store_n(&g_wait_diag[i].wait_kind, GTA4_WK_NONE, __ATOMIC_RELEASE);
            g_tls_diag_slot = i;
            return i;
        }
    }
    return -1;
}

static inline void wait_diag_release_slot(void) {
    int slot = g_tls_diag_slot;
    if (slot >= 0 && slot < GTA4_MAX_WAIT_DIAG) {
        __atomic_store_n(&g_wait_diag[slot].wait_kind, GTA4_WK_NONE, __ATOMIC_RELEASE);
        g_wait_diag[slot].wait_target = 0u;
        g_wait_diag[slot].wait_owner_tid = 0u;
        g_wait_diag[slot].wait_caller_va = 0u;
        g_wait_diag[slot].wait_start_ms = 0ull;
        g_wait_diag[slot].guest_tid = 0u;
        g_wait_diag[slot].ktid = 0;
        g_wait_diag[slot].role = 0;
        g_wait_diag[slot].name[0] = '\0';
        __atomic_store_n(&g_wait_diag[slot].in_use, 0, __ATOMIC_RELEASE);
        g_tls_diag_slot = -1;
    }
}

static inline void wait_diag_enter(uint32_t kind, uint32_t target, uint32_t owner_tid, uint32_t caller_va) {
    int slot = wait_diag_claim_slot(g_tls_tid, 0, NULL);
    if (slot < 0) return;
    wait_diag_slot_t *d = &g_wait_diag[slot];
    __atomic_store_n(&d->wait_target, target, __ATOMIC_RELAXED);
    __atomic_store_n(&d->wait_owner_tid, owner_tid, __ATOMIC_RELAXED);
    __atomic_store_n(&d->wait_caller_va, caller_va, __ATOMIC_RELAXED);
    __atomic_store_n(&d->wait_start_ms, gta4_monotonic_ms(), __ATOMIC_RELAXED);
    __atomic_store_n(&d->wait_kind, kind, __ATOMIC_RELEASE);
}

static inline void wait_diag_exit(void) {
    int slot = g_tls_diag_slot;
    if (slot >= 0 && slot < GTA4_MAX_WAIT_DIAG) {
        __atomic_store_n(&g_wait_diag[slot].wait_kind, GTA4_WK_NONE, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * CriticalSection Registry (poison-proof user-space recursive lock, O(1) tag)
 * ============================================================================ */
#define GTA4_MAX_CS        32768u
#define GTA4_CS_IDX_MASK   0x7FFFu
#define GTA4_CS_GEN_SHIFT  15u
#define GTA4_CS_GEN_MASK   0x1FFu
#define GTA4_CS_MAGIC_MASK 0xFF000000u
#define GTA4_CS_MAGIC_VAL  0xC5000000u

typedef struct {
    uint32_t        guest_va;
    uint32_t        gen;
    uint64_t        state;          /* atomic: high 32 = owner_tid (0=unlocked), low 32 = recursion_cnt */
    uint32_t        waiters;
    uint32_t        owner_ret_va;
    int             in_use;
    int             sync_inited;
    pthread_mutex_t lock;           /* normal non-recursive mutex; never held across guest code */
    pthread_cond_t  cv;             /* monotonic condvar */
} cs_entry_t;

static inline uint64_t cs_pack_state(uint32_t owner_tid, uint32_t rec_cnt) {
    return ((uint64_t)owner_tid << 32) | (uint64_t)rec_cnt;
}

static inline uint32_t cs_state_owner(uint64_t st) {
    return (uint32_t)(st >> 32);
}

static inline uint32_t cs_state_rec(uint64_t st) {
    return (uint32_t)(st & 0xFFFFFFFFu);
}

static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;
static cs_entry_t      g_cs_tbl[GTA4_MAX_CS];
static uint32_t        g_cs_roving = 0u;
static uint32_t        g_cs_hwm = 0u;
static uint32_t        g_cs_overflow_logs = 0u;

static uint32_t current_tid(CPU *c);

static inline uint32_t cs_make_tag(uint32_t idx, uint32_t gen) {
    return GTA4_CS_MAGIC_VAL | ((gen & GTA4_CS_GEN_MASK) << GTA4_CS_GEN_SHIFT) | (idx & GTA4_CS_IDX_MASK);
}

static inline uint32_t cs_next_gen(uint32_t cur_gen) {
    uint32_t ng = (cur_gen & GTA4_CS_GEN_MASK) + 1u;
    if (ng == 0u || ng > GTA4_CS_GEN_MASK) ng = 1u;
    return ng;
}

static inline uint32_t cs_load_tag(uint32_t guest_va) {
    if (GTA4_LIKELY(((guest_va + 0x10u) & 3u) == 0u)) {
        return __atomic_load_n((uint32_t *)GTA4_PTR(guest_va + 0x10u), __ATOMIC_ACQUIRE);
    }
    return rd32(guest_va + 0x10u);
}

static inline void cs_store_tag(uint32_t guest_va, uint32_t tag) {
    if (GTA4_LIKELY(((guest_va + 0x10u) & 3u) == 0u)) {
        __atomic_store_n((uint32_t *)GTA4_PTR(guest_va + 0x10u), tag, __ATOMIC_RELEASE);
    } else {
        wr32(guest_va + 0x10u, tag);
    }
}

static inline void cs_ensure_sync_locked(cs_entry_t *e) {
    if (!e->sync_inited) {
        pthread_mutex_init(&e->lock, NULL);
        init_monotonic_cond(&e->cv);
        e->sync_inited = 1;
    }
}

static cs_entry_t *cs_alloc_slot_locked(uint32_t guest_va, uint32_t *out_gen) {
    uint32_t start = g_cs_roving;
    if (start >= GTA4_MAX_CS) start = 0u;
    uint32_t chosen = GTA4_MAX_CS;
    for (uint32_t n = 0; n < GTA4_MAX_CS; ++n) {
        uint32_t i = start + n;
        if (i >= GTA4_MAX_CS) i -= GTA4_MAX_CS;
        if (!g_cs_tbl[i].in_use) {
            chosen = i;
            break;
        }
    }
    /* If full, first try evicting an unlocked entry whose guest tag no longer points to it */
    if (chosen == GTA4_MAX_CS) {
        for (uint32_t n = 0; n < GTA4_MAX_CS; ++n) {
            uint32_t i = start + n;
            if (i >= GTA4_MAX_CS) i -= GTA4_MAX_CS;
            cs_entry_t *cand = &g_cs_tbl[i];
            if (__atomic_load_n(&cand->state, __ATOMIC_ACQUIRE) == 0ull &&
                __atomic_load_n(&cand->waiters, __ATOMIC_ACQUIRE) == 0u) {
                uint32_t old_va = cand->guest_va;
                int stale = 0;
                if (old_va >= 0x10000u) {
                    int prot = 0;
                    if (gta4_mem_query(old_va + 0x10u, NULL, NULL, &prot) != 1 ||
                        (prot & GTA4_PROT_READ) == 0 ||
                        (cs_load_tag(old_va) & GTA4_CS_IDX_MASK) != i) {
                        stale = 1;
                    }
                } else {
                    stale = 1;
                }
                if (stale) {
                    chosen = i;
                    break;
                }
            }
        }
    }
    /* Fallback: evict any unlocked, unwaited slot */
    if (chosen == GTA4_MAX_CS) {
        for (uint32_t n = 0; n < GTA4_MAX_CS; ++n) {
            uint32_t i = start + n;
            if (i >= GTA4_MAX_CS) i -= GTA4_MAX_CS;
            cs_entry_t *cand = &g_cs_tbl[i];
            if (__atomic_load_n(&cand->state, __ATOMIC_ACQUIRE) == 0ull &&
                __atomic_load_n(&cand->waiters, __ATOMIC_ACQUIRE) == 0u) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen == GTA4_MAX_CS) {
        if (g_cs_overflow_logs < 16u) {
            g_cs_overflow_logs++;
            fprintf(stderr, "[k32/CS] OVERFLOW cap=%u va=0x%08x (all slots locked/waited!)\n",
                    GTA4_MAX_CS, guest_va);
        }
        return NULL;
    }

    cs_entry_t *e = &g_cs_tbl[chosen];
    cs_ensure_sync_locked(e);
    pthread_mutex_lock(&e->lock);
    uint32_t ng = cs_next_gen(e->gen);
    __atomic_store_n(&e->state, 0ull, __ATOMIC_SEQ_CST);
    __atomic_store_n(&e->owner_ret_va, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&e->gen, ng, __ATOMIC_RELEASE);
    __atomic_store_n(&e->in_use, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e->guest_va, guest_va, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->lock);

    g_cs_roving = (chosen + 1u >= GTA4_MAX_CS) ? 0u : (chosen + 1u);
    if (chosen + 1u > g_cs_hwm) {
        uint32_t prev = g_cs_hwm;
        g_cs_hwm = chosen + 1u;
        if ((prev < 4096u && g_cs_hwm >= 4096u) ||
            (prev < 8192u && g_cs_hwm >= 8192u) ||
            (prev < 16384u && g_cs_hwm >= 16384u) ||
            (prev < 24576u && g_cs_hwm >= 24576u)) {
            fprintf(stderr, "[k32/CS] high-water mark reached %u / %u\n", g_cs_hwm, GTA4_MAX_CS);
        }
    }
    uint32_t tag = cs_make_tag(chosen, ng);
    if (rd32(guest_va) == 0u) wr32(guest_va, 0xFFFFFFFFu);
    if (rd32(guest_va + 4u) == 0u) wr32(guest_va + 4u, 0xFFFFFFFFu);
    cs_store_tag(guest_va, tag);
    if (out_gen) *out_gen = ng;
    return e;
}

static cs_entry_t *cs_lookup_or_create_slow(uint32_t guest_va, uint32_t *out_gen) {
    if (GTA4_UNLIKELY(guest_va < 0x10000u)) return NULL;
    pthread_mutex_lock(&g_cs_lock);
    for (uint32_t i = 0; i < GTA4_MAX_CS; ++i) {
        if (g_cs_tbl[i].in_use && g_cs_tbl[i].guest_va == guest_va) {
            uint32_t gen = g_cs_tbl[i].gen;
            cs_store_tag(guest_va, cs_make_tag(i, gen));
            pthread_mutex_unlock(&g_cs_lock);
            if (out_gen) *out_gen = gen;
            return &g_cs_tbl[i];
        }
    }
    cs_entry_t *e = cs_alloc_slot_locked(guest_va, out_gen);
    pthread_mutex_unlock(&g_cs_lock);
    return e;
}

static inline cs_entry_t *cs_lookup_or_create(uint32_t guest_va, uint32_t *out_gen) {
    if (GTA4_UNLIKELY(guest_va < 0x10000u)) return NULL;
    uint32_t tag = cs_load_tag(guest_va);
    if (GTA4_LIKELY((tag & GTA4_CS_MAGIC_MASK) == GTA4_CS_MAGIC_VAL)) {
        uint32_t idx = tag & GTA4_CS_IDX_MASK;
        uint32_t gen = (tag >> GTA4_CS_GEN_SHIFT) & GTA4_CS_GEN_MASK;
        cs_entry_t *e = &g_cs_tbl[idx];
        if (GTA4_LIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) != 0 &&
                        __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) == guest_va &&
                        __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) == gen)) {
            if (out_gen) *out_gen = gen;
            return e;
        }
    }
    return cs_lookup_or_create_slow(guest_va, out_gen);
}

static void cs_reinit(uint32_t guest_va, uint32_t spin) {
    if (GTA4_UNLIKELY(guest_va < 0x10000u)) return;
    pthread_mutex_lock(&g_cs_lock);
    /* Invalidate any stale entry previously bound to guest_va (e.g. freed without DeleteCriticalSection) */
    for (uint32_t i = 0; i < GTA4_MAX_CS; ++i) {
        if (g_cs_tbl[i].in_use && g_cs_tbl[i].guest_va == guest_va) {
            cs_entry_t *old = &g_cs_tbl[i];
            cs_ensure_sync_locked(old);
            pthread_mutex_lock(&old->lock);
            __atomic_store_n(&old->guest_va, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&old->state, 0ull, __ATOMIC_SEQ_CST);
            __atomic_store_n(&old->owner_ret_va, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&old->gen, cs_next_gen(old->gen), __ATOMIC_RELEASE);
            __atomic_store_n(&old->in_use, 0, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&old->cv);
            pthread_mutex_unlock(&old->lock);
        }
    }
    memset(GTA4_PTR(guest_va), 0, 24);
    wr32(guest_va + 0u, 0xFFFFFFFFu); /* DebugInfo non-NULL (Win7+ sentinel) */
    wr32(guest_va + 4u, 0xFFFFFFFFu); /* LockCount = -1 (unlocked) */
    wr32(guest_va + 20u, spin);
    (void)cs_alloc_slot_locked(guest_va, NULL);
    pthread_mutex_unlock(&g_cs_lock);
}

static void cs_enter(CPU *c, uint32_t guest_va) {
    uint32_t gen = 0u;
    cs_entry_t *e = cs_lookup_or_create(guest_va, &gen);
    if (GTA4_UNLIKELY(!e)) return;

    uint32_t self_tid = current_tid(c);
    uint32_t ret_va = 0u;
    uint64_t cur = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (GTA4_UNLIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) == 0 ||
                          __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) != guest_va ||
                          __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) != gen)) {
            return;
        }
        if (GTA4_LIKELY(cur == 0ull)) {
            uint64_t next = cs_pack_state(self_tid, 1u);
            if (GTA4_LIKELY(__atomic_compare_exchange_n(&e->state, &cur, next, 0,
                                                        __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE))) {
                if (GTA4_LIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) != 0 &&
                                __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) == guest_va &&
                                __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) == gen)) {
                    __atomic_store_n(&e->owner_ret_va, safe_peek_ret_va_k32(c), __ATOMIC_RELAXED);
                    return;
                }
                /* Deleted/reinited concurrently right after our CAS; release cleanly */
                pthread_mutex_lock(&e->lock);
                uint64_t expected = next;
                if (__atomic_compare_exchange_n(&e->state, &expected, 0ull, 0,
                                                __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&e->owner_ret_va, 0u, __ATOMIC_RELAXED);
                    pthread_cond_broadcast(&e->cv);
                }
                pthread_mutex_unlock(&e->lock);
                return;
            }
            continue;
        }
        if (cs_state_owner(cur) == self_tid) {
            uint32_t rc = cs_state_rec(cur);
            if (GTA4_LIKELY(rc < 0xFFFFFFFFu)) {
                uint64_t next = cs_pack_state(self_tid, rc + 1u);
                if (GTA4_LIKELY(__atomic_compare_exchange_n(&e->state, &cur, next, 0,
                                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))) {
                    return;
                }
                continue;
            }
        }
        break;
    }

    /* Contended slow path */
    ret_va = safe_peek_ret_va_k32(c);
    pthread_mutex_lock(&e->lock);
    __atomic_fetch_add(&e->waiters, 1u, __ATOMIC_SEQ_CST);
    int diag_active = 0;
    for (;;) {
        if (gta4_win32_is_shutting_down() ||
            __atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) == 0 ||
            __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) != guest_va ||
            __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) != gen) {
            break;
        }
        cur = __atomic_load_n(&e->state, __ATOMIC_SEQ_CST);
        if (cur == 0ull) {
            uint64_t expected = 0ull;
            uint64_t next = cs_pack_state(self_tid, 1u);
            if (__atomic_compare_exchange_n(&e->state, &expected, next, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&e->owner_ret_va, ret_va, __ATOMIC_RELAXED);
                break;
            }
            continue;
        }
        if (cs_state_owner(cur) == self_tid) {
            uint32_t rc = cs_state_rec(cur);
            if (GTA4_LIKELY(rc < 0xFFFFFFFFu)) {
                uint64_t expected = cur;
                uint64_t next = cs_pack_state(self_tid, rc + 1u);
                if (__atomic_compare_exchange_n(&e->state, &expected, next, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    break;
                }
                continue;
            }
        }
        wait_diag_enter(GTA4_WK_CS, guest_va, cs_state_owner(cur), ret_va);
        diag_active = 1;
        pthread_cond_wait(&e->cv, &e->lock);
    }
    if (diag_active) wait_diag_exit();
    __atomic_fetch_sub(&e->waiters, 1u, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&e->lock);
}

static uint32_t cs_try_enter(CPU *c, uint32_t guest_va) {
    uint32_t gen = 0u;
    cs_entry_t *e = cs_lookup_or_create(guest_va, &gen);
    if (GTA4_UNLIKELY(!e)) return 0u;

    uint32_t self_tid = current_tid(c);
    uint64_t cur = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (GTA4_UNLIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) == 0 ||
                          __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) != guest_va ||
                          __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) != gen)) {
            return 0u;
        }
        if (cur == 0ull) {
            uint64_t next = cs_pack_state(self_tid, 1u);
            if (__atomic_compare_exchange_n(&e->state, &cur, next, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
                if (GTA4_LIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) != 0 &&
                                __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) == guest_va &&
                                __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) == gen)) {
                    __atomic_store_n(&e->owner_ret_va, safe_peek_ret_va_k32(c), __ATOMIC_RELAXED);
                    return 1u;
                }
                pthread_mutex_lock(&e->lock);
                uint64_t expected = next;
                if (__atomic_compare_exchange_n(&e->state, &expected, 0ull, 0,
                                                __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&e->owner_ret_va, 0u, __ATOMIC_RELAXED);
                    pthread_cond_broadcast(&e->cv);
                }
                pthread_mutex_unlock(&e->lock);
                return 0u;
            }
            continue;
        }
        if (cs_state_owner(cur) == self_tid) {
            uint32_t rc = cs_state_rec(cur);
            if (GTA4_LIKELY(rc < 0xFFFFFFFFu)) {
                uint64_t next = cs_pack_state(self_tid, rc + 1u);
                if (__atomic_compare_exchange_n(&e->state, &cur, next, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    return 1u;
                }
                continue;
            }
        }
        return 0u;
    }
}

static void cs_leave(CPU *c, uint32_t guest_va) {
    (void)c;
    if (GTA4_UNLIKELY(guest_va < 0x10000u)) return;
    uint32_t gen = 0u;
    cs_entry_t *e = cs_lookup_or_create(guest_va, &gen);
    if (GTA4_UNLIKELY(!e)) return;

    /* Match ntdll!RtlLeaveCriticalSection: cross-thread LeaveCriticalSection is valid
     * (RAGE phShapeTestBatch workers in L_010F6C40 enter on worker A and leave on worker B). */
    uint64_t cur = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (GTA4_UNLIKELY(__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) == 0 ||
                          __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) != guest_va ||
                          __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE) != gen)) {
            return;
        }
        uint32_t owner = cs_state_owner(cur);
        uint32_t rc    = cs_state_rec(cur);
        if (GTA4_UNLIKELY(owner == 0u || rc == 0u)) {
            return;
        }
        if (rc > 1u) {
            uint64_t next = cs_pack_state(owner, rc - 1u);
            if (GTA4_LIKELY(__atomic_compare_exchange_n(&e->state, &cur, next, 0,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))) {
                return;
            }
            continue;
        }
        if (GTA4_LIKELY(__atomic_compare_exchange_n(&e->state, &cur, 0ull, 0,
                                                    __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE))) {
            if (__atomic_load_n(&e->waiters, __ATOMIC_SEQ_CST) > 0u) {
                pthread_mutex_lock(&e->lock);
                pthread_cond_broadcast(&e->cv);
                pthread_mutex_unlock(&e->lock);
            }
            return;
        }
    }
}

static void cs_delete(uint32_t guest_va) {
    if (GTA4_UNLIKELY(guest_va < 0x10000u)) return;
    pthread_mutex_lock(&g_cs_lock);
    uint32_t tag = cs_load_tag(guest_va);
    cs_entry_t *found = NULL;
    if ((tag & GTA4_CS_MAGIC_MASK) == GTA4_CS_MAGIC_VAL) {
        uint32_t idx = tag & GTA4_CS_IDX_MASK;
        if (g_cs_tbl[idx].in_use && g_cs_tbl[idx].guest_va == guest_va) {
            found = &g_cs_tbl[idx];
        }
    }
    if (!found) {
        for (uint32_t i = 0; i < GTA4_MAX_CS; ++i) {
            if (g_cs_tbl[i].in_use && g_cs_tbl[i].guest_va == guest_va) {
                found = &g_cs_tbl[i];
                break;
            }
        }
    }
    if (found) {
        cs_ensure_sync_locked(found);
        pthread_mutex_lock(&found->lock);
        __atomic_store_n(&found->guest_va, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&found->state, 0ull, __ATOMIC_SEQ_CST);
        __atomic_store_n(&found->owner_ret_va, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&found->gen, cs_next_gen(found->gen), __ATOMIC_RELEASE);
        __atomic_store_n(&found->in_use, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&found->cv);
        pthread_mutex_unlock(&found->lock);
    }
    cs_store_tag(guest_va, 0u);
    wr32(guest_va, 0u);
    pthread_mutex_unlock(&g_cs_lock);
}

static void cs_release_abandoned_by_tid(uint32_t dead_tid) {
    if (dead_tid == 0u) return;
    pthread_mutex_lock(&g_cs_lock);
    for (uint32_t i = 0; i < GTA4_MAX_CS; ++i) {
        cs_entry_t *e = &g_cs_tbl[i];
        if (e->in_use && cs_state_owner(__atomic_load_n(&e->state, __ATOMIC_ACQUIRE)) == dead_tid) {
            pthread_mutex_lock(&e->lock);
            uint64_t cur = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
            if (e->in_use && cs_state_owner(cur) == dead_tid) {
                fprintf(stderr, "[k32/CS] Releasing abandoned CS va=0x%08X owned by exited tid=%u\n",
                        e->guest_va, dead_tid);
                __atomic_store_n(&e->state, 0ull, __ATOMIC_SEQ_CST);
                __atomic_store_n(&e->owner_ret_va, 0u, __ATOMIC_RELAXED);
                pthread_cond_broadcast(&e->cv);
            }
            pthread_mutex_unlock(&e->lock);
        }
    }
    pthread_mutex_unlock(&g_cs_lock);
}

static void htbl_release_abandoned_mutexes_by_tid(uint32_t dead_tid) {
    if (dead_tid == 0u) return;
    int woke_any = 0;
    pthread_mutex_lock(&g_htbl_lock);
    for (uint32_t i = 1; i < GTA4_MAX_HANDLES; ++i) {
        kobj_t *obj = &g_htbl[i];
        if (obj->in_use && !obj->closed && obj->kind == HOBJ_MUTEX) {
            pthread_mutex_lock(&obj->u.mutex.mtx);
            if (obj->u.mutex.owner_tid == dead_tid) {
                obj->u.mutex.owner_tid = 0u;
                obj->u.mutex.lock_count = 0;
                obj->u.mutex.abandoned = 1;
                pthread_cond_broadcast(&obj->u.mutex.cv);
                woke_any = 1;
            }
            pthread_mutex_unlock(&obj->u.mutex.mtx);
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    if (woke_any) notify_multi_waiters();
}

void gta4_win32_dump_thread_waits(uint32_t stuck_frame, uint32_t stuck_secs) {
    uint64_t now_ms = gta4_monotonic_ms();
    int dumped = 0;
    fprintf(stderr, "[FREEZE_DIAG] === frame=%u stuck_s=%u thread wait dump ===\n", stuck_frame, stuck_secs);
    for (int i = 0; i < GTA4_MAX_WAIT_DIAG; ++i) {
        wait_diag_slot_t *d = &g_wait_diag[i];
        if (!__atomic_load_n(&d->in_use, __ATOMIC_ACQUIRE)) continue;
        uint32_t wk = __atomic_load_n(&d->wait_kind, __ATOMIC_ACQUIRE);
        if (wk == GTA4_WK_NONE) continue;
        uint32_t tgt = __atomic_load_n(&d->wait_target, __ATOMIC_RELAXED);
        uint32_t owner = __atomic_load_n(&d->wait_owner_tid, __ATOMIC_RELAXED);
        uint32_t caller = __atomic_load_n(&d->wait_caller_va, __ATOMIC_RELAXED);
        uint64_t start_ms = __atomic_load_n(&d->wait_start_ms, __ATOMIC_RELAXED);
        uint64_t wait_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0ull;
        uint32_t owner_ret = 0u;
        if (wk == GTA4_WK_CS && tgt >= 0x10000u) {
            uint32_t tag = cs_load_tag(tgt);
            if ((tag & GTA4_CS_MAGIC_MASK) == GTA4_CS_MAGIC_VAL) {
                cs_entry_t *e = &g_cs_tbl[tag & GTA4_CS_IDX_MASK];
                if (__atomic_load_n(&e->in_use, __ATOMIC_ACQUIRE) &&
                    __atomic_load_n(&e->guest_va, __ATOMIC_ACQUIRE) == tgt) {
                    owner = cs_state_owner(__atomic_load_n(&e->state, __ATOMIC_ACQUIRE));
                    owner_ret = __atomic_load_n(&e->owner_ret_va, __ATOMIC_RELAXED);
                }
            }
        }
        fprintf(stderr,
                "[FREEZE_DIAG] tid=%u ktid=%d role=%d name=%s kind=%s target=0x%08X "
                "owner_tid=%u owner_ret=0x%08X caller_va=0x%08X waited_ms=%llu\n",
                d->guest_tid, d->ktid, d->role, d->name[0] ? d->name : "?",
                wait_kind_str(wk), tgt, owner, owner_ret, caller,
                (unsigned long long)wait_ms);
        dumped++;
    }
    if (dumped == 0) {
        fprintf(stderr, "[FREEZE_DIAG] (no guest threads currently blocked inside Win32 wait shims)\n");
    }
    fflush(stderr);
}

/* ============================================================================
 * VirtualAlloc & MapViewOfFile tracking tables
 * ============================================================================ */
#define GTA4_INIT_VALLOCS 4096
typedef struct {
    int      used;
    uint32_t base_va;     /* 4 KiB aligned guest VA returned to caller */
    uint32_t raw_va;      /* raw allocator VA (stream or heap) */
    uint32_t req_size;    /* caller requested size (page rounded) */
    uint32_t protect;
    int      is_stream;   /* 1 if allocated in 768 MiB streaming pool */
    int      committed;
} valloc_entry_t;

static pthread_mutex_t g_valloc_lock  = PTHREAD_MUTEX_INITIALIZER;
static valloc_entry_t *g_vallocs      = NULL;
static int             g_vallocs_cap  = 0;

static int ensure_valloc_capacity_locked(int min_cap) {
    if (g_vallocs && g_vallocs_cap >= min_cap) return 1;
    int new_cap = g_vallocs_cap ? g_vallocs_cap : GTA4_INIT_VALLOCS;
    while (new_cap < min_cap) {
        if (new_cap > INT_MAX / 2) return 0;
        new_cap *= 2;
    }
    valloc_entry_t *grown = (valloc_entry_t *)realloc(g_vallocs, (size_t)new_cap * sizeof(valloc_entry_t));
    if (!grown) return 0;
    memset(grown + g_vallocs_cap, 0, (size_t)(new_cap - g_vallocs_cap) * sizeof(valloc_entry_t));
    g_vallocs     = grown;
    g_vallocs_cap = new_cap;
    return 1;
}

#define GTA4_MAX_MAP_VIEWS 512
typedef struct {
    int      used;
    uint32_t view_va;
    uint32_t raw_va;
    size_t   size;
    int      fd;
    uint64_t file_offset;
    int      writable;
    int      is_stream;
} map_view_entry_t;

static pthread_mutex_t  g_mapview_lock = PTHREAD_MUTEX_INITIALIZER;
static map_view_entry_t g_mapviews[GTA4_MAX_MAP_VIEWS];

/* ============================================================================
 * Module Handle Registry
 * ============================================================================ */
typedef struct {
    uint32_t handle;
    char     name[64];
} mod_entry_t;

#define GTA4_MAX_MODS 64
static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static mod_entry_t g_mods[GTA4_MAX_MODS] = {
    { 0x00D90000u, "GTAIV.exe" },
    { 0x76000000u, "KERNEL32.dll" },
    { 0x76010000u, "USER32.dll" },
    { 0x76020000u, "GDI32.dll" },
    { 0x76030000u, "ADVAPI32.dll" },
    { 0x76040000u, "SHELL32.dll" },
    { 0x76050000u, "WINMM.dll" },
    { 0x76060000u, "ole32.dll" },
    { 0x76070000u, "OLEAUT32.dll" },
    { 0x76080000u, "CRYPT32.dll" },
    { 0x76090000u, "WINTRUST.dll" },
    { 0x760A0000u, "WS2_32.dll" },
    { 0x760B0000u, "VERSION.dll" },
    { 0x760C0000u, "PSAPI.DLL" },
    { 0x760D0000u, "POWRPROF.dll" },
    { 0x760E0000u, "RPCRT4.dll" },
    { 0x760F0000u, "SHLWAPI.dll" },
    { 0x76100000u, "d3d9.dll" },
    { 0x76110000u, "DINPUT8.dll" },
    { 0x76120000u, "DSOUND.dll" },
    { 0x76130000u, "binkw32.dll" },
    { 0x76140000u, "WMVCore.DLL" },
    { 0x76150000u, "steam_api.dll" },
    { 0x76160000u, "xinput9_1_0.dll" },
    { 0x76190000u, "dxgi.dll" },
    { 0x761A0000u, "ddraw.dll" },
    { 0x761B0000u, "rgsc.dll" },
    { 0x761C0000u, "vcomp110.dll" },
    { 0x761D0000u, "d3dx9_43.dll" },
};
static uint32_t g_mod_base_count = 29u;
static uint32_t g_mod_count      = 29u;

static const char *mod_basename(const char *path) {
    const char *s1 = strrchr(path, '\\');
    const char *s2 = strrchr(path, '/');
    const char *b = path;
    if (s1 && s1 + 1 > b) b = s1 + 1;
    if (s2 && s2 + 1 > b) b = s2 + 1;
    return b;
}

static int is_blocked_external_mod(const char *path, const char *base) {
    if (!base || !base[0]) return 0;
    size_t blen = strlen(base);
    if (blen >= 4u && strcasecmp(base + blen - 4u, ".asi") == 0) return 1;
    if (path && (strcasestr(path, "plugins/") || strcasestr(path, "plugins\\"))) {
        return 1;
    }
    return 0;
}

static const char *alias_hle_mod_name(const char *base, uint32_t caller_va) {
    if (!base) return "";
    /* Route GTAIV RGSC loader (0x01051AFA) or socialclub module names to clean-room rgsc.dll HLE */
    if (caller_va == 0x01051AFAu || strncasecmp(base, "socialclub", 10) == 0) {
        return "rgsc.dll";
    }
    if (strncasecmp(base, "xinput", 6) == 0) {
        return "xinput9_1_0.dll";
    }
    if (strncasecmp(base, "d3dx9_", 6) == 0) {
        return "d3dx9_43.dll";
    }
    if (strcasecmp(base, "atiadlxy.dll") == 0) {
        return "atiadlxx.dll";
    }
    if (strcasecmp(base, "nvapi64.dll") == 0) {
        return "nvapi.dll";
    }
    return base;
}

static uint32_t mod_find_or_add(const char *name, int create, uint32_t caller_va) {
    if (!name || !name[0]) return GTA4_IMAGE_BASE;
    const char *raw_base = mod_basename(name);
    if (is_blocked_external_mod(name, raw_base)) {
        fprintf(stderr, "[win32/HLE] Blocked external module load (clean-room): %s\n", name);
        return 0u;
    }
    const char *base = alias_hle_mod_name(raw_base, caller_va);
    pthread_mutex_lock(&g_mod_lock);
    for (uint32_t i = 0; i < g_mod_count; ++i) {
        if (strcasecmp(g_mods[i].name, base) == 0) {
            uint32_t h = g_mods[i].handle;
            pthread_mutex_unlock(&g_mod_lock);
            return h;
        }
        /* Match without .dll extension */
        size_t blen = strlen(base);
        size_t mlen = strlen(g_mods[i].name);
        if (mlen > 4u && strcasecmp(g_mods[i].name + mlen - 4u, ".dll") == 0 &&
            blen == mlen - 4u && strncasecmp(g_mods[i].name, base, blen) == 0) {
            uint32_t h = g_mods[i].handle;
            pthread_mutex_unlock(&g_mod_lock);
            return h;
        }
    }
    /* Never create synthetic handles for unknown game-folder DLLs; only allow Windows system probes */
    int is_win_sys = (strncasecmp(name, "C:\\Windows\\", 11) == 0 ||
                      strncasecmp(name, "C:/Windows/", 11) == 0);
    if (!create || !is_win_sys || g_mod_count >= GTA4_MAX_MODS) {
        pthread_mutex_unlock(&g_mod_lock);
        if (create && !is_win_sys) {
            fprintf(stderr, "[win32/HLE] Blocked external non-HLE module (clean-room): %s\n", name);
        }
        return 0u;
    }
    uint32_t h = 0x77000000u + (g_mod_count * 0x00010000u);
    g_mods[g_mod_count].handle = h;
    snprintf(g_mods[g_mod_count].name, sizeof(g_mods[g_mod_count].name), "%s", base);
    g_mod_count++;
    pthread_mutex_unlock(&g_mod_lock);
    fprintf(stderr, "[win32/HLE] LoadLibrary('%s') -> synthetic handle 0x%08X (%s)\n", name, h, base);
    return h;
}

static const char *mod_name_from_handle(uint32_t h) {
    if (h == 0u || h == GTA4_IMAGE_BASE) return "GTAIV.exe";
    pthread_mutex_lock(&g_mod_lock);
    for (uint32_t i = 0; i < g_mod_count; ++i) {
        if (g_mods[i].handle == h) {
            const char *n = g_mods[i].name;
            pthread_mutex_unlock(&g_mod_lock);
            return n;
        }
    }
    pthread_mutex_unlock(&g_mod_lock);
    return NULL;
}

/* ============================================================================
 * Guest Thread Bootstrap & Synchronization
 * ============================================================================ */
static uint32_t current_tid(CPU *c) {
    if (c && c->fs_base >= GTA4_TIB_BASE && c->fs_base < GTA4_TIB_END) {
        uint32_t t = FS_RD32(c, GTA4_TIB_OFF_TID);
        if (t != 0u) {
            g_tls_tid = t;
            return t;
        }
    }
    if (g_tls_tid == 0u) {
        g_tls_tid = __atomic_fetch_add(&g_next_tid, 1u, __ATOMIC_SEQ_CST);
    }
    return g_tls_tid;
}

typedef struct {
    kobj_t  *obj;
    uint32_t stack_size;
} thread_boot_t;

#ifdef __APPLE__
__attribute__((weak)) int gta4_sched_is_protected_pthread(pthread_t pt) {
    (void)pt;
    return 0;
}
#else
__attribute__((weak)) extern int gta4_sched_is_protected_pthread(pthread_t pt);
#endif

#ifndef __APPLE__
static int win32_prio_to_nice(int prio) {
    if (prio <= -15) return 15;
    if (prio <= -2)  return 10;
    if (prio == -1)  return 5;
    if (prio == 0)   return 0;
    if (prio == 1)   return -4;
    if (prio == 2)   return -8;
    return -12;
}
#endif

static void apply_win32_thread_priority(pid_t ktid, int prio) {
#ifdef __APPLE__
    if (ktid == 0) {
        qos_class_t qos = QOS_CLASS_USER_INITIATED;
        if (prio >= 2)       qos = QOS_CLASS_USER_INTERACTIVE;
        else if (prio >= 0)  qos = QOS_CLASS_USER_INITIATED;
        else                 qos = QOS_CLASS_UTILITY;
        (void)pthread_set_qos_class_self_np(qos, 0);
    }
#else
    (void)setpriority(PRIO_PROCESS, (id_t)ktid, win32_prio_to_nice(prio));
#endif
}

static inline int is_current_thread_protected(void) {
    if (g_tls_main_exit_jmpbuf != NULL) return 1;
    kobj_t *obj = g_tls_thread_obj;
    if (obj && obj->kind == HOBJ_THREAD &&
        (obj->u.thread.is_audio_thread || obj->u.thread.is_protected_thread)) {
        return 1;
    }
    if (gta4_sched_is_protected_pthread && gta4_sched_is_protected_pthread(pthread_self())) {
        return 1;
    }
    return 0;
}

static inline int is_thread_obj_protected_locked(const kobj_t *obj) {
    if (!obj || obj->kind != HOBJ_THREAD) return 0;
    if (obj->u.thread.is_audio_thread || obj->u.thread.is_protected_thread) return 1;
    if (!obj->u.thread.exited &&
        __atomic_load_n(&obj->u.thread.pt_valid, __ATOMIC_ACQUIRE) &&
        gta4_sched_is_protected_pthread &&
        gta4_sched_is_protected_pthread(obj->u.thread.pt)) {
        return 1;
    }
    return 0;
}

static inline void flush_self_qos_if_pending(void) {
#ifdef __APPLE__
    kobj_t *obj = g_tls_thread_obj;
    if (!obj || obj->kind != HOBJ_THREAD) return;
    if (__builtin_expect(__atomic_load_n(&obj->u.thread.qos_pending, __ATOMIC_ACQUIRE) == 0, 1)) {
        return;
    }
    pthread_mutex_lock(&obj->u.thread.mtx);
    int pending  = __atomic_exchange_n(&obj->u.thread.qos_pending, 0, __ATOMIC_ACQ_REL);
    int eff_prio = obj->u.thread.desired_prio;
    int is_prot  = is_thread_obj_protected_locked(obj) || (g_tls_main_exit_jmpbuf != NULL);
    int is_util  = obj->u.thread.is_utility_named;
    pthread_mutex_unlock(&obj->u.thread.mtx);
    if (pending) {
        if (is_prot && eff_prio < 2) {
            eff_prio = 2;
        } else if (is_util && eff_prio < 2) {
            eff_prio = -2;
        }
        g_tls_thread_priority = eff_prio;
        apply_win32_thread_priority(0, eff_prio);
    }
#endif
}

static int str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int thread_name_is_utility(const char *name) {
    if (!name || !name[0]) return 0;
    if (str_contains_ci(name, "Bink")) {
        return 1;
    }
    for (const char *p = name; p[0] && p[1]; ++p) {
        if (tolower((unsigned char)p[0]) == 'i' && tolower((unsigned char)p[1]) == 'o') {
            int prev_alpha = (p > name) && isalpha((unsigned char)p[-1]);
            int next_alpha = isalpha((unsigned char)p[2]);
            int camel_io   = isupper((unsigned char)p[0]) &&
                             (isupper((unsigned char)p[1]) || !next_alpha || isupper((unsigned char)p[2]));
            if ((!prev_alpha || camel_io) && (!prev_alpha || isupper((unsigned char)p[0]))) {
                return 1;
            }
        }
        if (tolower((unsigned char)p[0]) == 'i' && p[1] == '/' &&
            tolower((unsigned char)p[2]) == 'o') {
            return 1;
        }
    }
    return 0;
}

static int thread_name_is_protected(const char *name) {
    if (!name || !name[0]) return 0;
    return str_contains_ci(name, "Render") ||
           str_contains_ci(name, "Audio") ||
           str_contains_ci(name, "Sound");
}

static void guest_thread_release_resources(void) {
    gta4_heap_flush_thread_cache();
    if (g_tls_tib_va) {
        gta4_tib_free(g_tls_tib_va);
        g_tls_tib_va = 0u;
    }
    if (g_tls_stack_bottom) {
        gta4_stack_free(g_tls_stack_bottom, g_tls_stack_size);
        g_tls_stack_bottom = 0u;
        g_tls_stack_size   = 0u;
    }
    gta4_tls_set_current_cpu(NULL);
}

static void guest_thread_mark_exited(kobj_t *obj, uint32_t exit_code) {
    uint32_t dead_tid = (obj && obj->kind == HOBJ_THREAD && obj->u.thread.tid) ? obj->u.thread.tid : g_tls_tid;
    if (dead_tid != 0u) {
        if (gta4_win32_is_shutting_down()) {
            cs_release_abandoned_by_tid(dead_tid);
        }
        htbl_release_abandoned_mutexes_by_tid(dead_tid);
    }
    wait_diag_release_slot();
    if (obj && obj->kind == HOBJ_THREAD) {
        pid_t exited_ktid = 0;
        pthread_mutex_lock(&obj->u.thread.mtx);
        obj->u.thread.exit_code = exit_code;
        obj->u.thread.exited    = 1;
        exited_ktid = obj->u.thread.ktid;
        pthread_cond_broadcast(&obj->u.thread.cv);
        pthread_mutex_unlock(&obj->u.thread.mtx);
        notify_multi_waiters();
#if defined(__linux__) || defined(__ANDROID__)
        if (exited_ktid > 0) {
            gta4_sched_unregister_worker_tid((int32_t)exited_ktid);
        }
#else
        (void)exited_ktid;
#endif

        pthread_mutex_lock(&g_htbl_lock);
        obj->u.thread.cleanup_ready = 1;
        uint32_t cur = __atomic_load_n(&obj->state_ref, __ATOMIC_ACQUIRE);
        if (obj->in_use && obj->kind == HOBJ_THREAD && obj->closed && (cur & KOBJ_REF_MASK) == 0u) {
            kobj_destroy_locked(obj);
        }
        pthread_mutex_unlock(&g_htbl_lock);
    }
    g_tls_thread_obj = NULL;

    active_threads_ensure_cv_init();
    pthread_mutex_lock(&g_active_threads_lock);
    if (g_active_guest_threads > 0u) g_active_guest_threads--;
    pthread_cond_broadcast(&g_active_threads_cv);
    pthread_mutex_unlock(&g_active_threads_lock);
}

static void *guest_thread_trampoline(void *arg) {
    thread_boot_t *tb = (thread_boot_t *)arg;
    kobj_t *obj = tb->obj;
    uint32_t stack_size = tb->stack_size;
    free(tb);

    pthread_mutex_lock(&obj->u.thread.mtx);
#if defined(SYS_gettid) && !defined(__APPLE__)
    obj->u.thread.ktid = (pid_t)syscall(SYS_gettid);
#endif
    while (obj->u.thread.suspended && !gta4_win32_is_shutting_down()) {
        pthread_cond_wait(&obj->u.thread.cv, &obj->u.thread.mtx);
    }
    if (gta4_win32_is_shutting_down()) {
        pthread_mutex_unlock(&obj->u.thread.mtx);
        guest_thread_mark_exited(obj, 0u);
        return NULL;
    }
    int init_prio = obj->u.thread.desired_prio;
    int is_audio  = obj->u.thread.is_audio_thread;
    int is_util   = obj->u.thread.is_utility_named;
    int is_prot   = is_thread_obj_protected_locked(obj);
    int has_aff   = obj->u.thread.has_affinity_mask;
    uint32_t aff_mask = obj->u.thread.affinity_mask;
    uint32_t tid      = obj->u.thread.tid;
    uint32_t start_va = obj->u.thread.start_va;
    uint32_t real_fn  = obj->u.thread.real_start_va ? obj->u.thread.real_start_va : start_va;
    uint32_t param    = obj->u.thread.param;
    /* Classify RAGE thread roles AFTER waking from CREATE_SUSPENDED so SetThreadPriority has run! */
    int ded_role = 0;
    if (real_fn == 0x0126A370u) {
        ded_role = 1; /* grcDevice Render thread -> CPU 6 */
        is_prot  = 1;
        obj->u.thread.is_protected_thread = 1;
    } else if (is_audio) {
        ded_role = 2; /* Audio mixer / controller / stream -> CPU 0..1, nice -8 */
    } else if (!is_util && ((real_fn == 0x00D9F080u && init_prio >= 0) || real_fn == 0x012006D0u)) {
        ded_role = 3; /* Primary Fork-Join Job / phSimulator solver worker -> CPU 2..4, nice -6 */
    } else {
        ded_role = 4; /* Zlib streamer / low-prio pool / I/O / pathfinder / bg -> CPU 0..1, nice 0 */
    }
    obj->u.thread.dedicated_role = ded_role;
    __atomic_store_n(&obj->u.thread.qos_pending, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&obj->u.thread.mtx);

    g_tls_tid             = tid;
    g_tls_thread_obj      = obj;
    g_tls_thread_priority = init_prio;
    char tname[24];
    if (ded_role == 1) {
        snprintf(tname, sizeof(tname), "GTA4_Render");
    } else if (ded_role == 2) {
        snprintf(tname, sizeof(tname), "GTA4_Aud_%u", tid);
    } else if (ded_role == 3) {
        snprintf(tname, sizeof(tname), "GTA4_Job_%u", tid);
    } else {
        snprintf(tname, sizeof(tname), "GTA4_Bg_%u", tid);
    }
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
    {
#ifdef __APPLE__
        (void)pthread_setname_np(tname);
#else
        (void)pthread_setname_np(pthread_self(), tname);
#endif
        (void)wait_diag_claim_slot(tid, ded_role, tname);
    }
#endif
    if (ded_role == 1) {
        (void)gta4_sched_register_render_thread();
    } else if (ded_role == 2) {
        (void)gta4_sched_pin_role(GTA4_THREAD_AUDIO);
#if defined(SYS_gettid) && !defined(__APPLE__)
        {
            const char *leg = getenv("GTA4_ADPF_LEGACY_SESSION");
            if (leg && leg[0] == '1') {
                int32_t ktid = (int32_t)syscall(SYS_gettid);
                if (ktid > 0) gta4_sched_attach_adpf_threads(&ktid, 1, 0LL);
            }
        }
#endif
    } else if (ded_role == 3) {
#ifdef __APPLE__
        (void)gta4_sched_pin_role(GTA4_THREAD_PHYSICS);
#else
        (void)gta4_sched_pin_role(GTA4_THREAD_PHYSICS);
#if defined(SYS_gettid)
        gta4_sched_register_worker_tid((int32_t)syscall(SYS_gettid));
#endif
#endif
    } else {
        (void)gta4_sched_pin_role(GTA4_THREAD_BACKGROUND);
    }
#ifdef __APPLE__
    {
        int eff_prio = is_prot ? (init_prio < 2 ? 2 : init_prio)
                               : (is_util && init_prio < 2 ? -2 : init_prio);
        g_tls_thread_priority = eff_prio;
        apply_win32_thread_priority(0, eff_prio);
    }
#else
    if (ded_role == 2) {
        apply_win32_thread_priority(0, 2); /* nice -8 */
    } else if (ded_role == 1 || ded_role == 3) {
        (void)setpriority(PRIO_PROCESS, 0, -6);
    } else if (init_prio != 0 && ded_role == 0) {
        apply_win32_thread_priority(0, init_prio);
    }
#endif
    if (has_aff && !is_audio && ded_role == 0) (void)gta4_sched_pin_guest_affinity_tid(0, aff_mask);

    uint32_t alloc_stack_size = stack_size ? stack_size : (2u * 1024u * 1024u);
    uint32_t stack_bottom = 0u;
    uint32_t stack_top    = gta4_stack_alloc(alloc_stack_size, &stack_bottom);
    uint32_t tib_va       = stack_top ? gta4_tib_alloc(tid, stack_top, stack_bottom) : 0u;
    if (!stack_top || !tib_va) {
        if (tib_va) gta4_tib_free(tib_va);
        if (stack_bottom) gta4_stack_free(stack_bottom, alloc_stack_size);
        guest_thread_mark_exited(obj, 1u);
        return NULL;
    }
    g_tls_tib_va       = tib_va;
    g_tls_stack_bottom = stack_bottom;
    g_tls_stack_size   = alloc_stack_size;

    void *cpu_raw = NULL;
    if (posix_memalign(&cpu_raw, 64u, sizeof(CPU)) != 0 || !cpu_raw) {
        if (tib_va) gta4_tib_free(tib_va);
        if (stack_bottom) gta4_stack_free(stack_bottom, alloc_stack_size);
        g_tls_tib_va       = 0u;
        g_tls_stack_bottom = 0u;
        g_tls_stack_size   = 0u;
        guest_thread_mark_exited(obj, 1u);
        return NULL;
    }
    CPU * const cpu = (CPU *)cpu_raw;
    memset(cpu, 0, sizeof(*cpu));
    cpu->esp     = stack_top;
    cpu->fs_base = tib_va;
    cpu->eip     = start_va;
    int fr_slot  = k32_fr_register_worker(tname, cpu);
    gta4_tls_set_current_cpu(cpu);
    gta4_tls_run_callbacks(cpu, GTA4_DLL_THREAD_ATTACH);

    volatile int unwound_on_shutdown = 0;
    jmp_buf worker_exit_jb;
    if (setjmp(worker_exit_jb) == 0) {
        g_tls_worker_exit_jmpbuf = &worker_exit_jb;
        flush_self_qos_if_pending();
        /* __stdcall DWORD ThreadProc(LPVOID lpParameter) */
        push32(cpu, param);
        push32(cpu, 0x0EFFFFF0u);
        dispatch(cpu, start_va);
        g_tls_worker_exit_jmpbuf = NULL;
    } else {
        g_tls_worker_exit_jmpbuf = NULL;
        unwound_on_shutdown = 1;
    }

    if (!unwound_on_shutdown && !gta4_win32_is_shutting_down()) {
        gta4_tls_run_callbacks(cpu, GTA4_DLL_THREAD_DETACH);
    }
    uint32_t exit_code = unwound_on_shutdown ? 0u : cpu->eax;
    k32_fr_unregister_worker(fr_slot);
    guest_thread_release_resources();
    free(cpu);
    guest_thread_mark_exited(obj, exit_code);
    return NULL;
}

static void make_abs_timeout(struct timespec *ts, uint32_t timeout_ms) {
    clock_gettime(CLOCK_MONOTONIC, ts);
    uint64_t add_ns = (uint64_t)timeout_ms * 1000000ull;
    ts->tv_sec  += (time_t)(add_ns / 1000000000ull);
    ts->tv_nsec += (long)(add_ns % 1000000000ull);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec  += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static inline int kobj_is_closing(const kobj_t *obj) {
    return (__atomic_load_n(&obj->state_ref, __ATOMIC_ACQUIRE) & KOBJ_STATE_CLOSING) != 0u;
}

uint32_t gta4_wait_handle(uint32_t handle, uint32_t timeout_ms) {
    flush_self_qos_if_pending();
    if (gta4_win32_is_shutting_down()) {
        gta4_win32_maybe_unwind_worker();
        return GTA4_WAIT_FAILED;
    }
    if (handle == 0xFFFFFFFFu || handle == 0xFFFFFFFEu) return GTA4_WAIT_OBJECT_0;

    kobj_t *obj = htbl_acquire(handle);
    if (!obj) return GTA4_WAIT_FAILED;

    CPU *cur_cpu = gta4_tls_get_current_cpu();
    uint32_t caller_va = (timeout_ms != 0u) ? safe_peek_ret_va_k32(cur_cpu) : 0u;
    int diag_active = 0;

    struct timespec deadline;
    const int has_deadline = (timeout_ms != 0u && timeout_ms != 0xFFFFFFFFu);
    int deadline_ready = 0;

    uint32_t res = GTA4_WAIT_OBJECT_0;
    if (obj->kind == HOBJ_EVENT) {
        pthread_mutex_lock(&obj->u.event.mtx);
        uint32_t enter_pulse = obj->u.event.pulse_gen;
        obj->u.event.waiters++;
        while (!obj->u.event.signaled && !gta4_win32_is_shutting_down() && !kobj_is_closing(obj)) {
            if (obj->u.event.pulse_gen != enter_pulse && obj->u.event.pulse_credits > 0u) {
                obj->u.event.pulse_credits--;
                obj->u.event.waiters--;
                pthread_mutex_unlock(&obj->u.event.mtx);
                if (diag_active) wait_diag_exit();
                htbl_release(obj);
                return GTA4_WAIT_OBJECT_0;
            }
            if (timeout_ms == 0u) { res = GTA4_WAIT_TIMEOUT; break; }
            if (!diag_active) {
                wait_diag_enter(GTA4_WK_EVENT, handle, 0u, caller_va);
                diag_active = 1;
            }
            if (has_deadline && !deadline_ready) { make_abs_timeout(&deadline, timeout_ms); deadline_ready = 1; }
            int rc = has_deadline
                ? cond_timedwait_monotonic_abs(&obj->u.event.cv, &obj->u.event.mtx, &deadline)
                : pthread_cond_wait(&obj->u.event.cv, &obj->u.event.mtx);
            if (rc == ETIMEDOUT) { res = GTA4_WAIT_TIMEOUT; break; }
        }
        obj->u.event.waiters--;
        if (gta4_win32_is_shutting_down() || kobj_is_closing(obj)) res = GTA4_WAIT_FAILED;
        else if (res == GTA4_WAIT_OBJECT_0 && !obj->u.event.manual_reset) {
            obj->u.event.signaled = 0;
        }
        pthread_mutex_unlock(&obj->u.event.mtx);
    } else if (obj->kind == HOBJ_MUTEX) {
        uint32_t self_tid = current_tid(cur_cpu);
        pthread_mutex_lock(&obj->u.mutex.mtx);
        while (obj->u.mutex.owner_tid != 0u && obj->u.mutex.owner_tid != self_tid &&
               !gta4_win32_is_shutting_down() && !kobj_is_closing(obj)) {
            if (timeout_ms == 0u) { res = GTA4_WAIT_TIMEOUT; break; }
            if (!diag_active) {
                wait_diag_enter(GTA4_WK_MUTEX, handle, obj->u.mutex.owner_tid, caller_va);
                diag_active = 1;
            }
            if (has_deadline && !deadline_ready) { make_abs_timeout(&deadline, timeout_ms); deadline_ready = 1; }
            int rc = has_deadline
                ? cond_timedwait_monotonic_abs(&obj->u.mutex.cv, &obj->u.mutex.mtx, &deadline)
                : pthread_cond_wait(&obj->u.mutex.cv, &obj->u.mutex.mtx);
            if (rc == ETIMEDOUT) { res = GTA4_WAIT_TIMEOUT; break; }
        }
        if (gta4_win32_is_shutting_down() || kobj_is_closing(obj)) res = GTA4_WAIT_FAILED;
        else if (res == GTA4_WAIT_OBJECT_0) {
            obj->u.mutex.owner_tid = self_tid;
            obj->u.mutex.lock_count++;
            obj->u.mutex.abandoned = 0;
        }
        pthread_mutex_unlock(&obj->u.mutex.mtx);
    } else if (obj->kind == HOBJ_SEMAPHORE) {
        pthread_mutex_lock(&obj->u.sem.mtx);
        while (obj->u.sem.count <= 0 && !gta4_win32_is_shutting_down() && !kobj_is_closing(obj)) {
            if (timeout_ms == 0u) { res = GTA4_WAIT_TIMEOUT; break; }
            if (!diag_active) {
                wait_diag_enter(GTA4_WK_SEMAPHORE, handle, 0u, caller_va);
                diag_active = 1;
            }
            if (has_deadline && !deadline_ready) { make_abs_timeout(&deadline, timeout_ms); deadline_ready = 1; }
            int rc = has_deadline
                ? cond_timedwait_monotonic_abs(&obj->u.sem.cv, &obj->u.sem.mtx, &deadline)
                : pthread_cond_wait(&obj->u.sem.cv, &obj->u.sem.mtx);
            if (rc == ETIMEDOUT) {
                gta4_sem_timeout_locked(&obj->u.sem.cv, obj->u.sem.count);
                res = GTA4_WAIT_TIMEOUT;
                break;
            }
        }
        if (gta4_win32_is_shutting_down() || kobj_is_closing(obj)) res = GTA4_WAIT_FAILED;
        else if (res == GTA4_WAIT_OBJECT_0) {
            obj->u.sem.count--;
        }
        pthread_mutex_unlock(&obj->u.sem.mtx);
    } else if (obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        while (!obj->u.thread.exited && !gta4_win32_is_shutting_down() && !kobj_is_closing(obj)) {
            if (timeout_ms == 0u) { res = GTA4_WAIT_TIMEOUT; break; }
            if (!diag_active) {
                wait_diag_enter(GTA4_WK_THREAD, handle, obj->u.thread.tid, caller_va);
                diag_active = 1;
            }
            if (has_deadline && !deadline_ready) { make_abs_timeout(&deadline, timeout_ms); deadline_ready = 1; }
            int rc = has_deadline
                ? cond_timedwait_monotonic_abs(&obj->u.thread.cv, &obj->u.thread.mtx, &deadline)
                : pthread_cond_wait(&obj->u.thread.cv, &obj->u.thread.mtx);
            if (rc == ETIMEDOUT) { res = GTA4_WAIT_TIMEOUT; break; }
        }
        if ((gta4_win32_is_shutting_down() || kobj_is_closing(obj)) && !obj->u.thread.exited) res = GTA4_WAIT_FAILED;
        pthread_mutex_unlock(&obj->u.thread.mtx);
    }
    if (diag_active) wait_diag_exit();
    htbl_release(obj);
    if (res == GTA4_WAIT_FAILED && gta4_win32_is_shutting_down()) {
        gta4_win32_maybe_unwind_worker();
    }
    return res;
}

static void kobj_lock_sync_mtx(kobj_t *obj) {
    if (obj->kind == HOBJ_EVENT) pthread_mutex_lock(&obj->u.event.mtx);
    else if (obj->kind == HOBJ_MUTEX) pthread_mutex_lock(&obj->u.mutex.mtx);
    else if (obj->kind == HOBJ_SEMAPHORE) pthread_mutex_lock(&obj->u.sem.mtx);
    else if (obj->kind == HOBJ_THREAD) pthread_mutex_lock(&obj->u.thread.mtx);
}

static void kobj_unlock_sync_mtx(kobj_t *obj) {
    if (obj->kind == HOBJ_EVENT) pthread_mutex_unlock(&obj->u.event.mtx);
    else if (obj->kind == HOBJ_MUTEX) pthread_mutex_unlock(&obj->u.mutex.mtx);
    else if (obj->kind == HOBJ_SEMAPHORE) pthread_mutex_unlock(&obj->u.sem.mtx);
    else if (obj->kind == HOBJ_THREAD) pthread_mutex_unlock(&obj->u.thread.mtx);
}

/* Returns: 1 = all acquired atomically, 0 = not all ready (nothing consumed), -1 = invalid/closing */
static int try_acquire_all_handles(uint32_t count, const uint32_t *handles, uint32_t self_tid) {
    kobj_t *uniq[64];
    uint32_t use_cnt[64];
    uint32_t u_cnt = 0u;
    int invalid = 0;

    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t h = handles[i];
        if (h == 0xFFFFFFFFu || h == 0xFFFFFFFEu) continue;
        kobj_t *obj = htbl_acquire(h);
        if (!obj) { invalid = 1; break; }
        int found = 0;
        for (uint32_t k = 0u; k < u_cnt; ++k) {
            if (uniq[k] == obj) {
                use_cnt[k]++;
                htbl_release(obj); /* keep single ref per unique object */
                found = 1;
                break;
            }
        }
        if (!found) {
            uniq[u_cnt] = obj;
            use_cnt[u_cnt] = 1u;
            u_cnt++;
        }
    }
    if (invalid) {
        for (uint32_t k = 0u; k < u_cnt; ++k) htbl_release(uniq[k]);
        return -1;
    }
    if (u_cnt == 0u) return 1;

    /* Canonical pointer-order lock acquisition prevents any AB-BA deadlock */
    for (uint32_t i = 1u; i < u_cnt; ++i) {
        kobj_t *key_obj = uniq[i];
        uint32_t key_cnt = use_cnt[i];
        int j = (int)i - 1;
        while (j >= 0 && (uintptr_t)uniq[j] > (uintptr_t)key_obj) {
            uniq[j + 1] = uniq[j];
            use_cnt[j + 1] = use_cnt[j];
            j--;
        }
        uniq[j + 1] = key_obj;
        use_cnt[j + 1] = key_cnt;
    }

    for (uint32_t k = 0u; k < u_cnt; ++k) kobj_lock_sync_mtx(uniq[k]);

    int all_ready = 1;
    int any_closing = 0;
    for (uint32_t k = 0u; k < u_cnt; ++k) {
        kobj_t *o = uniq[k];
        if (kobj_is_closing(o) && !(o->kind == HOBJ_THREAD && o->u.thread.exited)) {
            any_closing = 1;
            all_ready = 0;
            break;
        }
        if (o->kind == HOBJ_EVENT) {
            if (!o->u.event.signaled) { all_ready = 0; break; }
        } else if (o->kind == HOBJ_MUTEX) {
            if (o->u.mutex.owner_tid != 0u && o->u.mutex.owner_tid != self_tid) { all_ready = 0; break; }
        } else if (o->kind == HOBJ_SEMAPHORE) {
            if (o->u.sem.count < (int32_t)use_cnt[k]) { all_ready = 0; break; }
        } else if (o->kind == HOBJ_THREAD) {
            if (!o->u.thread.exited) { all_ready = 0; break; }
        }
    }

    if (all_ready && !any_closing) {
        for (uint32_t k = 0u; k < u_cnt; ++k) {
            kobj_t *o = uniq[k];
            if (o->kind == HOBJ_EVENT && !o->u.event.manual_reset) {
                o->u.event.signaled = 0;
            } else if (o->kind == HOBJ_MUTEX) {
                o->u.mutex.owner_tid = self_tid;
                o->u.mutex.lock_count += (int)use_cnt[k];
                o->u.mutex.abandoned = 0;
            } else if (o->kind == HOBJ_SEMAPHORE) {
                o->u.sem.count -= (int32_t)use_cnt[k];
            }
        }
    }

    for (int k = (int)u_cnt - 1; k >= 0; --k) kobj_unlock_sync_mtx(uniq[k]);
    for (uint32_t k = 0u; k < u_cnt; ++k) htbl_release(uniq[k]);
    if (any_closing) return -1;
    return all_ready ? 1 : 0;
}

uint32_t gta4_wait_multiple(uint32_t count, const uint32_t *handles, int wait_all, uint32_t timeout_ms) {
    flush_self_qos_if_pending();
    if (gta4_win32_is_shutting_down()) {
        gta4_win32_maybe_unwind_worker();
        return GTA4_WAIT_FAILED;
    }
    if (count == 0u || count > 64u || !handles) return GTA4_WAIT_FAILED;

    CPU *cur_cpu = gta4_tls_get_current_cpu();
    uint32_t self_tid = current_tid(cur_cpu);

    if (wait_all) {
        int r0 = try_acquire_all_handles(count, handles, self_tid);
        if (r0 == 1) return GTA4_WAIT_OBJECT_0;
        if (r0 < 0) {
            if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
            return GTA4_WAIT_FAILED;
        }
        if (timeout_ms == 0u) return GTA4_WAIT_TIMEOUT;

        multi_wait_ensure_cv_init();
        uint64_t start = (timeout_ms != 0xFFFFFFFFu) ? gta4_monotonic_ms() : 0ull;
        uint32_t out_res = GTA4_WAIT_TIMEOUT;
        uint32_t caller_va = safe_peek_ret_va_k32(cur_cpu);
        __atomic_add_fetch(&g_multi_waiters, 1u, __ATOMIC_SEQ_CST);
        wait_diag_enter(GTA4_WK_MULTI_ALL, handles[0], count, caller_va);
        for (;;) {
            if (gta4_win32_is_shutting_down()) {
                out_res = GTA4_WAIT_FAILED;
                break;
            }
            uint64_t seen_seq = __atomic_load_n(&g_multi_wait_seq, __ATOMIC_SEQ_CST);
            int r = try_acquire_all_handles(count, handles, self_tid);
            if (r == 1) { out_res = GTA4_WAIT_OBJECT_0; break; }
            if (r < 0)  { out_res = GTA4_WAIT_FAILED; break; }

            uint32_t slice_ms = 5u;
            if (timeout_ms != 0xFFFFFFFFu) {
                uint64_t elapsed = gta4_monotonic_ms() - start;
                if (elapsed >= (uint64_t)timeout_ms) {
                    out_res = GTA4_WAIT_TIMEOUT;
                    break;
                }
                uint64_t rem = (uint64_t)timeout_ms - elapsed;
                if (rem < (uint64_t)slice_ms) slice_ms = (uint32_t)rem;
            }
            struct timespec slice_dl;
            make_abs_timeout(&slice_dl, slice_ms);
            pthread_mutex_lock(&g_multi_wait_mtx);
            if (__atomic_load_n(&g_multi_wait_seq, __ATOMIC_ACQUIRE) == seen_seq &&
                !gta4_win32_is_shutting_down()) {
                (void)cond_timedwait_monotonic_abs(&g_multi_wait_cv, &g_multi_wait_mtx, &slice_dl);
            }
            pthread_mutex_unlock(&g_multi_wait_mtx);
        }
        wait_diag_exit();
        __atomic_sub_fetch(&g_multi_waiters, 1u, __ATOMIC_SEQ_CST);
        if (out_res == GTA4_WAIT_FAILED && gta4_win32_is_shutting_down()) {
            gta4_win32_maybe_unwind_worker();
        }
        return out_res;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        if (gta4_wait_handle(handles[i], 0u) == GTA4_WAIT_OBJECT_0) {
            return GTA4_WAIT_OBJECT_0 + i;
        }
    }
    if (timeout_ms == 0u) return GTA4_WAIT_TIMEOUT;

    multi_wait_ensure_cv_init();
    uint64_t start = (timeout_ms != 0xFFFFFFFFu) ? gta4_monotonic_ms() : 0ull;
    uint32_t out_res = GTA4_WAIT_TIMEOUT;
    uint32_t caller_va = safe_peek_ret_va_k32(cur_cpu);
    __atomic_add_fetch(&g_multi_waiters, 1u, __ATOMIC_SEQ_CST);
    wait_diag_enter(GTA4_WK_MULTI_ANY, handles[0], count, caller_va);
    for (;;) {
        if (gta4_win32_is_shutting_down()) {
            out_res = GTA4_WAIT_FAILED;
            break;
        }
        uint64_t seen_seq = __atomic_load_n(&g_multi_wait_seq, __ATOMIC_SEQ_CST);
        int found = 0;
        for (uint32_t i = 0u; i < count; ++i) {
            if (gta4_wait_handle(handles[i], 0u) == GTA4_WAIT_OBJECT_0) {
                out_res = GTA4_WAIT_OBJECT_0 + i;
                found = 1;
                break;
            }
        }
        if (found) break;
        uint32_t slice_ms = 5u;
        if (timeout_ms != 0xFFFFFFFFu) {
            uint64_t elapsed = gta4_monotonic_ms() - start;
            if (elapsed >= (uint64_t)timeout_ms) {
                out_res = GTA4_WAIT_TIMEOUT;
                break;
            }
            uint64_t rem = (uint64_t)timeout_ms - elapsed;
            if (rem < (uint64_t)slice_ms) slice_ms = (uint32_t)rem;
        }
        struct timespec slice_dl;
        make_abs_timeout(&slice_dl, slice_ms);
        pthread_mutex_lock(&g_multi_wait_mtx);
        if (__atomic_load_n(&g_multi_wait_seq, __ATOMIC_ACQUIRE) == seen_seq &&
            !gta4_win32_is_shutting_down()) {
            (void)cond_timedwait_monotonic_abs(&g_multi_wait_cv, &g_multi_wait_mtx, &slice_dl);
        }
        pthread_mutex_unlock(&g_multi_wait_mtx);
    }
    wait_diag_exit();
    __atomic_sub_fetch(&g_multi_waiters, 1u, __ATOMIC_SEQ_CST);
    if (out_res == GTA4_WAIT_FAILED && gta4_win32_is_shutting_down()) {
        gta4_win32_maybe_unwind_worker();
    }
    return out_res;
}

/* ============================================================================
 * Process Lifecycle APIs
 * ============================================================================ */
static void win32_handle_process_exit(uint32_t code) {
    __atomic_store_n(&g_exit_code, (int)code, __ATOMIC_RELAXED);
    if (g_tls_main_exit_jmpbuf != NULL) {
        __atomic_store_n(&g_shutting_down, 1, __ATOMIC_SEQ_CST);
        win32_wake_all_waiters();
        jmp_buf *jb = g_tls_main_exit_jmpbuf;
        g_tls_main_exit_jmpbuf = NULL;
        longjmp(*jb, 1);
    }
    if (__atomic_load_n(&g_has_main_exit_jmpbuf, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_shutting_down, 1, __ATOMIC_SEQ_CST);
        win32_wake_all_waiters();
        guest_thread_release_resources();
        if (g_tls_thread_obj) guest_thread_mark_exited(g_tls_thread_obj, code);
        pthread_exit(NULL);
    }
    fflush(stderr);
    fflush(stdout);
    gta4_pgo_flush_profile();
    _exit((int)code);
}

void gta4_win32_set_app_paused(int paused) {
    pause_ensure_cv_init();
    __atomic_store_n(&g_app_paused, paused ? 1 : 0, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&g_pause_lock);
    pthread_cond_broadcast(&g_pause_cv);
    pthread_mutex_unlock(&g_pause_lock);
}

int gta4_win32_is_app_paused(void) {
    return __atomic_load_n(&g_app_paused, __ATOMIC_ACQUIRE);
}

void gta4_win32_request_process_exit(int exit_code) {
    __atomic_store_n(&g_exit_code, exit_code, __ATOMIC_RELAXED);
    __atomic_store_n(&g_shutting_down, 1, __ATOMIC_SEQ_CST);
    gta4_win32_set_app_paused(0);
    win32_wake_all_waiters();
}

int gta4_win32_is_shutting_down(void) {
    return __atomic_load_n(&g_shutting_down, __ATOMIC_ACQUIRE);
}

void gta4_win32_set_main_exit_jmpbuf(void *jmpbuf_ptr, int valid) {
    if (valid && jmpbuf_ptr) {
        __atomic_store_n(&g_shutting_down, 0, __ATOMIC_SEQ_CST);
        g_tls_main_exit_jmpbuf = (jmp_buf *)jmpbuf_ptr;
        __atomic_store_n(&g_has_main_exit_jmpbuf, 1, __ATOMIC_RELEASE);
    } else {
        g_tls_main_exit_jmpbuf = NULL;
        __atomic_store_n(&g_has_main_exit_jmpbuf, 0, __ATOMIC_RELEASE);
    }
}

static void async_io_shutdown(void);

void gta4_win32_shutdown(void) {
    __atomic_store_n(&g_shutting_down, 1, __ATOMIC_SEQ_CST);
    gta4_win32_set_app_paused(0);
    async_io_shutdown();
    g_tls_main_exit_jmpbuf = NULL;
    __atomic_store_n(&g_has_main_exit_jmpbuf, 0, __ATOMIC_RELEASE);
    win32_wake_all_waiters();

    uint32_t grace_ms = 3000u;
    const char *grace_env = getenv("GTA4_SHUTDOWN_GRACE_MS");
    if (grace_env && grace_env[0]) {
        char *endp = NULL;
        unsigned long parsed = strtoul(grace_env, &endp, 10);
        if (endp != grace_env && parsed <= 600000ul) {
            grace_ms = (uint32_t)parsed;
        }
    }

    active_threads_ensure_cv_init();
    struct timespec deadline;
    make_abs_timeout(&deadline, grace_ms);
    pthread_mutex_lock(&g_active_threads_lock);
    while (g_active_guest_threads > 0u) {
        if (cond_timedwait_monotonic_abs(&g_active_threads_cv, &g_active_threads_lock, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    uint32_t remaining = g_active_guest_threads;
    pthread_mutex_unlock(&g_active_threads_lock);

    if (remaining > 0u) {
        fprintf(stderr,
                "[win32/shutdown] WARNING: %u guest thread(s) still active after %u ms grace; "
                "keeping g_shutting_down=1 and detaching zombie threads (0 destructive teardown)\n",
                remaining, grace_ms);
        gta4_win32_dump_thread_waits(0u, grace_ms / 1000u);

        pthread_mutex_lock(&g_htbl_lock);
        for (uint32_t i = 1u; i < GTA4_MAX_HANDLES; ++i) {
            if (!g_htbl[i].in_use || g_htbl[i].kind != HOBJ_THREAD) continue;
            if (!g_htbl[i].u.thread.cleanup_ready) {
                fprintf(stderr,
                        "[win32/shutdown] zombie guest thread: tid=%u ktid=%d start_va=0x%08X "
                        "real_start_va=0x%08X role=%d prio=%d\n",
                        g_htbl[i].u.thread.tid,
                        (int)g_htbl[i].u.thread.ktid,
                        g_htbl[i].u.thread.start_va,
                        g_htbl[i].u.thread.real_start_va,
                        g_htbl[i].u.thread.dedicated_role,
                        g_htbl[i].u.thread.priority);
                g_htbl[i].closed = 1;
                __atomic_or_fetch(&g_htbl[i].state_ref, KOBJ_STATE_CLOSING, __ATOMIC_ACQ_REL);
            }
        }
        pthread_mutex_unlock(&g_htbl_lock);
        fflush(stderr);
        win32_wake_all_waiters();
        return;
    }

    if (remaining == 0u) {
        for (;;) {
            pending_file_close_t fc;
            fc.valid = 0;
            int any_left = 0;
            pthread_mutex_lock(&g_htbl_lock);
            for (uint32_t i = 1u; i < GTA4_MAX_HANDLES; ++i) {
                if (!g_htbl[i].in_use) continue;
                any_left = 1;
                kobj_detach_locked(&g_htbl[i], &fc);
                if (fc.valid) break;
            }
            if (!fc.valid && !any_left) {
                memset(g_htbl, 0, sizeof(g_htbl));
                g_htbl_roving = 1u;
            }
            pthread_mutex_unlock(&g_htbl_lock);
            if (fc.valid) {
                file_finalize_before_close(&fc);
                continue;
            }
            break;
        }

        pthread_mutex_lock(&g_cs_lock);
        for (uint32_t i = 0; i < GTA4_MAX_CS; ++i) {
            if (g_cs_tbl[i].sync_inited) {
                pthread_mutex_destroy(&g_cs_tbl[i].lock);
                pthread_cond_destroy(&g_cs_tbl[i].cv);
            }
        }
        memset(g_cs_tbl, 0, sizeof(g_cs_tbl));
        g_cs_roving = 0u;
        g_cs_hwm = 0u;
        g_cs_overflow_logs = 0u;
        pthread_mutex_unlock(&g_cs_lock);

        pthread_mutex_lock(&g_valloc_lock);
        if (g_vallocs) {
            free(g_vallocs);
            g_vallocs = NULL;
        }
        g_vallocs_cap = 0;
        pthread_mutex_unlock(&g_valloc_lock);

        pthread_mutex_lock(&g_mapview_lock);
        for (int i = 0; i < GTA4_MAX_MAP_VIEWS; ++i) {
            if (g_mapviews[i].used && g_mapviews[i].fd >= 0) close(g_mapviews[i].fd);
        }
        memset(g_mapviews, 0, sizeof(g_mapviews));
        pthread_mutex_unlock(&g_mapview_lock);

        pthread_mutex_lock(&g_mod_lock);
        g_mod_count = g_mod_base_count;
        pthread_mutex_unlock(&g_mod_lock);

        gta4_vfs_clear_virtual_files();
        invalidate_dir_cache();
        gta4_win32_invalidate_path_cache();
        g_cmdline_a_va        = 0u;
        g_cmdline_w_va        = 0u;
        g_env_w_va            = 0u;
        g_std_handles[0]      = 0xFFFFFF01u;
        g_std_handles[1]      = 0xFFFFFF02u;
        g_std_handles[2]      = 0xFFFFFF03u;
        g_next_tid            = 2000u;
        g_tls_last_error      = 0u;
        g_tls_tid             = 0u;
        g_tls_thread_priority = 0;
        g_tls_tib_va          = 0u;
        g_tls_stack_bottom    = 0u;
        g_tls_stack_size      = 0u;
        g_tls_thread_obj      = NULL;

        gta4_user32_reset();
        gta4_misc_win32_reset();
        gta4_crypt_ws2_reset();
        gta4_offline_trilogy_reset();

        __atomic_store_n(&g_exit_code, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_shutting_down, 0, __ATOMIC_SEQ_CST);
    }
}

/* ============================================================================
 * KERNEL32.dll Process / Module / Environment / Diagnostics
 * ============================================================================ */
static void k32_GetVersionExA(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) {
        uint32_t sz = rd32(va);
        if (sz >= 148u) {
            wr32(va + 4u, 6u);
            wr32(va + 8u, 1u);
            wr32(va + 12u, 7601u);
            wr32(va + 16u, 2u);
            wr8(va + 20u, 0u);
        }
    }
    GTA4_RET_STDCALL(c, 1, 1);
}

static void k32_GetSystemInfo(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) {
        long nproc = sysconf(_SC_NPROCESSORS_ONLN);
        uint32_t num_cpus = (nproc > 0) ? (uint32_t)nproc : 8u;
        if (num_cpus > 8u) num_cpus = 8u;
        uint32_t proc_mask = (1u << num_cpus) - 1u;

        memset(GTA4_PTR(va), 0, 36);
        wr16(va + 0u,  0u);          /* PROCESSOR_ARCHITECTURE_INTEL */
        wr32(va + 4u,  4096u);       /* dwPageSize */
        wr32(va + 8u,  0x00010000u); /* lpMinimumApplicationAddress */
        wr32(va + 12u, 0xFFFEFFFFu); /* lpMaximumApplicationAddress (LAA 4 GiB) */
        wr32(va + 16u, proc_mask);
        wr32(va + 20u, num_cpus);
        wr32(va + 24u, 586u);
        wr32(va + 28u, 65536u);      /* dwAllocationGranularity */
        wr16(va + 32u, 6u);
        wr16(va + 34u, 0u);
    }
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void build_effective_cmdline(char *cmd, size_t cap) {
    if (g_cmdline_override[0]) {
        snprintf(cmd, cap, "%s", g_cmdline_override);
    } else {
        const char *ep_flag = "";
        gta4_episode_t ep = gta4_trilogy_get_episode();
        if (ep == GTA4_EPISODE_TLAD) ep_flag = " --episode=tlad";
        else if (ep == GTA4_EPISODE_TBOGT) ep_flag = " --episode=tbogt";
        snprintf(cmd, cap,
                 "\"%s\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 -width 1920 -height 1080 -refreshrate 60 -windowed%s",
                 g_exe_win, ep_flag);
    }
}

static void k32_GetCommandLineA(CPU *c) {
    if (!g_cmdline_a_va) {
        char cmd[2400];
        build_effective_cmdline(cmd, sizeof(cmd));
        g_cmdline_a_va = gta4_guest_strdup(cmd);
    }
    GTA4_RET_STDCALL(c, 0, g_cmdline_a_va);
}

static void k32_GetCommandLineW(CPU *c) {
    if (!g_cmdline_w_va) {
        char cmd[2400];
        build_effective_cmdline(cmd, sizeof(cmd));
        size_t max_chars = strlen(cmd) + 2u;
        g_cmdline_w_va = gta4_heap_alloc((uint32_t)(max_chars * 2u), 1);
        if (g_cmdline_w_va) {
            (void)gta4_write_wstr_from_utf8(g_cmdline_w_va, max_chars, cmd);
        }
    }
    GTA4_RET_STDCALL(c, 0, g_cmdline_w_va);
}

static void k32_GetStartupInfoW(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) {
        memset(GTA4_PTR(va), 0, 68);
        wr32(va + 0u, 68u);
    }
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_GetEnvironmentStringsW(CPU *c) {
    if (!g_env_w_va) {
        const char *env_str = "PATH=C:\\Windows\\System32";
        size_t len = strlen(env_str);
        g_env_w_va = gta4_heap_alloc((uint32_t)((len + 3u) * 2u), 1);
        if (g_env_w_va) {
            gta4_write_wstr_from_utf8(g_env_w_va, len + 1u, env_str);
            wr16(g_env_w_va + (uint32_t)((len + 1u) * 2u), 0u);
        }
    }
    GTA4_RET_STDCALL(c, 0, g_env_w_va);
}

static void k32_FreeEnvironmentStringsW(CPU *c) { GTA4_RET_STDCALL(c, 1, 1); }

static void k32_SetEnvironmentVariableA(CPU *c) {
    char name[256], val[512];
    gta4_read_cstr(GTA4_ARG(c, 0), name, sizeof(name));
    uint32_t val_va = GTA4_ARG(c, 1);
    if (name[0]) {
        if (val_va) {
            gta4_read_cstr(val_va, val, sizeof(val));
            setenv(name, val, 1);
        } else {
            unsetenv(name);
        }
    }
    GTA4_RET_STDCALL(c, 2, 1);
}

static void k32_ExpandEnvironmentStringsA(CPU *c) {
    char src[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), src, sizeof(src));
    uint32_t dst_va = GTA4_ARG(c, 1);
    uint32_t sz     = GTA4_ARG(c, 2);

    char out[1024];
    size_t oi = 0u;
    for (size_t i = 0u; src[i] && oi + 1u < sizeof(out); ) {
        if (src[i] == '%') {
            const char *end = strchr(src + i + 1u, '%');
            if (end && (size_t)(end - (src + i + 1u)) < 64u) {
                char var[64];
                size_t vlen = (size_t)(end - (src + i + 1u));
                memcpy(var, src + i + 1u, vlen);
                var[vlen] = '\0';
                const char *rep = NULL;
                if (strcasecmp(var, "LOCALAPPDATA") == 0 || strcasecmp(var, "APPDATA") == 0 ||
                    strcasecmp(var, "USERPROFILE") == 0) {
                    rep = "C:\\Users\\Y700\\AppData\\Local";
                } else if (strcasecmp(var, "TEMP") == 0 || strcasecmp(var, "TMP") == 0) {
                    rep = "C:\\Windows\\Temp";
                } else if (strcasecmp(var, "WINDIR") == 0 || strcasecmp(var, "SYSTEMROOT") == 0) {
                    rep = "C:\\Windows";
                } else if (strcasecmp(var, "ProgramFiles") == 0) {
                    rep = "C:\\Program Files";
                } else {
                    rep = getenv(var);
                }
                if (rep) {
                    size_t rlen = strlen(rep);
                    if (oi + rlen < sizeof(out)) {
                        memcpy(out + oi, rep, rlen);
                        oi += rlen;
                    }
                    i = (size_t)(end - src) + 1u;
                    continue;
                }
            }
        }
        out[oi++] = src[i++];
    }
    out[oi] = '\0';
    size_t need = oi + 1u;
    if (dst_va && sz >= need) {
        memcpy(GTA4_PTR(dst_va), out, need);
    }
    GTA4_RET_STDCALL(c, 3, (uint32_t)need);
}

static void k32_GetModuleHandleA(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    if (!name_va) {
        GTA4_RET_STDCALL(c, 1, GTA4_IMAGE_BASE);
        return;
    }
    char name[256];
    gta4_read_cstr(name_va, name, sizeof(name));
    uint32_t h = mod_find_or_add(name, 0, 0u);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    GTA4_RET_STDCALL(c, 1, h);
}

static void k32_GetModuleHandleW(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    if (!name_va) {
        GTA4_RET_STDCALL(c, 1, GTA4_IMAGE_BASE);
        return;
    }
    char name[256];
    gta4_read_wstr_utf8(name_va, name, sizeof(name));
    uint32_t h = mod_find_or_add(name, 0, 0u);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    GTA4_RET_STDCALL(c, 1, h);
}

static void k32_GetModuleHandleExW(CPU *c) {
    uint32_t flags   = GTA4_ARG(c, 0);
    uint32_t name_va = GTA4_ARG(c, 1);
    uint32_t ph_va   = GTA4_ARG(c, 2);
    uint32_t h = 0u;
    if (!name_va || (flags & 0x04u)) { /* GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS */
        h = GTA4_IMAGE_BASE;
    } else {
        char name[256];
        gta4_read_wstr_utf8(name_va, name, sizeof(name));
        h = mod_find_or_add(name, 0, 0u);
    }
    if (ph_va) wr32(ph_va, h);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    GTA4_RET_STDCALL(c, 3, h ? 1u : 0u);
}

static void k32_GetModuleFileNameA(CPU *c) {
    uint32_t hmod = GTA4_ARG(c, 0);
    uint32_t buf  = GTA4_ARG(c, 1);
    uint32_t sz   = GTA4_ARG(c, 2);
    const char *mname = (!hmod || hmod == GTA4_IMAGE_BASE) ? g_exe_win : mod_name_from_handle(hmod);
    const char *src = mname ? mname : g_exe_win;
    size_t len = strlen(src);
    if (buf && sz > 0u) {
        size_t n = len < (sz - 1u) ? len : (sz - 1u);
        memcpy(GTA4_PTR(buf), src, n);
        wr8(buf + (uint32_t)n, 0u);
        GTA4_RET_STDCALL(c, 3, (uint32_t)n);
        return;
    }
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void k32_GetModuleFileNameW(CPU *c) {
    uint32_t hmod = GTA4_ARG(c, 0);
    uint32_t buf  = GTA4_ARG(c, 1);
    uint32_t sz   = GTA4_ARG(c, 2);
    const char *mname = (!hmod || hmod == GTA4_IMAGE_BASE) ? g_exe_win : mod_name_from_handle(hmod);
    const char *src = mname ? mname : g_exe_win;
    size_t n = gta4_write_wstr_from_utf8(buf, sz, src);
    GTA4_RET_STDCALL(c, 3, (uint32_t)n);
}

static void k32_LoadLibraryA(CPU *c) {
    char name[256];
    gta4_read_cstr(GTA4_ARG(c, 0), name, sizeof(name));
    uint32_t caller_va = c->esp ? rd32(c->esp) : 0u;
    uint32_t h = mod_find_or_add(name, 1, caller_va);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] LoadLibraryA('%s') -> 0x%08X\n", name, h);
    GTA4_RET_STDCALL(c, 1, h);
}

static void k32_LoadLibraryW(CPU *c) {
    char name[256];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), name, sizeof(name));
    uint32_t caller_va = c->esp ? rd32(c->esp) : 0u;
    uint32_t h = mod_find_or_add(name, 1, caller_va);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] LoadLibraryW('%s') -> 0x%08X\n", name, h);
    GTA4_RET_STDCALL(c, 1, h);
}

static void k32_LoadLibraryExW(CPU *c) {
    char name[256];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), name, sizeof(name));
    uint32_t caller_va = c->esp ? rd32(c->esp) : 0u;
    uint32_t h = mod_find_or_add(name, 1, caller_va);
    if (!h) gta4_set_last_error(c, GTA4_ERROR_MOD_NOT_FOUND);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] LoadLibraryExW('%s') -> 0x%08X\n", name, h);
    GTA4_RET_STDCALL(c, 3, h);
}

static void k32_FreeLibrary(CPU *c) { GTA4_RET_STDCALL(c, 1, 1); }

static void k32_GetProcAddress(CPU *c) {
    uint32_t hmod    = GTA4_ARG(c, 0);
    uint32_t name_va = GTA4_ARG(c, 1);
    if (name_va == 0u) {
        gta4_set_last_error(c, GTA4_ERROR_PROC_NOT_FOUND);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    char name[192];
    if (name_va < 0x10000u) {
        snprintf(name, sizeof(name), "Ordinal_%u", name_va & 0xFFFFu);
    } else {
        gta4_read_cstr(name_va, name, sizeof(name));
    }
    const char *dll = mod_name_from_handle(hmod);
    uint32_t va = gta4_lookup_proc_address(dll, name);
    if (!va && dll != NULL) {
        va = gta4_lookup_proc_address(NULL, name);
    }
    if (!va) {
        fprintf(stderr, "[win32/HLE] GetProcAddress(mod=0x%08X '%s', '%s') -> NULL\n",
                hmod, dll ? dll : "<unknown>", name);
        gta4_set_last_error(c, GTA4_ERROR_PROC_NOT_FOUND);
    }
    GTA4_RET_STDCALL(c, 2, va);
}

static void k32_ExitProcess(CPU *c)        { win32_handle_process_exit(GTA4_ARG(c, 0)); }
static void k32_TerminateProcess(CPU *c)   { win32_handle_process_exit(GTA4_ARG(c, 1)); }
static void k32_GetCurrentProcess(CPU *c)  { GTA4_RET_STDCALL(c, 0, 0xFFFFFFFFu); }
static void k32_GetCurrentProcessId(CPU *c){ GTA4_RET_STDCALL(c, 0, (uint32_t)getpid()); }
static void k32_GetCurrentThread(CPU *c)   { GTA4_RET_STDCALL(c, 0, 0xFFFFFFFEu); }
static void k32_GetCurrentThreadId(CPU *c) { GTA4_RET_STDCALL(c, 0, current_tid(c)); }
static void k32_GetLastError(CPU *c)       { GTA4_RET_STDCALL(c, 0, gta4_get_last_error(c)); }
static void k32_SetLastError(CPU *c)       { gta4_set_last_error(c, GTA4_ARG(c, 0)); GTA4_RET_STDCALL_VOID(c, 1); }
static void k32_IsDebuggerPresent(CPU *c)  { GTA4_RET_STDCALL(c, 0, 0); }

static void k32_OpenProcess(CPU *c) {
    uint32_t pid = GTA4_ARG(c, 2);
    if (pid == (uint32_t)getpid()) {
        GTA4_RET_STDCALL(c, 3, 0xFFFFFFFFu);
        return;
    }
    gta4_set_last_error(c, GTA4_ERROR_ACCESS_DENIED);
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void k32_GetProcessId(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, (uint32_t)getpid());
}

static void k32_CreateProcessA(CPU *c) {
    uint32_t pi_va = GTA4_ARG(c, 9);
    if (pi_va) memset(GTA4_PTR(pi_va), 0, 16);
    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    GTA4_RET_STDCALL(c, 10, 0); /* Offline stub: do not spawn external Windows executables */
}

static void k32_IsProcessorFeaturePresent(CPU *c) {
    uint32_t feat = GTA4_ARG(c, 0);
    uint32_t ok = (feat == 3u || feat == 4u || feat == 6u || feat == 8u ||
                   feat == 9u || feat == 10u || feat == 12u || feat == 13u || feat == 17u) ? 1u : 0u;
    GTA4_RET_STDCALL(c, 1, ok);
}

static void k32_EncodePointer(CPU *c) { GTA4_RET_STDCALL(c, 1, GTA4_ARG(c, 0) ^ 0x5A3C96A5u); }
static void k32_DecodePointer(CPU *c) { GTA4_RET_STDCALL(c, 1, GTA4_ARG(c, 0) ^ 0x5A3C96A5u); }

static void k32_OutputDebugStringW(CPU *c) {
    char msg[512];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), msg, sizeof(msg));
    fprintf(stderr, "[OutputDebugStringW] %s\n", msg);
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_FormatMessageA(CPU *c) {
    uint32_t flags  = GTA4_ARG(c, 0);
    uint32_t msg_id = GTA4_ARG(c, 2);
    uint32_t buf_va = GTA4_ARG(c, 4);
    uint32_t nsize  = GTA4_ARG(c, 5);
    char msg[128];
    int n = snprintf(msg, sizeof(msg), "Win32 error %u (0x%08X)", msg_id, msg_id);
    size_t slen = (n > 0) ? (size_t)n : 0u;
    if (!buf_va) {
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    if (flags & 0x0100u) { /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        uint32_t alloc_va = gta4_heap_alloc((uint32_t)(slen + 1u), 1);
        if (!alloc_va) {
            GTA4_RET_STDCALL(c, 7, 0u);
            return;
        }
        memcpy(GTA4_PTR(alloc_va), msg, slen + 1u);
        wr32(buf_va, alloc_va);
        GTA4_RET_STDCALL(c, 7, (uint32_t)slen);
        return;
    }
    if (nsize == 0u) {
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    size_t copy_n = (slen < (size_t)(nsize - 1u)) ? slen : (size_t)(nsize - 1u);
    memcpy(GTA4_PTR(buf_va), msg, copy_n);
    wr8(buf_va + (uint32_t)copy_n, 0u);
    GTA4_RET_STDCALL(c, 7, (uint32_t)copy_n);
}

static void k32_GetSystemDirectoryA(CPU *c) {
    uint32_t buf = GTA4_ARG(c, 0);
    uint32_t sz  = GTA4_ARG(c, 1);
    static const char kSysDir[] = "C:\\Windows\\system32";
    size_t len = sizeof(kSysDir) - 1u;
    if (buf && sz > len) {
        memcpy(GTA4_PTR(buf), kSysDir, len + 1u);
        GTA4_RET_STDCALL(c, 2, (uint32_t)len);
        return;
    }
    GTA4_RET_STDCALL(c, 2, (uint32_t)(len + 1u));
}

static void k32_GetWindowsDirectoryA(CPU *c) {
    uint32_t buf = GTA4_ARG(c, 0);
    uint32_t sz  = GTA4_ARG(c, 1);
    static const char kWinDir[] = "C:\\Windows";
    size_t len = sizeof(kWinDir) - 1u;
    if (buf && sz > len) {
        memcpy(GTA4_PTR(buf), kWinDir, len + 1u);
        GTA4_RET_STDCALL(c, 2, (uint32_t)len);
        return;
    }
    GTA4_RET_STDCALL(c, 2, (uint32_t)(len + 1u));
}

/* ============================================================================
 * Exceptions & SafeSEH Bridge
 * ============================================================================ */
static void k32_SetUnhandledExceptionFilter(CPU *c) {
    uint32_t prev = gta4_seh_get_unhandled_filter();
    gta4_seh_set_unhandled_filter(GTA4_ARG(c, 0));
    GTA4_RET_STDCALL(c, 1, prev);
}

static void k32_UnhandledExceptionFilter(CPU *c) {
    GTA4_RET_STDCALL(c, 1, 0u); /* EXCEPTION_CONTINUE_SEARCH */
}

static void k32_RaiseException(CPU *c) {
    uint32_t code    = GTA4_ARG(c, 0);
    uint32_t flags   = GTA4_ARG(c, 1);
    uint32_t nargs   = GTA4_ARG(c, 2);
    uint32_t args_va = GTA4_ARG(c, 3);
    if (code == 0x406D1388u) { /* MS_VC_EXCEPTION SetThreadName */
        int info_prot = 0;
        if (nargs >= 3u && args_va >= 0x10000u &&
            gta4_mem_query(args_va, NULL, NULL, &info_prot) == 1 &&
            (info_prot & GTA4_PROT_READ) != 0) {
            uint32_t dw_type = rd32(args_va + 0u);
            uint32_t name_va = rd32(args_va + 4u);
            uint32_t th_tid  = rd32(args_va + 8u);
            int name_prot = 0;
            if (dw_type == 0x1000u && name_va >= 0x10000u &&
                gta4_mem_query(name_va, NULL, NULL, &name_prot) == 1 &&
                (name_prot & GTA4_PROT_READ) != 0) {
                char tname[64];
                size_t len = 0u;
                while (len < sizeof(tname) - 1u) {
                    uint8_t ch = rd8(name_va + (uint32_t)len);
                    if (ch == 0u) break;
                    tname[len++] = (char)ch;
                }
                tname[len] = '\0';
                if (len > 0u) {
                    int is_util = thread_name_is_utility(tname);
                    int is_prot = thread_name_is_protected(tname);
                    uint32_t self_tid = current_tid(c);
                    if (th_tid == 0xFFFFFFFFu || th_tid == 0u || th_tid == self_tid) {
#ifdef __APPLE__
                        (void)pthread_setname_np(tname);
#endif
                        kobj_t *self_obj = g_tls_thread_obj;
                        int cur_prot = is_prot || is_current_thread_protected();
                        if (self_obj && self_obj->kind == HOBJ_THREAD) {
                            pthread_mutex_lock(&self_obj->u.thread.mtx);
                            if (cur_prot) {
                                self_obj->u.thread.is_protected_thread = 1;
                                self_obj->u.thread.is_utility_named = 0;
                                if (self_obj->u.thread.desired_prio < 2) {
                                    self_obj->u.thread.desired_prio = 2;
                                    self_obj->u.thread.priority = 2;
                                }
                            } else if (is_util) {
                                self_obj->u.thread.is_utility_named = 1;
                                self_obj->u.thread.desired_prio = -2;
                                self_obj->u.thread.priority = -2;
                            }
                            int eff_prio = self_obj->u.thread.desired_prio;
                            __atomic_store_n(&self_obj->u.thread.qos_pending, 0, __ATOMIC_RELEASE);
                            pthread_mutex_unlock(&self_obj->u.thread.mtx);
                            g_tls_thread_priority = eff_prio;
                            if (cur_prot) {
                                apply_win32_thread_priority(0, eff_prio < 2 ? 2 : eff_prio);
                            } else if (is_util) {
                                (void)gta4_sched_pin_role(GTA4_THREAD_STREAMER);
                            } else {
                                apply_win32_thread_priority(0, eff_prio);
                            }
                        } else if (cur_prot) {
                            apply_win32_thread_priority(0, 2);
                        } else if (is_util) {
                            (void)gta4_sched_pin_role(GTA4_THREAD_STREAMER);
                        }
                    } else {
                        kobj_t *target = NULL;
                        pthread_mutex_lock(&g_htbl_lock);
                        for (uint32_t i = 1u; i < GTA4_MAX_HANDLES; ++i) {
                            if (g_htbl[i].in_use && !g_htbl[i].closed &&
                                g_htbl[i].kind == HOBJ_THREAD &&
                                g_htbl[i].u.thread.tid == th_tid) {
                                target = htbl_acquire(GTA4_HANDLE_BASE + i);
                                break;
                            }
                        }
                        pthread_mutex_unlock(&g_htbl_lock);
                        if (target) {
                            pthread_mutex_lock(&target->u.thread.mtx);
                            if (is_prot || is_thread_obj_protected_locked(target)) {
                                target->u.thread.is_protected_thread = 1;
                                target->u.thread.is_utility_named = 0;
                                if (target->u.thread.desired_prio < 2) {
                                    target->u.thread.desired_prio = 2;
                                    target->u.thread.priority = 2;
                                }
                            } else if (is_util) {
                                target->u.thread.is_utility_named = 1;
                                target->u.thread.desired_prio = -2;
                                target->u.thread.priority = -2;
                            }
                            __atomic_store_n(&target->u.thread.qos_pending, 1, __ATOMIC_RELEASE);
                            pthread_mutex_unlock(&target->u.thread.mtx);
                            htbl_release(target);
                        }
                    }
                }
            }
        }
        flush_self_qos_if_pending();
        GTA4_RET_STDCALL_VOID(c, 4);
        return;
    }
    uint32_t args_local[15];
    if (nargs > 15u) nargs = 15u;
    if (args_va >= 0x10000u && nargs > 0u) {
        for (uint32_t i = 0u; i < nargs; ++i) args_local[i] = rd32(args_va + i * 4u);
    }
    int handled = gta4_seh_raise_exception(c, code, flags, nargs, (nargs > 0u && args_va >= 0x10000u) ? args_local : NULL);
    if (handled != 0 && ((flags & 1u) != 0u || code == 0xE06D7363u)) {
        gta4_dump_cpu(c, "Unhandled RaiseException", code);
    }
    GTA4_RET_STDCALL_VOID(c, 4);
}

static void k32_RtlUnwind(CPU *c) {
    gta4_seh_rtl_unwind(c, GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3));
    GTA4_RET_STDCALL_VOID(c, 4);
}

/* ============================================================================
 * Heap, Local/Global, VirtualAlloc (>=64KiB -> 768 MiB Pool), File Mapping
 * ============================================================================ */
static void k32_GetProcessHeap(CPU *c) { GTA4_RET_STDCALL(c, 0, g_process_heap); }
static void k32_HeapSetInformation(CPU *c) { GTA4_RET_STDCALL(c, 4, 1); }

static void k32_HeapAlloc(CPU *c) {
    uint32_t flags = GTA4_ARG(c, 1);
    uint32_t bytes = GTA4_ARG(c, 2);
    uint32_t ptr   = gta4_heap_alloc(bytes, (flags & 0x08u) != 0u);
    if (!ptr) gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
    GTA4_RET_STDCALL(c, 3, ptr);
}

static void k32_HeapReAlloc(CPU *c) {
    uint32_t flags = GTA4_ARG(c, 1);
    uint32_t ptr   = GTA4_ARG(c, 2);
    uint32_t bytes = GTA4_ARG(c, 3);
    uint32_t nptr  = gta4_heap_realloc(ptr, bytes, (flags & 0x08u) != 0u);
    if (!nptr) gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
    GTA4_RET_STDCALL(c, 4, nptr);
}

static void k32_HeapFree(CPU *c) {
    uint32_t ptr = GTA4_ARG(c, 2);
    GTA4_RET_STDCALL(c, 3, ptr ? (uint32_t)gta4_heap_free(ptr) : 1u);
}

static void k32_HeapSize(CPU *c) {
    GTA4_RET_STDCALL(c, 3, gta4_heap_size(GTA4_ARG(c, 2)));
}

static void k32_GlobalAlloc(CPU *c) {
    uint32_t flags = GTA4_ARG(c, 0);
    uint32_t bytes = GTA4_ARG(c, 1);
    GTA4_RET_STDCALL(c, 2, gta4_heap_alloc(bytes, (flags & 0x40u) != 0u));
}

static void k32_GlobalFree(CPU *c) {
    uint32_t ptr = GTA4_ARG(c, 0);
    if (ptr) (void)gta4_heap_free(ptr);
    GTA4_RET_STDCALL(c, 1, 0u);
}

static void k32_LocalAlloc(CPU *c) {
    uint32_t flags = GTA4_ARG(c, 0);
    uint32_t bytes = GTA4_ARG(c, 1);
    uint32_t ptr   = gta4_heap_alloc(bytes, (flags & 0x40u) != 0u);
    if (!ptr) gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
    GTA4_RET_STDCALL(c, 2, ptr);
}

static void k32_LocalFree(CPU *c) {
    uint32_t ptr = GTA4_ARG(c, 0);
    if (ptr) (void)gta4_heap_free(ptr);
    GTA4_RET_STDCALL(c, 1, 0u); /* LocalFree returns NULL on success */
}

static void k32_VirtualAlloc(CPU *c) {
    uint32_t lp_addr = GTA4_ARG(c, 0);
    uint32_t dw_size = GTA4_ARG(c, 1);
    uint32_t fl_type = GTA4_ARG(c, 2);
    uint32_t fl_prot = GTA4_ARG(c, 3);

    if (dw_size == 0u) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 4, 0u);
        return;
    }

    uint32_t page_sz = (dw_size + 4095u) & ~4095u;
    if (lp_addr != 0u) {
        uint32_t aligned_in = lp_addr & ~4095u;
        pthread_mutex_lock(&g_valloc_lock);
        for (int i = 0; i < g_vallocs_cap; ++i) {
            if (g_vallocs[i].used &&
                aligned_in >= g_vallocs[i].base_va &&
                aligned_in < g_vallocs[i].base_va + g_vallocs[i].req_size) {
                g_vallocs[i].committed = 1;
                g_vallocs[i].protect   = fl_prot;
                pthread_mutex_unlock(&g_valloc_lock);
                gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
                GTA4_RET_STDCALL(c, 4, aligned_in);
                return;
            }
        }
        pthread_mutex_unlock(&g_valloc_lock);

        if (aligned_in >= GTA4_HEAP_BASE && aligned_in + page_sz <= GTA4_STREAM_POOL_END) {
            gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
            GTA4_RET_STDCALL(c, 4, aligned_in);
            return;
        }
    }

    /* Route >= 64 KiB streaming buffers to isolated 768 MiB pool (0xC0000000..0xEFFFFFFF) */
    int use_stream = (dw_size >= 65536u);
    uint32_t raw_va = 0u;
    if (use_stream) {
        raw_va = gta4_stream_alloc(page_sz + 4096u, 1);
        if (!raw_va) {
            use_stream = 0;
            raw_va = gta4_heap_alloc(page_sz + 4096u, 1);
        }
    } else {
        raw_va = gta4_heap_alloc(page_sz + 4096u, 1);
    }

    if (!raw_va) {
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        GTA4_RET_STDCALL(c, 4, 0u);
        return;
    }

    uint32_t aligned_va = (raw_va + 4095u) & ~4095u;
    pthread_mutex_lock(&g_valloc_lock);
    int slot = -1;
    if (ensure_valloc_capacity_locked(GTA4_INIT_VALLOCS)) {
        for (int i = 0; i < g_vallocs_cap; ++i) {
            if (!g_vallocs[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            int old_cap = g_vallocs_cap;
            if (ensure_valloc_capacity_locked(old_cap + 1)) {
                slot = old_cap;
            }
        }
    }
    if (slot >= 0) {
        g_vallocs[slot].used      = 1;
        g_vallocs[slot].base_va   = aligned_va;
        g_vallocs[slot].raw_va    = raw_va;
        g_vallocs[slot].req_size  = page_sz;
        g_vallocs[slot].protect   = fl_prot;
        g_vallocs[slot].is_stream = use_stream;
        g_vallocs[slot].committed = (fl_type & 0x1000u) ? 1 : 0; /* MEM_COMMIT */
    }
    pthread_mutex_unlock(&g_valloc_lock);

    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 4, aligned_va);
}

static void k32_VirtualFree(CPU *c) {
    uint32_t lp_addr   = GTA4_ARG(c, 0);
    uint32_t dw_size   = GTA4_ARG(c, 1);
    uint32_t free_type = GTA4_ARG(c, 2);
    (void)dw_size;

    if (!lp_addr) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }

    uint32_t raw_va = 0u;
    int is_stream = 0;
    int found = 0;

    pthread_mutex_lock(&g_valloc_lock);
    for (int i = 0; i < g_vallocs_cap; ++i) {
        if (g_vallocs[i].used && g_vallocs[i].base_va == lp_addr) {
            found = 1;
            if (free_type & 0x8000u) { /* MEM_RELEASE */
                raw_va    = g_vallocs[i].raw_va;
                is_stream = g_vallocs[i].is_stream;
                g_vallocs[i].used = 0;
            } else if (free_type & 0x4000u) { /* MEM_DECOMMIT */
                g_vallocs[i].committed = 0;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_valloc_lock);

    if (found && raw_va != 0u) {
        if (is_stream) (void)gta4_stream_free(raw_va);
        else           (void)gta4_heap_free(raw_va);
    } else if (!found && (free_type & 0x8000u)) {
        if (lp_addr >= GTA4_STREAM_POOL_BASE && lp_addr < GTA4_STREAM_POOL_END) {
            (void)gta4_stream_free(lp_addr);
        } else if (lp_addr >= GTA4_HEAP_BASE && lp_addr < GTA4_HEAP_END) {
            (void)gta4_heap_free(lp_addr);
        }
    }
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 3, 1u);
}

static void k32_VirtualQuery(CPU *c) {
    uint32_t lp_addr = GTA4_ARG(c, 0);
    uint32_t buf_va  = GTA4_ARG(c, 1);
    uint32_t len     = GTA4_ARG(c, 2);

    if (!buf_va || len < 28u) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }

    uint32_t alloc_base = lp_addr & ~4095u;
    uint32_t reg_size   = 4096u;
    uint32_t state      = 0x10000u; /* MEM_FREE */
    uint32_t prot       = 0x01u;    /* PAGE_NOACCESS */
    uint32_t type       = 0u;

    int found = 0;
    pthread_mutex_lock(&g_valloc_lock);
    for (int i = 0; i < g_vallocs_cap; ++i) {
        if (g_vallocs[i].used &&
            lp_addr >= g_vallocs[i].base_va &&
            lp_addr < g_vallocs[i].base_va + g_vallocs[i].req_size) {
            alloc_base = g_vallocs[i].base_va;
            reg_size   = g_vallocs[i].req_size - (alloc_base - g_vallocs[i].base_va);
            state      = g_vallocs[i].committed ? 0x1000u : 0x2000u;
            prot       = g_vallocs[i].protect ? g_vallocs[i].protect : 0x04u;
            type       = 0x20000u; /* MEM_PRIVATE */
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_valloc_lock);

    if (!found) {
        uint32_t qbase = 0u, qsize = 0u;
        int qprot = 0;
        if (gta4_mem_query(lp_addr, &qbase, &qsize, &qprot) == 1) {
            alloc_base = qbase;
            reg_size   = qsize;
            state      = 0x1000u; /* MEM_COMMIT */
            prot       = (qprot & GTA4_PROT_EXEC)
                         ? ((qprot & GTA4_PROT_WRITE) ? 0x40u : 0x20u)
                         : ((qprot & GTA4_PROT_WRITE) ? 0x04u : 0x02u);
            type       = (lp_addr >= GTA4_IMAGE_BASE && lp_addr < GTA4_IMAGE_MAX_END) ? 0x1000000u : 0x20000u;
        }
    }

    wr32(buf_va + 0u,  lp_addr & ~4095u); /* BaseAddress */
    wr32(buf_va + 4u,  alloc_base);       /* AllocationBase */
    wr32(buf_va + 8u,  prot);             /* AllocationProtect */
    wr32(buf_va + 12u, reg_size);         /* RegionSize */
    wr32(buf_va + 16u, state);            /* State */
    wr32(buf_va + 20u, prot);             /* Protect */
    wr32(buf_va + 24u, type);             /* Type */
    GTA4_RET_STDCALL(c, 3, 28u);
}

static void k32_GlobalMemoryStatus(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) {
        wr32(va + 0u,  32u);
        wr32(va + 4u,  25u);          /* dwMemoryLoad */
        wr32(va + 8u,  0x7FFFFFFFu);  /* dwTotalPhys (2 GiB - 1 safe signed32) */
        wr32(va + 12u, 0x60000000u);  /* dwAvailPhys */
        wr32(va + 16u, 0x7FFFFFFFu);  /* dwTotalPageFile */
        wr32(va + 20u, 0x60000000u);  /* dwAvailPageFile */
        wr32(va + 24u, 0xFFF00000u);  /* dwTotalVirtual (4 GiB LAA) */
        wr32(va + 28u, 0xD0000000u);  /* dwAvailVirtual */
    }
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_GlobalMemoryStatusEx(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (!va || rd32(va) < 64u) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    wr32(va + 0u,  64u);
    wr32(va + 4u,  25u);
    wr64(va + 8u,  0xE0000000ULL);  /* ullTotalPhys: 3.5 GiB safe LAA */
    wr64(va + 16u, 0xC0000000ULL);  /* ullAvailPhys: 3.0 GiB */
    wr64(va + 24u, 0x180000000ULL); /* ullTotalPageFile */
    wr64(va + 32u, 0x140000000ULL); /* ullAvailPageFile */
    wr64(va + 40u, 0xFFFF0000ULL);  /* ullTotalVirtual: ~4 GiB LAA */
    wr64(va + 48u, 0xE0000000ULL);  /* ullAvailVirtual: 3.5 GiB */
    wr64(va + 56u, 0ULL);           /* ullAvailExtendedVirtual */
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void k32_CreateFileMappingA(CPU *c) {
    uint32_t hfile   = GTA4_ARG(c, 0);
    uint32_t protect = GTA4_ARG(c, 2);
    uint32_t max_hi  = GTA4_ARG(c, 3);
    uint32_t max_lo  = GTA4_ARG(c, 4);
    uint32_t name_va = GTA4_ARG(c, 5);

    char name[128] = "";
    if (name_va >= 0x10000u) {
        gta4_read_cstr(name_va, name, sizeof(name));
        if (name[0]) {
            pthread_mutex_lock(&g_htbl_lock);
            for (uint32_t i = 1; i < GTA4_MAX_HANDLES; ++i) {
                if (g_htbl[i].in_use && !g_htbl[i].closed && g_htbl[i].kind == HOBJ_MAPPING &&
                    strcmp(g_htbl[i].u.mapping.name, name) == 0) {
                    pthread_mutex_unlock(&g_htbl_lock);
                    gta4_set_last_error(c, GTA4_ERROR_ALREADY_EXISTS);
                    GTA4_RET_STDCALL(c, 6, GTA4_HANDLE_BASE + i);
                    return;
                }
            }
            pthread_mutex_unlock(&g_htbl_lock);
        }
    }

    uint64_t req_size = ((uint64_t)max_hi << 32) | (uint64_t)max_lo;
    int dup_fd = -1;
    uint8_t *anon = NULL;

    if (hfile != 0xFFFFFFFFu) {
        kobj_t *fobj = htbl_acquire(hfile);
        if (!fobj || fobj->kind != HOBJ_FILE || fobj->u.file.fd < 0) {
            if (fobj) htbl_release(fobj);
            gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
            GTA4_RET_STDCALL(c, 6, 0u);
            return;
        }
        struct stat st;
        if (req_size == 0ull && fstat(fobj->u.file.fd, &st) == 0) {
            req_size = (uint64_t)st.st_size;
        }
        dup_fd = dup(fobj->u.file.fd);
        htbl_release(fobj);
        if (dup_fd < 0) {
            gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
            GTA4_RET_STDCALL(c, 6, 0u);
            return;
        }
    } else {
        if (req_size == 0ull || req_size > 256ull * 1024ull * 1024ull) {
            gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
            GTA4_RET_STDCALL(c, 6, 0u);
            return;
        }
        anon = (uint8_t *)calloc(1u, (size_t)req_size);
        if (!anon) {
            gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
            GTA4_RET_STDCALL(c, 6, 0u);
            return;
        }
    }

    kobj_t *mobj = NULL;
    uint32_t mh = htbl_alloc(HOBJ_MAPPING, &mobj);
    if (!mh) {
        if (dup_fd >= 0) close(dup_fd);
        free(anon);
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        GTA4_RET_STDCALL(c, 6, 0u);
        return;
    }
    mobj->u.mapping.fd       = dup_fd;
    mobj->u.mapping.max_size = req_size;
    mobj->u.mapping.protect  = protect;
    mobj->u.mapping.anon_buf = anon;
    snprintf(mobj->u.mapping.name, sizeof(mobj->u.mapping.name), "%s", name);

    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 6, mh);
}

static void k32_MapViewOfFile(CPU *c) {
    uint32_t mh       = GTA4_ARG(c, 0);
    uint32_t access   = GTA4_ARG(c, 1);
    uint32_t off_hi   = GTA4_ARG(c, 2);
    uint32_t off_lo   = GTA4_ARG(c, 3);
    uint32_t nbytes   = GTA4_ARG(c, 4);

    kobj_t *mobj = htbl_acquire(mh);
    if (!mobj || mobj->kind != HOBJ_MAPPING) {
        if (mobj) htbl_release(mobj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }

    uint64_t off = ((uint64_t)off_hi << 32) | (uint64_t)off_lo;
    size_t sz = nbytes ? (size_t)nbytes : (size_t)(mobj->u.mapping.max_size > off ? mobj->u.mapping.max_size - off : 0ull);
    if (sz == 0u || off > mobj->u.mapping.max_size) {
        htbl_release(mobj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }

    int use_stream = (sz >= 65536u);
    uint32_t raw_va = use_stream ? gta4_stream_alloc((uint32_t)(sz + 4096u), 1) : gta4_heap_alloc((uint32_t)(sz + 4096u), 1);
    if (!raw_va && use_stream) {
        use_stream = 0;
        raw_va = gta4_heap_alloc((uint32_t)(sz + 4096u), 1);
    }
    if (!raw_va) {
        htbl_release(mobj);
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }
    uint32_t view_va = (raw_va + 4095u) & ~4095u;
    uint8_t *dst = (uint8_t *)GTA4_PTR(view_va);

    int dup_fd = -1;
    if (mobj->u.mapping.fd >= 0) {
        size_t done = 0u;
        while (done < sz) {
            ssize_t r = pread(mobj->u.mapping.fd, dst + done, sz - done, (off_t)(off + done));
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
        dup_fd = dup(mobj->u.mapping.fd);
    } else if (mobj->u.mapping.anon_buf) {
        size_t avail = (size_t)(mobj->u.mapping.max_size - off);
        size_t copy_n = sz < avail ? sz : avail;
        memcpy(dst, mobj->u.mapping.anon_buf + off, copy_n);
    }
    htbl_release(mobj);

    int writable = ((access & 0x0002u) != 0u || (access & 0x000F001Fu) == 0x000F001Fu);
    pthread_mutex_lock(&g_mapview_lock);
    int slot = -1;
    for (int i = 0; i < GTA4_MAX_MAP_VIEWS; ++i) {
        if (!g_mapviews[i].used) { slot = i; break; }
    }
    if (slot >= 0) {
        g_mapviews[slot].used        = 1;
        g_mapviews[slot].view_va     = view_va;
        g_mapviews[slot].raw_va      = raw_va;
        g_mapviews[slot].size        = sz;
        g_mapviews[slot].fd          = dup_fd;
        g_mapviews[slot].file_offset = off;
        g_mapviews[slot].writable    = writable;
        g_mapviews[slot].is_stream   = use_stream;
    } else if (dup_fd >= 0) {
        close(dup_fd);
    }
    pthread_mutex_unlock(&g_mapview_lock);

    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 5, view_va);
}

static void k32_UnmapViewOfFile(CPU *c) {
    uint32_t view_va = GTA4_ARG(c, 0);
    map_view_entry_t ev;
    int found = 0;
    memset(&ev, 0, sizeof(ev));
    ev.fd = -1;

    pthread_mutex_lock(&g_mapview_lock);
    for (int i = 0; i < GTA4_MAX_MAP_VIEWS; ++i) {
        if (g_mapviews[i].used && g_mapviews[i].view_va == view_va) {
            ev = g_mapviews[i];
            g_mapviews[i].used = 0;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mapview_lock);

    if (found) {
        if (ev.writable && ev.fd >= 0) {
            const uint8_t *src = (const uint8_t *)GTA4_PTR(ev.view_va);
            size_t done = 0u;
            while (done < ev.size) {
                ssize_t w = pwrite(ev.fd, src + done, ev.size - done, (off_t)(ev.file_offset + done));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) break;
                done += (size_t)w;
            }
        }
        if (ev.fd >= 0) close(ev.fd);
        if (ev.is_stream) (void)gta4_stream_free(ev.raw_va);
        else              (void)gta4_heap_free(ev.raw_va);
    }
    GTA4_RET_STDCALL(c, 1, 1u);
}

/* ============================================================================
 * CriticalSection, 64-bit ABA-free SLIST, Interlocked, TLS, Threads, Affinity
 * ============================================================================ */
static void k32_InitializeCriticalSection(CPU *c) {
    cs_reinit(GTA4_ARG(c, 0), 0u);
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_InitializeCriticalSectionAndSpinCount(CPU *c) {
    cs_reinit(GTA4_ARG(c, 0), GTA4_ARG(c, 1));
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_EnterCriticalSection(CPU *c) {
    cs_enter(c, GTA4_ARG(c, 0));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_TryEnterCriticalSection(CPU *c) {
    uint32_t got = cs_try_enter(c, GTA4_ARG(c, 0));
    GTA4_RET_STDCALL(c, 1, got);
}

static void k32_LeaveCriticalSection(CPU *c) {
    cs_leave(c, GTA4_ARG(c, 0));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_DeleteCriticalSection(CPU *c) {
    cs_delete(GTA4_ARG(c, 0));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static pthread_mutex_t g_slist_fallback_lock = PTHREAD_MUTEX_INITIALIZER;

static void k32_InitializeSListHead(CPU *c) {
    uint32_t head_va = GTA4_ARG(c, 0);
    if (head_va >= 0x10000u) wr64(head_va, 0ull);
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_InterlockedPushEntrySList(CPU *c) {
    uint32_t head_va  = GTA4_ARG(c, 0);
    uint32_t entry_va = GTA4_ARG(c, 1);
    if (!head_va || !entry_va) {
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    if ((head_va & 7u) == 0u) {
        uint64_t *hp = (uint64_t *)GTA4_PTR(head_va);
        uint64_t old64 = __atomic_load_n(hp, __ATOMIC_ACQUIRE);
        for (;;) {
            uint32_t next_va = (uint32_t)(old64 & 0xFFFFFFFFu);
            uint16_t depth   = (uint16_t)((old64 >> 32) & 0xFFFFu);
            uint16_t seq     = (uint16_t)((old64 >> 48) & 0xFFFFu);
            wr32(entry_va, next_va);
            uint64_t new64 = (uint64_t)entry_va |
                             ((uint64_t)(uint16_t)(depth + 1u) << 32) |
                             ((uint64_t)(uint16_t)(seq + 1u) << 48);
            if (__atomic_compare_exchange_n(hp, &old64, new64, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                GTA4_RET_STDCALL(c, 2, next_va);
                return;
            }
        }
    } else {
        pthread_mutex_lock(&g_slist_fallback_lock);
        uint64_t old64   = rd64(head_va);
        uint32_t next_va = (uint32_t)(old64 & 0xFFFFFFFFu);
        uint16_t depth   = (uint16_t)((old64 >> 32) & 0xFFFFu);
        uint16_t seq     = (uint16_t)((old64 >> 48) & 0xFFFFu);
        wr32(entry_va, next_va);
        uint64_t new64 = (uint64_t)entry_va |
                         ((uint64_t)(uint16_t)(depth + 1u) << 32) |
                         ((uint64_t)(uint16_t)(seq + 1u) << 48);
        wr64(head_va, new64);
        pthread_mutex_unlock(&g_slist_fallback_lock);
        GTA4_RET_STDCALL(c, 2, next_va);
    }
}

static void k32_InterlockedPopEntrySList(CPU *c) {
    uint32_t head_va = GTA4_ARG(c, 0);
    if (!head_va) {
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    if ((head_va & 7u) == 0u) {
        uint64_t *hp = (uint64_t *)GTA4_PTR(head_va);
        uint64_t old64 = __atomic_load_n(hp, __ATOMIC_ACQUIRE);
        for (;;) {
            uint32_t first_va = (uint32_t)(old64 & 0xFFFFFFFFu);
            if (first_va == 0u) {
                GTA4_RET_STDCALL(c, 1, 0u);
                return;
            }
            uint32_t next_va = rd32(first_va);
            uint16_t depth   = (uint16_t)((old64 >> 32) & 0xFFFFu);
            uint16_t seq     = (uint16_t)((old64 >> 48) & 0xFFFFu);
            uint64_t new64 = (uint64_t)next_va |
                             ((uint64_t)(uint16_t)(depth - 1u) << 32) |
                             ((uint64_t)(uint16_t)(seq + 1u) << 48);
            if (__atomic_compare_exchange_n(hp, &old64, new64, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                GTA4_RET_STDCALL(c, 1, first_va);
                return;
            }
        }
    } else {
        pthread_mutex_lock(&g_slist_fallback_lock);
        uint64_t old64    = rd64(head_va);
        uint32_t first_va = (uint32_t)(old64 & 0xFFFFFFFFu);
        if (first_va != 0u) {
            uint32_t next_va = rd32(first_va);
            uint16_t depth   = (uint16_t)((old64 >> 32) & 0xFFFFu);
            uint16_t seq     = (uint16_t)((old64 >> 48) & 0xFFFFu);
            uint64_t new64 = (uint64_t)next_va |
                             ((uint64_t)(uint16_t)(depth - 1u) << 32) |
                             ((uint64_t)(uint16_t)(seq + 1u) << 48);
            wr64(head_va, new64);
        }
        pthread_mutex_unlock(&g_slist_fallback_lock);
        GTA4_RET_STDCALL(c, 1, first_va);
    }
}

static void k32_InterlockedFlushSList(CPU *c) {
    uint32_t head_va = GTA4_ARG(c, 0);
    if (!head_va) {
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    if ((head_va & 7u) == 0u) {
        uint64_t *hp = (uint64_t *)GTA4_PTR(head_va);
        uint64_t old64 = __atomic_load_n(hp, __ATOMIC_ACQUIRE);
        for (;;) {
            uint32_t first_va = (uint32_t)(old64 & 0xFFFFFFFFu);
            if (first_va == 0u) {
                GTA4_RET_STDCALL(c, 1, 0u);
                return;
            }
            uint16_t seq   = (uint16_t)((old64 >> 48) & 0xFFFFu);
            uint64_t new64 = ((uint64_t)(uint16_t)(seq + 1u) << 48);
            if (__atomic_compare_exchange_n(hp, &old64, new64, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                GTA4_RET_STDCALL(c, 1, first_va);
                return;
            }
        }
    } else {
        pthread_mutex_lock(&g_slist_fallback_lock);
        uint64_t old64    = rd64(head_va);
        uint32_t first_va = (uint32_t)(old64 & 0xFFFFFFFFu);
        if (first_va != 0u) {
            uint16_t seq   = (uint16_t)((old64 >> 48) & 0xFFFFu);
            uint64_t new64 = ((uint64_t)(uint16_t)(seq + 1u) << 48);
            wr64(head_va, new64);
        }
        pthread_mutex_unlock(&g_slist_fallback_lock);
        GTA4_RET_STDCALL(c, 1, first_va);
    }
}

static void k32_InterlockedIncrement(CPU *c) {
    uint32_t p = GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, atomic_xadd32(p, 1u) + 1u);
}
static void k32_InterlockedDecrement(CPU *c) {
    uint32_t p = GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, atomic_xadd32(p, 0xFFFFFFFFu) - 1u);
}
static void k32_InterlockedExchange(CPU *c) {
    GTA4_RET_STDCALL(c, 2, atomic_xchg32(GTA4_ARG(c, 0), GTA4_ARG(c, 1)));
}
static void k32_InterlockedExchangeAdd(CPU *c) {
    GTA4_RET_STDCALL(c, 2, atomic_xadd32(GTA4_ARG(c, 0), GTA4_ARG(c, 1)));
}
static void k32_InterlockedCompareExchange(CPU *c) {
    GTA4_RET_STDCALL(c, 3, atomic_cmpxchg32(GTA4_ARG(c, 0), GTA4_ARG(c, 2), GTA4_ARG(c, 1)));
}

static void k32_TlsAlloc(CPU *c) {
    uint32_t idx = gta4_tls_alloc();
    if (idx == GTA4_TLS_OUT_OF_INDEXES) gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
    GTA4_RET_STDCALL(c, 0, idx);
}
static void k32_TlsFree(CPU *c) {
    int ok = gta4_tls_free(GTA4_ARG(c, 0));
    if (!ok) gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}
static void k32_TlsGetValue(CPU *c) {
    uint32_t err = GTA4_ERROR_SUCCESS;
    uint32_t val = gta4_tls_get_value(c, GTA4_ARG(c, 0), &err);
    gta4_set_last_error(c, err);
    GTA4_RET_STDCALL(c, 1, val);
}
static void k32_TlsSetValue(CPU *c) {
    uint32_t err = GTA4_ERROR_SUCCESS;
    int ok = gta4_tls_set_value(c, GTA4_ARG(c, 0), GTA4_ARG(c, 1), &err);
    gta4_set_last_error(c, err);
    GTA4_RET_STDCALL(c, 2, (uint32_t)ok);
}

static void k32_CreateEventA(CPU *c) {
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_EVENT, &obj);
    if (!obj) { GTA4_RET_STDCALL(c, 4, 0u); return; }
    pthread_mutex_init(&obj->u.event.mtx, NULL);
    init_monotonic_cond(&obj->u.event.cv);
    obj->u.event.manual_reset = (GTA4_ARG(c, 1) != 0u);
    obj->u.event.signaled     = (GTA4_ARG(c, 2) != 0u);
    GTA4_RET_STDCALL(c, 4, h);
}

void gta4_kernel32_signal_event(uint32_t handle) {
    kobj_t *obj = htbl_acquire(handle);
    if (!obj || obj->kind != HOBJ_EVENT) {
        if (obj) htbl_release(obj);
        return;
    }
    pthread_mutex_lock(&obj->u.event.mtx);
    obj->u.event.signaled = 1;
    pthread_cond_broadcast(&obj->u.event.cv);
    pthread_mutex_unlock(&obj->u.event.mtx);
    notify_multi_waiters();
    htbl_release(obj);
}

int gta4_kernel32_is_event_signaled(uint32_t handle) {
    if (!handle) return 0;
    kobj_t *obj = htbl_acquire(handle);
    if (!obj || obj->kind != HOBJ_EVENT) {
        if (obj) htbl_release(obj);
        return 0;
    }
    pthread_mutex_lock(&obj->u.event.mtx);
    int sig = obj->u.event.signaled ? 1 : 0;
    pthread_mutex_unlock(&obj->u.event.mtx);
    htbl_release(obj);
    return sig;
}

static void k32_SetEvent(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_EVENT) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    pthread_mutex_lock(&obj->u.event.mtx);
    obj->u.event.signaled = 1;
    pthread_cond_broadcast(&obj->u.event.cv);
    pthread_mutex_unlock(&obj->u.event.mtx);
    notify_multi_waiters();
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void k32_ResetEvent(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_EVENT) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    pthread_mutex_lock(&obj->u.event.mtx);
    obj->u.event.signaled = 0;
    pthread_mutex_unlock(&obj->u.event.mtx);
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void k32_CreateMutexA(CPU *c) {
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_MUTEX, &obj);
    if (!obj) { GTA4_RET_STDCALL(c, 3, 0u); return; }
    pthread_mutex_init(&obj->u.mutex.mtx, NULL);
    init_monotonic_cond(&obj->u.mutex.cv);
    if (GTA4_ARG(c, 1) != 0u) {
        obj->u.mutex.owner_tid  = current_tid(c);
        obj->u.mutex.lock_count = 1;
    }
    GTA4_RET_STDCALL(c, 3, h);
}

static void k32_ReleaseMutex(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_MUTEX) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    int freed = 0;
    int owned = 0;
    pthread_mutex_lock(&obj->u.mutex.mtx);
    if (obj->u.mutex.owner_tid == current_tid(c) && obj->u.mutex.lock_count > 0) {
        owned = 1;
        obj->u.mutex.lock_count--;
        if (obj->u.mutex.lock_count == 0) {
            obj->u.mutex.owner_tid = 0u;
            pthread_cond_broadcast(&obj->u.mutex.cv);
            freed = 1;
        }
    }
    pthread_mutex_unlock(&obj->u.mutex.mtx);
    if (freed) notify_multi_waiters();
    htbl_release(obj);
    if (!owned) {
        gta4_set_last_error(c, 288u /* ERROR_NOT_OWNER */);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void k32_CreateSemaphoreA(CPU *c) {
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_SEMAPHORE, &obj);
    if (!obj) { GTA4_RET_STDCALL(c, 4, 0u); return; }
    pthread_mutex_init(&obj->u.sem.mtx, NULL);
    init_monotonic_cond(&obj->u.sem.cv);
    obj->u.sem.count     = (int32_t)GTA4_ARG(c, 1);
    obj->u.sem.max_count = (int32_t)GTA4_ARG(c, 2);
    GTA4_RET_STDCALL(c, 4, h);
}

static void k32_ReleaseSemaphore(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    int32_t rel = (int32_t)GTA4_ARG(c, 1);
    uint32_t prev_va = GTA4_ARG(c, 2);
    if (!obj || obj->kind != HOBJ_SEMAPHORE) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }
    pthread_mutex_lock(&obj->u.sem.mtx);
    int32_t old = obj->u.sem.count;
    int ok = gta4_sem_release_locked(&obj->u.sem.cv, &obj->u.sem.count,
                                     obj->u.sem.max_count, rel);
    pthread_mutex_unlock(&obj->u.sem.mtx);
    if (ok) notify_multi_waiters();
    htbl_release(obj);
    if (prev_va) wr32(prev_va, (uint32_t)old);
    GTA4_RET_STDCALL(c, 3, (uint32_t)ok);
}

static void k32_WaitForSingleObject(CPU *c) {
    GTA4_RET_STDCALL(c, 2, gta4_wait_handle(GTA4_ARG(c, 0), GTA4_ARG(c, 1)));
}

static void k32_WaitForMultipleObjects(CPU *c) {
    uint32_t count    = GTA4_ARG(c, 0);
    uint32_t arr_va   = GTA4_ARG(c, 1);
    uint32_t wait_all = GTA4_ARG(c, 2);
    uint32_t timeout  = GTA4_ARG(c, 3);
    if (count == 0u || count > 64u || !arr_va) {
        GTA4_RET_STDCALL(c, 4, GTA4_WAIT_FAILED);
        return;
    }
    uint32_t handles[64];
    for (uint32_t i = 0u; i < count; ++i) handles[i] = rd32(arr_va + i * 4u);
    GTA4_RET_STDCALL(c, 4, gta4_wait_multiple(count, handles, wait_all != 0u, timeout));
}

static void sleep_wait_while_paused_worker(void) {
    if (!g_tls_worker_exit_jmpbuf || g_tls_main_exit_jmpbuf != NULL) return;
    pause_ensure_cv_init();
    while (gta4_win32_is_app_paused()) {
        if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
        struct timespec dl;
        make_abs_timeout(&dl, 50u);
        pthread_mutex_lock(&g_pause_lock);
        if (gta4_win32_is_app_paused() && !gta4_win32_is_shutting_down()) {
            (void)cond_timedwait_monotonic_abs(&g_pause_cv, &g_pause_lock, &dl);
        }
        pthread_mutex_unlock(&g_pause_lock);
    }
    if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
}

static void k32_Sleep(CPU *c) {
    uint32_t ms = GTA4_ARG(c, 0);
    flush_self_qos_if_pending();
    if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
    sleep_wait_while_paused_worker();
    if (ms == 0u) {
        struct timespec ts = { 0, 50000L };
        nanosleep(&ts, NULL);
    } else if (ms == 0xFFFFFFFFu) {
        for (;;) {
            if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
            sleep_wait_while_paused_worker();
            struct timespec ts = { 0, 50000000L };
            nanosleep(&ts, NULL);
        }
    } else {
        uint32_t rem = ms;
        while (rem > 0u) {
            if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
            sleep_wait_while_paused_worker();
            uint32_t slice = (rem > 50u) ? 50u : rem;
            struct timespec ts = { 0, (long)slice * 1000000L };
            nanosleep(&ts, NULL);
            rem -= slice;
        }
    }
    if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_SwitchToThread(CPU *c) {
    flush_self_qos_if_pending();
    if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
    struct timespec ts = { 0, 50000L };
    nanosleep(&ts, NULL);
    if (gta4_win32_is_shutting_down()) gta4_win32_maybe_unwind_worker();
    GTA4_RET_STDCALL(c, 0, 1u);
}

static void k32_CreateThread(CPU *c) {
    uint32_t stack_sz   = GTA4_ARG(c, 1);
    uint32_t start_va   = GTA4_ARG(c, 2);
    uint32_t param      = GTA4_ARG(c, 3);
    uint32_t flags      = GTA4_ARG(c, 4);
    uint32_t tid_out_va = GTA4_ARG(c, 5);

    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_THREAD, &obj);
    if (!obj) { GTA4_RET_STDCALL(c, 6, 0u); return; }

    pthread_mutex_init(&obj->u.thread.mtx, NULL);
    init_monotonic_cond(&obj->u.thread.cv);
    obj->u.thread.tid          = __atomic_fetch_add(&g_next_tid, 1u, __ATOMIC_SEQ_CST);
    obj->u.thread.start_va     = start_va;
    obj->u.thread.param        = param;
    obj->u.thread.suspended    = (flags & 0x04u) ? 1 : 0;
    obj->u.thread.open_handles = 1u;
    obj->u.thread.exit_code    = 259u;
    uint32_t real_fn = start_va;
    if (start_va == 0x00D93D40u && param >= 0x10000u) {
        int pprot = 0;
        if (gta4_mem_query(param, NULL, NULL, &pprot) == 1 && (pprot & GTA4_PROT_READ) != 0) {
            real_fn = rd32(param);
        }
    }
    obj->u.thread.real_start_va = real_fn;
    if (real_fn == 0x01211C10u || real_fn == 0x01211890u ||
        real_fn == 0x01225360u || real_fn == 0x012513B0u ||
        real_fn == 0x012134A0u) {
        obj->u.thread.is_audio_thread     = 1;
        obj->u.thread.is_protected_thread = 1;
        obj->u.thread.priority            = 2; /* THREAD_PRIORITY_HIGHEST -> nice -8 */
    }
    obj->u.thread.desired_prio = obj->u.thread.priority;

    thread_boot_t *tb = (thread_boot_t *)malloc(sizeof(thread_boot_t));
    if (!tb) {
        pthread_mutex_lock(&g_htbl_lock);
        kobj_destroy_locked(obj);
        pthread_mutex_unlock(&g_htbl_lock);
        GTA4_RET_STDCALL(c, 6, 0u);
        return;
    }
    tb->obj = obj;
    tb->stack_size = stack_sz;
    if (tid_out_va) wr32(tid_out_va, obj->u.thread.tid);

    active_threads_ensure_cv_init();
    pthread_mutex_lock(&g_active_threads_lock);
    g_active_guest_threads++;
    pthread_mutex_unlock(&g_active_threads_lock);

    pthread_attr_t pt_attr;
    pthread_attr_t *pt_pattr = NULL;
#ifdef __APPLE__
    if (pthread_attr_init(&pt_attr) == 0) {
        (void)pthread_attr_setstacksize(&pt_attr, 8u * 1024u * 1024u);
        qos_class_t init_qos = obj->u.thread.is_audio_thread
                                   ? QOS_CLASS_USER_INTERACTIVE
                                   : QOS_CLASS_USER_INITIATED;
        (void)pthread_attr_set_qos_class_np(&pt_attr, init_qos, 0);
        pt_pattr = &pt_attr;
    }
#elif defined(__ANDROID__) || defined(__linux__)
    if (pthread_attr_init(&pt_attr) == 0) {
        (void)pthread_attr_setstacksize(&pt_attr, 4u * 1024u * 1024u);
        pt_pattr = &pt_attr;
    }
#endif
    int pt_rc = pthread_create(&obj->u.thread.pt, pt_pattr, guest_thread_trampoline, tb);
    if (pt_pattr) pthread_attr_destroy(pt_pattr);
    if (pt_rc != 0) {
        free(tb);
        pthread_mutex_lock(&g_active_threads_lock);
        if (g_active_guest_threads > 0u) g_active_guest_threads--;
        pthread_cond_broadcast(&g_active_threads_cv);
        pthread_mutex_unlock(&g_active_threads_lock);
        pthread_mutex_lock(&g_htbl_lock);
        kobj_destroy_locked(obj);
        pthread_mutex_unlock(&g_htbl_lock);
        GTA4_RET_STDCALL(c, 6, 0u);
        return;
    }
    __atomic_store_n(&obj->u.thread.pt_valid, 1, __ATOMIC_RELEASE);
    pthread_detach(obj->u.thread.pt);
    GTA4_RET_STDCALL(c, 6, h);
}

static void k32_ResumeThread(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_THREAD) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0xFFFFFFFFu);
        return;
    }
    pthread_mutex_lock(&obj->u.thread.mtx);
    uint32_t prev = (uint32_t)obj->u.thread.suspended;
    if (obj->u.thread.suspended > 0) {
        obj->u.thread.suspended--;
        if (obj->u.thread.suspended == 0) pthread_cond_broadcast(&obj->u.thread.cv);
    }
    pthread_mutex_unlock(&obj->u.thread.mtx);
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, prev);
}

static void k32_OpenThread(CPU *c) {
    uint32_t tid = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_htbl_lock);
    for (uint32_t i = 1; i < GTA4_MAX_HANDLES; ++i) {
        if (g_htbl[i].in_use && g_htbl[i].kind == HOBJ_THREAD &&
            (!g_htbl[i].closed || !g_htbl[i].u.thread.cleanup_ready) &&
            g_htbl[i].u.thread.tid == tid) {
            g_htbl[i].u.thread.open_handles++;
            g_htbl[i].closed = 0;
            __atomic_and_fetch(&g_htbl[i].state_ref, ~KOBJ_STATE_CLOSING, __ATOMIC_ACQ_REL);
            __atomic_or_fetch(&g_htbl[i].state_ref, KOBJ_STATE_LIVE, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_htbl_lock);
            GTA4_RET_STDCALL(c, 3, GTA4_HANDLE_BASE + i);
            return;
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void k32_SetThreadPriority(CPU *c) {
    uint32_t h = GTA4_ARG(c, 0);
    int prio = (int)(int32_t)GTA4_ARG(c, 1);
    if (h == 0xFFFFFFFEu) {
        int is_prot = is_current_thread_protected();
        if (is_prot && prio < 2) {
            prio = 2;
        }
        int eff_prio = prio;
        kobj_t *self_obj = g_tls_thread_obj;
        if (self_obj && self_obj->kind == HOBJ_THREAD) {
            pthread_mutex_lock(&self_obj->u.thread.mtx);
            if (is_prot) self_obj->u.thread.is_protected_thread = 1;
            self_obj->u.thread.priority     = prio;
            self_obj->u.thread.desired_prio = prio;
            __atomic_store_n(&self_obj->u.thread.qos_pending, 0, __ATOMIC_RELEASE);
            if (!is_prot && self_obj->u.thread.is_utility_named && eff_prio < 2) {
                eff_prio = -2;
            }
            pthread_mutex_unlock(&self_obj->u.thread.mtx);
        }
        g_tls_thread_priority = eff_prio;
        apply_win32_thread_priority(0, eff_prio);
        GTA4_RET_STDCALL(c, 2, 1u);
        return;
    }
    kobj_t *obj = htbl_acquire(h);
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        int is_prot = is_thread_obj_protected_locked(obj);
        if (is_prot && prio < 2) {
            prio = 2;
        }
        if (is_prot) obj->u.thread.is_protected_thread = 1;
        obj->u.thread.priority     = prio;
        obj->u.thread.desired_prio = prio;
        int is_util = obj->u.thread.is_utility_named;
        pid_t ktid = obj->u.thread.ktid;
        int exited = obj->u.thread.exited;
        if (obj != g_tls_thread_obj) {
            __atomic_store_n(&obj->u.thread.qos_pending, 1, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&obj->u.thread.qos_pending, 0, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&obj->u.thread.mtx);
        if (obj == g_tls_thread_obj) {
            int eff_prio = (!is_prot && is_util && prio < 2) ? -2 : prio;
            g_tls_thread_priority = eff_prio;
            apply_win32_thread_priority(0, eff_prio);
        } else if (!exited && ktid > 0) {
            apply_win32_thread_priority(ktid, prio);
        }
    }
    if (obj) htbl_release(obj);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_GetThreadPriority(CPU *c) {
    uint32_t h = GTA4_ARG(c, 0);
    if (h == 0xFFFFFFFEu) {
        GTA4_RET_STDCALL(c, 1, (uint32_t)g_tls_thread_priority);
        return;
    }
    kobj_t *obj = htbl_acquire(h);
    int p = 0;
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        p = obj->u.thread.priority;
        pthread_mutex_unlock(&obj->u.thread.mtx);
    }
    if (obj) htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, (uint32_t)p);
}

static void k32_SetThreadPriorityBoost(CPU *c) { GTA4_RET_STDCALL(c, 2, 1u); }

static void k32_SetThreadAffinityMask(CPU *c) {
    uint32_t h    = GTA4_ARG(c, 0);
    uint32_t mask = GTA4_ARG(c, 1);
    uint32_t prev = mask ? mask : 0xFFu;
    if (h == 0xFFFFFFFEu) {
        (void)gta4_sched_pin_guest_affinity_tid(0, mask);
        GTA4_RET_STDCALL(c, 2, prev);
        return;
    }
    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_THREAD) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    pthread_mutex_lock(&obj->u.thread.mtx);
    if (obj->u.thread.has_affinity_mask && obj->u.thread.affinity_mask != 0u) {
        prev = obj->u.thread.affinity_mask;
    }
    obj->u.thread.affinity_mask = mask;
    obj->u.thread.has_affinity_mask = 1;
    pid_t ktid = obj->u.thread.ktid;
    int exited = obj->u.thread.exited;
    int is_audio = obj->u.thread.is_audio_thread;
    int ded_role = obj->u.thread.dedicated_role;
    pthread_mutex_unlock(&obj->u.thread.mtx);
    if (!is_audio && ded_role == 0) {
        if (obj == g_tls_thread_obj) {
            (void)gta4_sched_pin_guest_affinity_tid(0, mask);
        } else if (!exited && ktid > 0) {
            (void)gta4_sched_pin_guest_affinity_tid((int32_t)ktid, mask);
        }
    }
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 2, prev);
}

static void k32_GetProcessAffinityMask(CPU *c) {
    uint32_t proc_va = GTA4_ARG(c, 1);
    uint32_t sys_va  = GTA4_ARG(c, 2);
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t n = (nproc > 0 && nproc < 32) ? (uint32_t)nproc : 8u;
    uint32_t mask = (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    if (proc_va) wr32(proc_va, mask);
    if (sys_va)  wr32(sys_va, mask);
    GTA4_RET_STDCALL(c, 3, 1u);
}

static void k32_CloseHandle(CPU *c) {
    uint32_t h = GTA4_ARG(c, 0);
    if (h == 0u || h == 0xFFFFFFFFu || h >= 0xFFFFFF00u) {
        GTA4_RET_STDCALL(c, 1, 1u);
        return;
    }
    if (h < GTA4_HANDLE_BASE) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    uint32_t idx = h - GTA4_HANDLE_BASE;
    if (idx == 0u || idx >= GTA4_MAX_HANDLES) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    pending_file_close_t fc;
    fc.valid = 0;
    pthread_mutex_lock(&g_htbl_lock);
    kobj_t *obj = &g_htbl[idx];
    if (!obj->in_use || obj->closed) {
        pthread_mutex_unlock(&g_htbl_lock);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    int need_wake = 0;
    if (obj->kind == HOBJ_THREAD) {
        if (obj->u.thread.open_handles > 0u) obj->u.thread.open_handles--;
        if (obj->u.thread.open_handles == 0u) {
            obj->closed = 1;
            uint32_t cur = __atomic_or_fetch(&obj->state_ref, KOBJ_STATE_CLOSING, __ATOMIC_ACQ_REL);
            if ((cur & KOBJ_REF_MASK) == 0u && obj->u.thread.cleanup_ready) {
                kobj_detach_locked(obj, &fc);
            } else if ((cur & KOBJ_REF_MASK) != 0u) {
                need_wake = 1;
                __atomic_fetch_add(&obj->state_ref, 1u, __ATOMIC_ACQ_REL);
            }
        }
    } else {
        obj->closed = 1;
        uint32_t cur = __atomic_or_fetch(&obj->state_ref, KOBJ_STATE_CLOSING, __ATOMIC_ACQ_REL);
        if ((cur & KOBJ_REF_MASK) == 0u) {
            kobj_detach_locked(obj, &fc);
        } else if (obj->kind == HOBJ_EVENT || obj->kind == HOBJ_MUTEX || obj->kind == HOBJ_SEMAPHORE) {
            need_wake = 1;
            __atomic_fetch_add(&obj->state_ref, 1u, __ATOMIC_ACQ_REL);
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    if (fc.valid) {
        file_finalize_before_close(&fc);
    }
    if (need_wake) {
        if (obj->kind == HOBJ_EVENT) {
            pthread_mutex_lock(&obj->u.event.mtx);
            pthread_cond_broadcast(&obj->u.event.cv);
            pthread_mutex_unlock(&obj->u.event.mtx);
        } else if (obj->kind == HOBJ_MUTEX) {
            pthread_mutex_lock(&obj->u.mutex.mtx);
            pthread_cond_broadcast(&obj->u.mutex.cv);
            pthread_mutex_unlock(&obj->u.mutex.mtx);
        } else if (obj->kind == HOBJ_SEMAPHORE) {
            pthread_mutex_lock(&obj->u.sem.mtx);
            pthread_cond_broadcast(&obj->u.sem.cv);
            pthread_mutex_unlock(&obj->u.sem.mtx);
        } else if (obj->kind == HOBJ_THREAD) {
            pthread_mutex_lock(&obj->u.thread.mtx);
            pthread_cond_broadcast(&obj->u.thread.cv);
            pthread_mutex_unlock(&obj->u.thread.mtx);
        }
        notify_multi_waiters();
        htbl_release(obj);
    }
    GTA4_RET_STDCALL(c, 1, 1u);
}

/* ============================================================================
 * File I/O, VFS Overlay, OVERLAPPED Async RPF/IMG, FindFirst/Next, Disk Space
 * ============================================================================ */
static uint32_t map_io_errno(int err_no, int is_write) {
    if (err_no == ENOSPC) return GTA4_ERROR_DISK_FULL;
    if (err_no == EACCES || err_no == EPERM) return GTA4_ERROR_ACCESS_DENIED;
    if (err_no == EBADF) return GTA4_ERROR_INVALID_HANDLE;
    return is_write ? GTA4_ERROR_WRITE_FAULT : GTA4_ERROR_READ_FAULT;
}

static uint32_t open_win32_file(CPU *c, const char *win_path, uint32_t access,
                                uint32_t disp, uint32_t flags_attrs) {
    char host_path[1024];
    int want_write = (access & (0x40000000u | 0x10000000u | 0x0002u | 0x0004u)) ||
                     (disp == 1u) || (disp == 2u) || (disp == 4u) || (disp == 5u);
    gta4_win32_resolve_path(win_path, host_path, sizeof(host_path), want_write);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] CreateFile('%s', acc=0x%08X, disp=%u) -> '%s'\n",
                win_path, access, disp, host_path);
    }

    int flags = 0;
    if ((access & 0xC0000000u) == 0xC0000000u || (access & 0x10000000u)) flags = O_RDWR;
    else if (access & (0x40000000u | 0x0002u | 0x0004u))                  flags = O_WRONLY;
    else                                                                  flags = O_RDONLY;

    switch (disp) {
        case 1: flags |= O_CREAT | O_EXCL;  break;
        case 2: flags |= O_CREAT | O_TRUNC; break;
        case 3: break;
        case 4: flags |= O_CREAT;           break;
        case 5: flags |= O_TRUNC;           break;
        default: break;
    }

    int is_writable_open = ((flags & O_ACCMODE) != O_RDONLY);
    if (!is_writable_open) {
        if (is_critical_save_path(host_path)) {
            (void)gta4_atomic_recover_file(host_path);
        }

        uint8_t *vbuf = NULL;
        size_t vsz = 0u;
        int vfree = 0;
        if (vfs_try_open_memory(win_path, host_path, &vbuf, &vsz, &vfree)) {
            kobj_t *obj = NULL;
            uint32_t h = htbl_alloc(HOBJ_FILE, &obj);
            if (!h) {
                if (vfree) free(vbuf);
                gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
                return 0xFFFFFFFFu;
            }
            obj->u.file.fd            = -1;
            obj->u.file.is_mem_vfs    = 1;
            obj->u.file.mem_buf       = vbuf;
            obj->u.file.mem_size      = vsz;
            obj->u.file.mem_pos       = 0u;
            obj->u.file.mem_need_free = vfree;
            obj->u.file.is_overlapped = (flags_attrs & 0x40000000u) ? 1 : 0;
            gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
            return h;
        }
    }

    if (flags & O_CREAT) {
        char parent[1024];
        snprintf(parent, sizeof(parent), "%s", host_path);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            mkdir_p(parent);
        }
    }

    int atomic_save = is_writable_open && is_critical_save_path(host_path);
    int fd = -1;
    uint64_t w_tok = 0ull;
    char tmp_save[1120] = "";
    if (atomic_save) {
        uint64_t w_tid = 0ull;
        make_unique_atomic_tmp_path(host_path, tmp_save, sizeof(tmp_save), &w_tid);
        w_tok = atomic_writer_register(host_path, tmp_save, w_tid);
        int tmp_flags = (flags & O_ACCMODE) | O_CREAT | O_TRUNC;
        fd = open(tmp_save, tmp_flags, 0644);
        if (fd < 0) {
            atomic_writer_unregister(w_tok);
            w_tok = 0ull;
        } else if (!(flags & O_TRUNC)) {
            (void)gta4_atomic_recover_file(host_path);
            uint32_t shard = atomic_path_shard(host_path);
            pthread_rwlock_rdlock(&g_atomic_path_rwlocks[shard]);
            int orig_fd = open(host_path, O_RDONLY);
            int cp_ok = 1;
            if (orig_fd >= 0) {
                if (copy_fd_exact(orig_fd, fd) != 0) cp_ok = 0;
                close(orig_fd);
            }
            pthread_rwlock_unlock(&g_atomic_path_rwlocks[shard]);
            if (!cp_ok || lseek(fd, 0, SEEK_SET) == (off_t)-1) {
                close(fd);
                unlink(tmp_save);
                atomic_writer_unregister(w_tok);
                w_tok = 0ull;
                fd = -1;
                errno = EIO;
            }
        }
    } else {
        fd = open(host_path, flags, 0644);
    }

    if (fd < 0) {
        gta4_set_last_error(c, (errno == ENOENT) ? GTA4_ERROR_FILE_NOT_FOUND : GTA4_ERROR_ACCESS_DENIED);
        return 0xFFFFFFFFu;
    }

    if (!atomic_save && (flags & O_CREAT)) {
        char dummy[1024];
        (void)gta4_win32_resolve_path(win_path, dummy, sizeof(dummy), 0);
    }

    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_FILE, &obj);
    if (!h) {
        close(fd);
        if (atomic_save) {
            unlink(tmp_save);
            atomic_writer_unregister(w_tok);
        }
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        return 0xFFFFFFFFu;
    }
    obj->u.file.fd            = fd;
    obj->u.file.writable      = is_writable_open;
    obj->u.file.is_overlapped = (flags_attrs & 0x40000000u) ? 1 : 0;
#if defined(POSIX_FADV_RANDOM)
    if (!is_writable_open && fd >= 0) {
        size_t hlen = strlen(host_path);
        if (hlen > 4u && (strcasecmp(host_path + hlen - 4u, ".rpf") == 0 ||
                          strcasecmp(host_path + hlen - 4u, ".img") == 0)) {
            (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
        }
    }
#endif
    if (is_writable_open &&
        (strstr(host_path, "/Benchmarks/") != NULL || strstr(host_path, "/benchmarks/") != NULL)) {
        size_t hlen = strlen(host_path);
        if (hlen > 4u && strcasecmp(host_path + hlen - 4u, ".txt") == 0) {
            obj->u.file.is_benchmark_txt = 1;
            snprintf(obj->u.file.save_target, sizeof(obj->u.file.save_target), "%s", host_path);
        }
    }
    if (atomic_save) {
        obj->u.file.is_atomic_save = 1;
        obj->u.file.writer_token   = w_tok;
        snprintf(obj->u.file.save_target, sizeof(obj->u.file.save_target), "%s", host_path);
        snprintf(obj->u.file.save_tmp, sizeof(obj->u.file.save_tmp), "%s", tmp_save);
    }
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    return h;
}

static void k32_CreateFileA(CPU *c) {
    char path[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), path, sizeof(path));
    uint32_t h = open_win32_file(c, path, GTA4_ARG(c, 1), GTA4_ARG(c, 4), GTA4_ARG(c, 5));
    GTA4_RET_STDCALL(c, 7, h);
}

static void k32_CreateFileW(CPU *c) {
    char path[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), path, sizeof(path));
    uint32_t h = open_win32_file(c, path, GTA4_ARG(c, 1), GTA4_ARG(c, 4), GTA4_ARG(c, 5));
    GTA4_RET_STDCALL(c, 7, h);
}

static void k32_OpenFile(CPU *c) {
    char path[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), path, sizeof(path));
    uint32_t of_va  = GTA4_ARG(c, 1);
    uint32_t style  = GTA4_ARG(c, 2);
    char host_path[1024];
    gta4_win32_resolve_path(path, host_path, sizeof(host_path), (style & 0x1003u) != 0u);
    if (of_va) {
        memset(GTA4_PTR(of_va), 0, 136);
        wr8(of_va + 0u, 136u);
        snprintf((char *)GTA4_PTR(of_va + 8u), 128, "%s", path);
    }
    if (style & 0x4000u) { /* OF_EXIST */
        struct stat st;
        if (stat(host_path, &st) == 0) {
            GTA4_RET_STDCALL(c, 3, 1u);
            return;
        }
        gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
        GTA4_RET_STDCALL(c, 3, 0xFFFFFFFFu);
        return;
    }
    uint32_t access = (style & 0x0002u) ? 0xC0000000u : ((style & 0x0001u) ? 0x40000000u : 0x80000000u);
    uint32_t disp   = (style & 0x1000u) ? 2u : 3u;
    uint32_t h = open_win32_file(c, path, access, disp, 0u);
    GTA4_RET_STDCALL(c, 3, h);
}

static void complete_overlapped_io(uint32_t ovl_va, uint32_t hev, uint64_t expected_io_seq,
                                   int has_seq, uint32_t status, uint32_t done) {
    wr32(ovl_va + 4u, done);
    if (hev) {
        kobj_t *ev = htbl_acquire(hev);
        if (ev && ev->kind == HOBJ_EVENT) {
            pthread_mutex_lock(&ev->u.event.mtx);
            __atomic_store_n((uint32_t *)GTA4_PTR(ovl_va + 0u), status, __ATOMIC_RELEASE);
            if (!has_seq || ev->u.event.io_seq == expected_io_seq) {
                ev->u.event.signaled = 1;
                pthread_cond_broadcast(&ev->u.event.cv);
            }
            pthread_mutex_unlock(&ev->u.event.mtx);
            notify_multi_waiters();
            htbl_release(ev);
            return;
        }
        if (ev) htbl_release(ev);
    }
    __atomic_store_n((uint32_t *)GTA4_PTR(ovl_va + 0u), status, __ATOMIC_RELEASE);
}

static void signal_overlapped_event(uint32_t ovl_va) {
    uint32_t hev = rd32(ovl_va + 16u);
    if (hev) {
        kobj_t *ev = htbl_acquire(hev);
        if (ev && ev->kind == HOBJ_EVENT) {
            pthread_mutex_lock(&ev->u.event.mtx);
            ev->u.event.signaled = 1;
            pthread_cond_broadcast(&ev->u.event.cv);
            pthread_mutex_unlock(&ev->u.event.mtx);
            notify_multi_waiters();
        }
        if (ev) htbl_release(ev);
    }
}

#ifndef GTA4_ERROR_IO_PENDING
#define GTA4_ERROR_IO_PENDING 997u
#endif
#define GTA4_ASYNC_IO_CAP 256u
#define GTA4_ASYNC_IO_WORKERS 2

typedef struct {
    kobj_t   *obj;
    int       fd;
    uint8_t  *dst;
    size_t    nbytes;
    uint64_t  off;
    uint32_t  ovl_va;
    uint32_t  hev;
    uint64_t  ev_io_seq;
} gta4_async_io_job_t;

static pthread_mutex_t     g_async_io_mtx          = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t      g_async_io_cv           = PTHREAD_COND_INITIALIZER;
static pthread_cond_t      g_async_io_done_cv      = PTHREAD_COND_INITIALIZER;
static pthread_once_t      g_async_io_done_cv_once = PTHREAD_ONCE_INIT;
static void async_io_init_done_cv_once(void) { init_monotonic_cond(&g_async_io_done_cv); }
static inline void async_io_ensure_done_cv_init(void) { pthread_once(&g_async_io_done_cv_once, async_io_init_done_cv_once); }
static gta4_async_io_job_t g_async_io_q[GTA4_ASYNC_IO_CAP];
static uint32_t            g_async_io_head    = 0u;
static uint32_t            g_async_io_tail    = 0u;
static int                 g_async_io_started = 0;
static int                 g_async_io_stop    = 0;
static pthread_t           g_async_io_threads[GTA4_ASYNC_IO_WORKERS];

static ssize_t pread_chunk_fast(int fd, void *buf, size_t len, uint64_t off) {
#if (defined(__ANDROID__) || defined(__linux__)) && defined(SYS_preadv2)
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len  = len;
    ssize_t r = syscall(SYS_preadv2, fd, &iov, 1,
                        (unsigned long)(off & 0xFFFFFFFFull),
                        (unsigned long)(off >> 32), 0);
    if (r >= 0 || errno != ENOSYS) return r;
#endif
    return pread(fd, buf, len, (off_t)off);
}

static void *async_io_worker_main(void *arg) {
    int idx = (int)(intptr_t)arg;
    char tname[16];
    snprintf(tname, sizeof(tname), "GTA4_AsyncIO%d", idx);
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), tname);
#elif defined(__APPLE__)
    (void)pthread_setname_np(tname);
#endif
    (void)gta4_sched_pin_role(GTA4_THREAD_STREAMER);

    for (;;) {
        pthread_mutex_lock(&g_async_io_mtx);
        while (g_async_io_head == g_async_io_tail && !g_async_io_stop) {
            pthread_cond_wait(&g_async_io_cv, &g_async_io_mtx);
        }
        if (g_async_io_head == g_async_io_tail && g_async_io_stop) {
            pthread_mutex_unlock(&g_async_io_mtx);
            break;
        }
        gta4_async_io_job_t job = g_async_io_q[g_async_io_tail % GTA4_ASYNC_IO_CAP];
        g_async_io_tail++;
        pthread_mutex_unlock(&g_async_io_mtx);

        size_t done = 0u;
        int err = 0;
        while (done < job.nbytes) {
            ssize_t r = pread_chunk_fast(job.fd, job.dst + done, job.nbytes - done, job.off + done);
            if (r < 0) {
                if (errno == EINTR) continue;
                err = 1;
                break;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
        complete_overlapped_io(job.ovl_va, job.hev, job.ev_io_seq, 1,
                               err ? 0xC0000001u : 0u, (uint32_t)done);
        __atomic_sub_fetch(&job.obj->u.file.inflight_io, 1, __ATOMIC_ACQ_REL);
        async_io_ensure_done_cv_init();
        pthread_mutex_lock(&g_async_io_mtx);
        pthread_cond_broadcast(&g_async_io_done_cv);
        pthread_mutex_unlock(&g_async_io_mtx);
        htbl_release(job.obj);
    }
    return NULL;
}

static void async_io_ensure_started(void) {
    pthread_mutex_lock(&g_async_io_mtx);
    if (!g_async_io_started && !g_async_io_stop) {
        g_async_io_started = 1;
        for (int i = 0; i < GTA4_ASYNC_IO_WORKERS; ++i) {
            if (pthread_create(&g_async_io_threads[i], NULL, async_io_worker_main, (void *)(intptr_t)i) != 0) {
                g_async_io_started = 0;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_async_io_mtx);
}

static void async_io_shutdown(void) {
    int started = 0;
    async_io_ensure_done_cv_init();
    pthread_mutex_lock(&g_async_io_mtx);
    started = g_async_io_started;
    g_async_io_stop = 1;
    pthread_cond_broadcast(&g_async_io_cv);
    pthread_cond_broadcast(&g_async_io_done_cv);
    pthread_mutex_unlock(&g_async_io_mtx);
    if (started) {
        for (int i = 0; i < GTA4_ASYNC_IO_WORKERS; ++i) {
            pthread_join(g_async_io_threads[i], NULL);
        }
        pthread_mutex_lock(&g_async_io_mtx);
        g_async_io_started = 0;
        g_async_io_stop = 0;
        g_async_io_head = 0u;
        g_async_io_tail = 0u;
        pthread_mutex_unlock(&g_async_io_mtx);
    }
}

static void k32_ReadFile(CPU *c) {
    uint32_t h       = GTA4_ARG(c, 0);
    uint32_t buf_va  = GTA4_ARG(c, 1);
    uint32_t nbytes  = GTA4_ARG(c, 2);
    uint32_t read_va = GTA4_ARG(c, 3);
    uint32_t ovl_va  = GTA4_ARG(c, 4);

    flush_self_qos_if_pending();

    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        if (read_va) wr32(read_va, 0u);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }

    uint8_t *dst = (uint8_t *)GTA4_PTR(buf_va);
    size_t done = 0u;
    int err = 0;
    int saved_errno = 0;

    if (obj->u.file.is_mem_vfs) {
        size_t pos = ovl_va
            ? (size_t)(((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u))
            : obj->u.file.mem_pos;
        uint32_t hev = ovl_va ? rd32(ovl_va + 16u) : 0u;
        if (pos < obj->u.file.mem_size) {
            size_t avail = obj->u.file.mem_size - pos;
            done = ((size_t)nbytes < avail) ? (size_t)nbytes : avail;
            if (done > 0u) memcpy(dst, obj->u.file.mem_buf + pos, done);
        }
        if (ovl_va) {
            complete_overlapped_io(ovl_va, hev, 0ull, 0, 0u, (uint32_t)done);
        } else {
            obj->u.file.mem_pos = pos + done;
        }
    } else if (ovl_va && obj->u.file.is_overlapped && nbytes > 0u && obj->u.file.fd >= 0) {
        uint64_t off = ((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u);
        uint32_t hev = rd32(ovl_va + 16u);
        uint64_t ev_seq = 0ull;
        async_io_ensure_started();
        kobj_t *job_ref = htbl_acquire(h);
        if (job_ref) {
            if (hev) {
                kobj_t *ev = htbl_acquire(hev);
                if (ev && ev->kind == HOBJ_EVENT) {
                    pthread_mutex_lock(&ev->u.event.mtx);
                    ev->u.event.signaled = 0;
                    ev_seq = ++ev->u.event.io_seq;
                    pthread_mutex_unlock(&ev->u.event.mtx);
                }
                if (ev) htbl_release(ev);
            }
            wr32(ovl_va + 4u, 0u);
            __atomic_store_n((uint32_t *)GTA4_PTR(ovl_va + 0u), 0x00000103u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&job_ref->u.file.inflight_io, 1, __ATOMIC_ACQ_REL);
            int queued = 0;
            pthread_mutex_lock(&g_async_io_mtx);
            if (g_async_io_started && !g_async_io_stop &&
                (g_async_io_head - g_async_io_tail) < GTA4_ASYNC_IO_CAP) {
                gta4_async_io_job_t *slot = &g_async_io_q[g_async_io_head % GTA4_ASYNC_IO_CAP];
                slot->obj = job_ref;
                slot->fd = job_ref->u.file.fd;
                slot->dst = dst;
                slot->nbytes = (size_t)nbytes;
                slot->off = off;
                slot->ovl_va = ovl_va;
                slot->hev = hev;
                slot->ev_io_seq = ev_seq;
                g_async_io_head++;
                pthread_cond_signal(&g_async_io_cv);
                queued = 1;
            }
            pthread_mutex_unlock(&g_async_io_mtx);
            if (queued) {
                htbl_release(obj);
                if (read_va) wr32(read_va, 0u);
                gta4_set_last_error(c, GTA4_ERROR_IO_PENDING);
                GTA4_RET_STDCALL(c, 5, 0u);
                return;
            }
            __atomic_sub_fetch(&job_ref->u.file.inflight_io, 1, __ATOMIC_ACQ_REL);
            htbl_release(job_ref);
        }
        /* Queue full fallback: synchronous preadv2 (no redundant WILLNEED fadvise) */
        int fd = obj->u.file.fd;
        while (done < (size_t)nbytes) {
            ssize_t r = pread_chunk_fast(fd, dst + done, (size_t)nbytes - done, off + done);
            if (r < 0) {
                if (errno == EINTR) continue;
                saved_errno = errno;
                err = 1;
                break;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
        if (!err) {
            complete_overlapped_io(ovl_va, hev, ev_seq, (hev != 0u && ev_seq != 0ull), 0u, (uint32_t)done);
        }
    } else if (ovl_va) {
        int fd = obj->u.file.fd;
        uint64_t off = ((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u);
        uint32_t hev = rd32(ovl_va + 16u);
        while (done < (size_t)nbytes) {
            ssize_t r = pread_chunk_fast(fd, dst + done, (size_t)nbytes - done, off + done);
            if (r < 0) {
                if (errno == EINTR) continue;
                saved_errno = errno;
                err = 1;
                break;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
        if (!err) {
            complete_overlapped_io(ovl_va, hev, 0ull, 0, 0u, (uint32_t)done);
        }
    } else {
        int fd = obj->u.file.fd;
        while (done < (size_t)nbytes) {
            ssize_t r = read(fd, dst + done, (size_t)nbytes - done);
            if (r < 0) {
                if (errno == EINTR) continue;
                saved_errno = errno;
                err = 1;
                break;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
    }
    htbl_release(obj);

    if (read_va) wr32(read_va, (uint32_t)done);
    if (err) {
        gta4_set_last_error(c, map_io_errno(saved_errno, 0));
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 5, 1u);
}

static void k32_GetOverlappedResult(CPU *c) {
    uint32_t h      = GTA4_ARG(c, 0);
    uint32_t ovl_va = GTA4_ARG(c, 1);
    uint32_t xfer_va= GTA4_ARG(c, 2);
    uint32_t bwait  = GTA4_ARG(c, 3);
    (void)h;

    if (!ovl_va) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 4, 0u);
        return;
    }
    uint32_t internal = __atomic_load_n((uint32_t *)GTA4_PTR(ovl_va + 0u), __ATOMIC_ACQUIRE);
    uint32_t wait_slices = 0u;
    int diag_active = 0;
    uint32_t caller_va = (internal == 0x00000103u && bwait) ? safe_peek_ret_va_k32(c) : 0u;
    while (internal == 0x00000103u && !__atomic_load_n(&g_async_io_stop, __ATOMIC_ACQUIRE)) { /* STATUS_PENDING */
        uint32_t hev = rd32(ovl_va + 16u);
        if (!bwait) {
            if (diag_active) wait_diag_exit();
            gta4_set_last_error(c, GTA4_ERROR_IO_INCOMPLETE);
            GTA4_RET_STDCALL(c, 4, 0u);
            return;
        }
        if (!diag_active) {
            wait_diag_enter(GTA4_WK_OVL_IO, ovl_va, h, caller_va);
            diag_active = 1;
        }
        if (hev) {
            uint32_t wrc = gta4_wait_handle(hev, 2000u);
            if (wrc == GTA4_WAIT_TIMEOUT) {
                wait_slices++;
                fprintf(stderr, "[k32/ovl] WAIT STALL handle=0x%x ovl=0x%x hev=0x%x elapsed~%ums\n",
                        h, ovl_va, hev, wait_slices * 2000u);
            }
            /* Re-arm diagnostic after gta4_wait_handle cleared it */
            wait_diag_enter(GTA4_WK_OVL_IO, ovl_va, h, caller_va);
        }
        internal = __atomic_load_n((uint32_t *)GTA4_PTR(ovl_va + 0u), __ATOMIC_ACQUIRE);
        if (internal == 0x00000103u && !__atomic_load_n(&g_async_io_stop, __ATOMIC_ACQUIRE)) {
            async_io_ensure_done_cv_init();
            pthread_mutex_lock(&g_async_io_mtx);
            while (__atomic_load_n((uint32_t *)GTA4_PTR(ovl_va + 0u), __ATOMIC_ACQUIRE) == 0x00000103u &&
                   !g_async_io_stop) {
                struct timespec ts;
                make_abs_timeout(&ts, 2000u);
                int cr = cond_timedwait_monotonic_abs(&g_async_io_done_cv, &g_async_io_mtx, &ts);
                if (cr == ETIMEDOUT) {
                    wait_slices++;
                    fprintf(stderr, "[k32/ovl] COND STALL handle=0x%x ovl=0x%x hev=0x%x elapsed~%ums\n",
                            h, ovl_va, hev, wait_slices * 2000u);
                }
            }
            pthread_mutex_unlock(&g_async_io_mtx);
            internal = __atomic_load_n((uint32_t *)GTA4_PTR(ovl_va + 0u), __ATOMIC_ACQUIRE);
        }
    }
    if (diag_active) wait_diag_exit();
    if (internal == 0x00000103u) {
        gta4_set_last_error(c, GTA4_ERROR_IO_INCOMPLETE);
        GTA4_RET_STDCALL(c, 4, 0u);
        return;
    }
    uint32_t bytes = rd32(ovl_va + 4u);
    if (xfer_va) wr32(xfer_va, bytes);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void k32_WriteFile(CPU *c) {
    uint32_t h       = GTA4_ARG(c, 0);
    uint32_t buf_va  = GTA4_ARG(c, 1);
    uint32_t nbytes  = GTA4_ARG(c, 2);
    uint32_t writ_va = GTA4_ARG(c, 3);
    uint32_t ovl_va  = GTA4_ARG(c, 4);

    int fd = -1;
    int is_disk = 0;
    kobj_t *obj = NULL;
    if (h == g_std_handles[1]) fd = STDOUT_FILENO;
    else if (h == g_std_handles[2]) fd = STDERR_FILENO;
    else {
        obj = htbl_acquire(h);
        if (obj && obj->kind == HOBJ_FILE && !obj->u.file.is_mem_vfs) {
            fd = obj->u.file.fd;
            is_disk = 1;
        }
    }
    if (fd < 0) {
        if (obj) htbl_release(obj);
        if (writ_va) wr32(writ_va, 0u);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }

    const uint8_t *src = (const uint8_t *)GTA4_PTR(buf_va);
    size_t done = 0u;
    int err = 0;
    int saved_errno = 0;

    if (ovl_va && is_disk) {
        uint64_t off = ((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u);
        while (done < (size_t)nbytes) {
            ssize_t w = pwrite(fd, src + done, (size_t)nbytes - done, (off_t)(off + done));
            if (w < 0) {
                if (errno == EINTR) continue;
                saved_errno = errno;
                err = 1;
                break;
            }
            if (w == 0) break;
            done += (size_t)w;
        }
        if (!err) {
            wr32(ovl_va + 0u, 0u);
            wr32(ovl_va + 4u, (uint32_t)done);
            signal_overlapped_event(ovl_va);
        }
    } else {
        while (done < (size_t)nbytes) {
            ssize_t w = write(fd, src + done, (size_t)nbytes - done);
            if (w < 0) {
                if (errno == EINTR) continue;
                saved_errno = errno;
                err = 1;
                break;
            }
            if (w == 0) break;
            done += (size_t)w;
        }
    }
    if (obj && err) __atomic_store_n(&obj->u.file.write_err, 1, __ATOMIC_RELEASE);
    if (obj) htbl_release(obj);

    if (writ_va) wr32(writ_va, (uint32_t)done);
    if (err) {
        gta4_set_last_error(c, map_io_errno(saved_errno, 1));
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 5, 1u);
}

static void k32_FlushFileBuffers(CPU *c) {
    uint32_t h = GTA4_ARG(c, 0);
    if (h == g_std_handles[1] || h == g_std_handles[2]) {
        GTA4_RET_STDCALL(c, 1, 1u);
        return;
    }
    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    int rc = 0;
    if (!obj->u.file.is_mem_vfs && obj->u.file.fd >= 0) {
        if (fsync(obj->u.file.fd) != 0 && errno != EINVAL) rc = -1;
    }
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, (rc == 0) ? 1u : 0u);
}

static void k32_SetFilePointer(CPU *c) {
    uint32_t h      = GTA4_ARG(c, 0);
    int32_t  lo     = (int32_t)GTA4_ARG(c, 1);
    uint32_t hi_va  = GTA4_ARG(c, 2);
    uint32_t method = GTA4_ARG(c, 3);
    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 4, 0xFFFFFFFFu);
        return;
    }
    int64_t offset = hi_va ? (((int64_t)(int32_t)rd32(hi_va) << 32) | (uint32_t)lo) : (int64_t)lo;
    if (obj->u.file.is_mem_vfs) {
        int64_t base = (method == 1u) ? (int64_t)obj->u.file.mem_pos
                     : (method == 2u) ? (int64_t)obj->u.file.mem_size : 0;
        int64_t npos = base + offset;
        if (npos < 0) npos = 0;
        obj->u.file.mem_pos = (size_t)npos;
        htbl_release(obj);
        if (hi_va) wr32(hi_va, (uint32_t)((uint64_t)npos >> 32));
        gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
        GTA4_RET_STDCALL(c, 4, (uint32_t)((uint64_t)npos & 0xFFFFFFFFu));
        return;
    }
    int whence = (method == 1u) ? SEEK_CUR : (method == 2u) ? SEEK_END : SEEK_SET;
    off_t pos = lseek(obj->u.file.fd, (off_t)offset, whence);
    htbl_release(obj);
    if (pos == (off_t)-1) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 4, 0xFFFFFFFFu);
        return;
    }
    if (hi_va) wr32(hi_va, (uint32_t)((uint64_t)pos >> 32));
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 4, (uint32_t)((uint64_t)pos & 0xFFFFFFFFu));
}

static void k32_SetFilePointerEx(CPU *c) {
    uint32_t h       = GTA4_ARG(c, 0);
    uint32_t dist_lo = GTA4_ARG(c, 1);
    int32_t  dist_hi = (int32_t)GTA4_ARG(c, 2);
    uint32_t new_va  = GTA4_ARG(c, 3);
    uint32_t method  = GTA4_ARG(c, 4);
    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }
    int64_t offset = ((int64_t)dist_hi << 32) | (uint64_t)dist_lo;
    if (obj->u.file.is_mem_vfs) {
        int64_t base = (method == 1u) ? (int64_t)obj->u.file.mem_pos
                     : (method == 2u) ? (int64_t)obj->u.file.mem_size : 0;
        int64_t npos = base + offset;
        if (npos < 0) npos = 0;
        obj->u.file.mem_pos = (size_t)npos;
        htbl_release(obj);
        if (new_va) wr64(new_va, (uint64_t)npos);
        gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
        GTA4_RET_STDCALL(c, 5, 1u);
        return;
    }
    int whence = (method == 1u) ? SEEK_CUR : (method == 2u) ? SEEK_END : SEEK_SET;
    off_t pos = lseek(obj->u.file.fd, (off_t)offset, whence);
    htbl_release(obj);
    if (pos == (off_t)-1) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }
    if (new_va) wr64(new_va, (uint64_t)pos);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 5, 1u);
}

static void k32_SetEndOfFile(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_FILE || obj->u.file.is_mem_vfs) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    off_t cur = lseek(obj->u.file.fd, 0, SEEK_CUR);
    int ok = (cur >= 0 && ftruncate(obj->u.file.fd, cur) == 0);
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void k32_GetFileSizeEx(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    uint32_t out_va = GTA4_ARG(c, 1);
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    if (obj->u.file.is_mem_vfs) {
        uint64_t sz = (uint64_t)obj->u.file.mem_size;
        htbl_release(obj);
        if (out_va) wr64(out_va, sz);
        GTA4_RET_STDCALL(c, 2, 1u);
        return;
    }
    struct stat st;
    int rc = fstat(obj->u.file.fd, &st);
    htbl_release(obj);
    if (rc != 0) {
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    if (out_va) wr64(out_va, (uint64_t)st.st_size);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_GetFileType(CPU *c) {
    uint32_t h = GTA4_ARG(c, 0);
    if (h == g_std_handles[0] || h == g_std_handles[1] || h == g_std_handles[2]) {
        GTA4_RET_STDCALL(c, 1, 2u); /* FILE_TYPE_CHAR */
        return;
    }
    kobj_t *obj = htbl_acquire(h);
    uint32_t ft = (obj && obj->kind == HOBJ_FILE) ? 1u : 0u; /* FILE_TYPE_DISK */
    if (obj) htbl_release(obj);
    GTA4_RET_STDCALL(c, 1, ft);
}

static void k32_GetFileInformationByHandle(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    uint32_t info_va = GTA4_ARG(c, 1);
    if (!obj || obj->kind != HOBJ_FILE || !info_va) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    memset(GTA4_PTR(info_va), 0, 52);
    if (obj->u.file.is_mem_vfs) {
        uint64_t sz = (uint64_t)obj->u.file.mem_size;
        uint64_t ft = unix_to_filetime(1700000000LL, 0);
        htbl_release(obj);
        wr32(info_va + 0u,  0x80u);
        wr64(info_va + 4u,  ft);
        wr64(info_va + 12u, ft);
        wr64(info_va + 20u, ft);
        wr32(info_va + 28u, 0x52503630u);
        wr32(info_va + 32u, (uint32_t)(sz >> 32));
        wr32(info_va + 36u, (uint32_t)(sz & 0xFFFFFFFFu));
        wr32(info_va + 40u, 1u);
        GTA4_RET_STDCALL(c, 2, 1u);
        return;
    }
    struct stat st;
    int rc = fstat(obj->u.file.fd, &st);
    htbl_release(obj);
    if (rc != 0) {
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    uint64_t sz = (uint64_t)st.st_size;
    wr32(info_va + 0u,  S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
    wr64(info_va + 4u,  unix_to_filetime(st.st_ctime, 0));
    wr64(info_va + 12u, unix_to_filetime(st.st_atime, 0));
    wr64(info_va + 20u, unix_to_filetime(st.st_mtime, 0));
    wr32(info_va + 28u, (uint32_t)st.st_dev);
    wr32(info_va + 32u, (uint32_t)(sz >> 32));
    wr32(info_va + 36u, (uint32_t)(sz & 0xFFFFFFFFu));
    wr32(info_va + 40u, 1u);
    wr32(info_va + 44u, (uint32_t)((uint64_t)st.st_ino >> 32));
    wr32(info_va + 48u, (uint32_t)((uint64_t)st.st_ino & 0xFFFFFFFFu));
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_SetFileTime(CPU *c) {
    kobj_t *obj = htbl_acquire(GTA4_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_FILE) {
        if (obj) htbl_release(obj);
        GTA4_RET_STDCALL(c, 4, 0u);
        return;
    }
    htbl_release(obj);
    GTA4_RET_STDCALL(c, 4, 1u);
}

static uint32_t query_file_attributes_common(CPU *c, const char *wp) {
    char hp[1024];
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    if (is_critical_save_path(hp)) {
        (void)gta4_atomic_recover_file(hp);
    }

    uint8_t *vbuf = NULL;
    size_t vsz = 0u;
    int vfree = 0;
    if (vfs_try_open_memory(wp, hp, &vbuf, &vsz, &vfree)) {
        if (vfree) free(vbuf);
        return 0x80u;
    }
    struct stat st;
    if (stat(hp, &st) == 0) {
        return S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    }
    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    return 0xFFFFFFFFu;
}

static void k32_GetFileAttributesA(CPU *c) {
    char wp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 1, query_file_attributes_common(c, wp));
}

static void k32_GetFileAttributesW(CPU *c) {
    char wp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 1, query_file_attributes_common(c, wp));
}

static void k32_GetFileAttributesExW(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    uint32_t info_va = GTA4_ARG(c, 2);
    if (!info_va) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    if (is_critical_save_path(hp)) {
        (void)gta4_atomic_recover_file(hp);
    }

    uint8_t *vbuf = NULL;
    size_t vsz = 0u;
    int vfree = 0;
    if (vfs_try_open_memory(wp, hp, &vbuf, &vsz, &vfree)) {
        if (vfree) free(vbuf);
        uint64_t ft = unix_to_filetime(1700000000LL, 0);
        memset(GTA4_PTR(info_va), 0, 36);
        wr32(info_va + 0u,  0x80u);
        wr64(info_va + 4u,  ft);
        wr64(info_va + 12u, ft);
        wr64(info_va + 20u, ft);
        wr32(info_va + 28u, (uint32_t)((uint64_t)vsz >> 32));
        wr32(info_va + 32u, (uint32_t)((uint64_t)vsz & 0xFFFFFFFFu));
        GTA4_RET_STDCALL(c, 3, 1u);
        return;
    }

    struct stat st;
    if (stat(hp, &st) != 0) {
        gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }
    uint64_t sz = (uint64_t)st.st_size;
    wr32(info_va + 0u,  S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
    wr64(info_va + 4u,  unix_to_filetime(st.st_ctime, 0));
    wr64(info_va + 12u, unix_to_filetime(st.st_atime, 0));
    wr64(info_va + 20u, unix_to_filetime(st.st_mtime, 0));
    wr32(info_va + 28u, (uint32_t)(sz >> 32));
    wr32(info_va + 32u, (uint32_t)(sz & 0xFFFFFFFFu));
    GTA4_RET_STDCALL(c, 3, 1u);
}

static void k32_SetFileAttributesA(CPU *c) { GTA4_RET_STDCALL(c, 2, 1u); }

static void k32_DeleteFileA(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    int ok = (unlink(hp) == 0);
    if (ok) gta4_win32_invalidate_path_cache();
    else    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void k32_DeleteFileW(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    int ok = (unlink(hp) == 0);
    if (ok) gta4_win32_invalidate_path_cache();
    else    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void k32_CopyFileA(CPU *c) {
    char src_w[1024], dst_w[1024], src_h[1024], dst_h[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), src_w, sizeof(src_w));
    gta4_read_cstr(GTA4_ARG(c, 1), dst_w, sizeof(dst_w));
    int fail_exists = (GTA4_ARG(c, 2) != 0u);
    gta4_win32_resolve_path(src_w, src_h, sizeof(src_h), 0);
    gta4_win32_resolve_path(dst_w, dst_h, sizeof(dst_h), 1);

    struct stat st;
    if (fail_exists && stat(dst_h, &st) == 0) {
        gta4_set_last_error(c, GTA4_ERROR_FILE_EXISTS);
        GTA4_RET_STDCALL(c, 3, 0u);
        return;
    }
    int ok = (copy_file_atomic(src_h, dst_h) == 0);
    if (ok) gta4_win32_invalidate_path_cache();
    else    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    GTA4_RET_STDCALL(c, 3, (uint32_t)ok);
}

static void k32_MoveFileA(CPU *c) {
    char src_w[1024], dst_w[1024], src_h[1024], dst_h[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), src_w, sizeof(src_w));
    gta4_read_cstr(GTA4_ARG(c, 1), dst_w, sizeof(dst_w));
    gta4_win32_resolve_path(src_w, src_h, sizeof(src_h), 0);
    gta4_win32_resolve_path(dst_w, dst_h, sizeof(dst_h), 1);
    int ok = (rename(src_h, dst_h) == 0);
    if (!ok && errno == EXDEV) {
        if (copy_file_atomic(src_h, dst_h) == 0) {
            unlink(src_h);
            ok = 1;
        }
    }
    if (ok) gta4_win32_invalidate_path_cache();
    else    gta4_set_last_error(c, GTA4_ERROR_FILE_NOT_FOUND);
    GTA4_RET_STDCALL(c, 2, (uint32_t)ok);
}

static void k32_CreateDirectoryA(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 1);
    mkdir_p(hp);
    struct stat st;
    int ok = (stat(hp, &st) == 0 && S_ISDIR(st.st_mode));
    if (ok) gta4_win32_invalidate_path_cache();
    GTA4_RET_STDCALL(c, 2, (uint32_t)ok);
}

static void k32_CreateDirectoryW(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 1);
    mkdir_p(hp);
    struct stat st;
    int ok = (stat(hp, &st) == 0 && S_ISDIR(st.st_mode));
    if (ok) gta4_win32_invalidate_path_cache();
    GTA4_RET_STDCALL(c, 2, (uint32_t)ok);
}

static void k32_RemoveDirectoryA(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    int ok = (rmdir(hp) == 0);
    if (ok) gta4_win32_invalidate_path_cache();
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void fill_find_data_item_a(uint32_t dst_va, const kobj_find_item_t *it) {
    memset(GTA4_PTR(dst_va), 0, 320);
    uint64_t ft = it->mtime ? unix_to_filetime((time_t)it->mtime, 0) : 0ull;
    wr32(dst_va + 0u,  it->attrs);
    wr64(dst_va + 4u,  ft);
    wr64(dst_va + 12u, ft);
    wr64(dst_va + 20u, ft);
    wr32(dst_va + 28u, (uint32_t)(it->size >> 32));
    wr32(dst_va + 32u, (uint32_t)(it->size & 0xFFFFFFFFu));
    snprintf((char *)GTA4_PTR(dst_va + 44u), 260, "%s", it->name);
}

static void fill_find_data_item_w(uint32_t dst_va, const kobj_find_item_t *it) {
    memset(GTA4_PTR(dst_va), 0, 592);
    uint64_t ft = it->mtime ? unix_to_filetime((time_t)it->mtime, 0) : 0ull;
    wr32(dst_va + 0u,  it->attrs);
    wr64(dst_va + 4u,  ft);
    wr64(dst_va + 12u, ft);
    wr64(dst_va + 20u, ft);
    wr32(dst_va + 28u, (uint32_t)(it->size >> 32));
    wr32(dst_va + 32u, (uint32_t)(it->size & 0xFFFFFFFFu));
    gta4_write_wstr_from_utf8(dst_va + 44u, 260u, it->name);
}

static void find_add_item_unique(kobj_t *obj, const char *name, uint32_t attrs, uint64_t size, uint64_t mtime) {
    if (!name || !name[0]) return;
    char lower[260];
    size_t i = 0u;
    for (; name[i] && i + 1u < sizeof(lower); ++i) {
        unsigned char ch = (unsigned char)name[i];
        lower[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : (char)ch;
    }
    lower[i] = '\0';

    for (uint32_t k = 0u; k < obj->u.find.count; ++k) {
        if (strcmp(obj->u.find.items[k].name_lower, lower) == 0) return;
    }
    if (obj->u.find.count >= obj->u.find.cap) {
        uint32_t ncap = obj->u.find.cap ? (obj->u.find.cap * 2u) : 32u;
        kobj_find_item_t *nitems = (kobj_find_item_t *)realloc(obj->u.find.items, (size_t)ncap * sizeof(kobj_find_item_t));
        if (!nitems) return;
        obj->u.find.items = nitems;
        obj->u.find.cap   = ncap;
    }
    kobj_find_item_t *it = &obj->u.find.items[obj->u.find.count++];
    snprintf(it->name, sizeof(it->name), "%s", name);
    snprintf(it->name_lower, sizeof(it->name_lower), "%s", lower);
    it->attrs = attrs;
    it->size  = size;
    it->mtime = mtime;
}

static void find_scan_dir(kobj_t *obj, const char *dir_host, const char *pat_part, int *any_source) {
    DIR *d = opendir(dir_host);
    if (!d) return;
    *any_source = 1;
    struct dirent *ent;
    int hide_sidecars = (strcmp(pat_part, "*") == 0);
    while ((ent = readdir(d)) != NULL) {
        if (hide_sidecars && is_atomic_sidecar_name(ent->d_name)) continue;
        if (fnmatch(pat_part, ent->d_name, FNM_CASEFOLD) == 0) {
            char full[1280];
            struct stat st;
            uint32_t attrs = 0x80u;
            uint64_t fsz = 0ull, mt = 0ull;
            snprintf(full, sizeof(full), "%s/%s", dir_host, ent->d_name);
            if (stat(full, &st) == 0) {
                if (S_ISDIR(st.st_mode)) attrs = 0x10u;
                fsz = (uint64_t)st.st_size;
                mt  = (uint64_t)st.st_mtime;
            }
            find_add_item_unique(obj, ent->d_name, attrs, fsz, mt);
        }
    }
    closedir(d);
}

static int find_collect_matches(kobj_t *obj, const char *wp) {
    char dir_part[1024], pat_part[256], hp[1024];
    const char *sep = strrchr(wp, '\\');
    const char *sep2 = strrchr(wp, '/');
    if (sep2 && (!sep || sep2 > sep)) sep = sep2;
    if (sep) {
        size_t dlen = (size_t)(sep - wp);
        if (dlen >= sizeof(dir_part)) dlen = sizeof(dir_part) - 1u;
        memcpy(dir_part, wp, dlen);
        dir_part[dlen] = '\0';
        snprintf(pat_part, sizeof(pat_part), "%s", sep + 1);
    } else {
        snprintf(dir_part, sizeof(dir_part), ".");
        snprintf(pat_part, sizeof(pat_part), "%s", wp);
    }
    if (strcmp(pat_part, "*.*") == 0) snprintf(pat_part, sizeof(pat_part), "*");

    int any_source = 0;
    int is_abs = 0;
    const char *rel_p = strip_game_prefix_rel(dir_part, &is_abs);
    if (!is_abs && rel_p[0]) {
        char rel_norm[1024];
        size_t k = 0;
        for (; rel_p[k] && k + 1u < sizeof(rel_norm); ++k) {
            rel_norm[k] = (rel_p[k] == '\\') ? '/' : rel_p[k];
        }
        rel_norm[k] = '\0';
        if (is_update_overlay_rel(rel_norm)) {
            char upd_dir[1080], hp_u[1024];
            snprintf(upd_dir, sizeof(upd_dir), "update/%s", rel_norm);
            resolve_case_insensitive(g_game_dir, upd_dir, hp_u, sizeof(hp_u), 0, 1);
            find_scan_dir(obj, hp_u, pat_part, &any_source);
        }
    }

    gta4_win32_resolve_path(dir_part, hp, sizeof(hp), 0);
    find_scan_dir(obj, hp, pat_part, &any_source);
    return any_source;
}

static uint32_t find_first_common(CPU *c, const char *wp, uint32_t data_va, int is_wide) {
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_FIND, &obj);
    if (!obj) {
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        return 0xFFFFFFFFu;
    }
    int any_source = find_collect_matches(obj, wp);
    if (!any_source || obj->u.find.count == 0u) {
        pthread_mutex_lock(&g_htbl_lock);
        kobj_destroy_locked(obj);
        pthread_mutex_unlock(&g_htbl_lock);
        gta4_set_last_error(c, any_source ? GTA4_ERROR_FILE_NOT_FOUND : GTA4_ERROR_PATH_NOT_FOUND);
        return 0xFFFFFFFFu;
    }
    const kobj_find_item_t *it = &obj->u.find.items[0];
    obj->u.find.cursor = 1u;
    if (is_wide) fill_find_data_item_w(data_va, it);
    else         fill_find_data_item_a(data_va, it);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    return h;
}

static void k32_FindFirstFileA(CPU *c) {
    char wp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 2, find_first_common(c, wp, GTA4_ARG(c, 1), 0));
}

static void k32_FindFirstFileW(CPU *c) {
    char wp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 2, find_first_common(c, wp, GTA4_ARG(c, 1), 1));
}

static void k32_FindFirstFileExA(CPU *c) {
    char wp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 6, find_first_common(c, wp, GTA4_ARG(c, 2), 0));
}

static void k32_FindFirstFileExW(CPU *c) {
    char wp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    GTA4_RET_STDCALL(c, 6, find_first_common(c, wp, GTA4_ARG(c, 2), 1));
}

static uint32_t find_next_common(CPU *c, uint32_t h, uint32_t data_va, int is_wide) {
    kobj_t *obj = htbl_acquire(h);
    if (!obj || obj->kind != HOBJ_FIND) {
        if (obj) htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_INVALID_HANDLE);
        return 0u;
    }
    if (obj->u.find.cursor >= obj->u.find.count) {
        htbl_release(obj);
        gta4_set_last_error(c, GTA4_ERROR_NO_MORE_FILES);
        return 0u;
    }
    const kobj_find_item_t *it = &obj->u.find.items[obj->u.find.cursor++];
    if (is_wide) fill_find_data_item_w(data_va, it);
    else         fill_find_data_item_a(data_va, it);
    htbl_release(obj);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    return 1u;
}

static void k32_FindNextFileA(CPU *c) { GTA4_RET_STDCALL(c, 2, find_next_common(c, GTA4_ARG(c, 0), GTA4_ARG(c, 1), 0)); }
static void k32_FindNextFileW(CPU *c) { GTA4_RET_STDCALL(c, 2, find_next_common(c, GTA4_ARG(c, 0), GTA4_ARG(c, 1), 1)); }
static void k32_FindClose(CPU *c)     { k32_CloseHandle(c); }

static void k32_GetCurrentDirectoryW(CPU *c) {
    uint32_t len    = GTA4_ARG(c, 0);
    uint32_t buf_va = GTA4_ARG(c, 1);
    size_t slen = strlen(g_cwd_win);
    if (buf_va && len > slen) {
        size_t n = gta4_write_wstr_from_utf8(buf_va, len, g_cwd_win);
        GTA4_RET_STDCALL(c, 2, (uint32_t)n);
        return;
    }
    GTA4_RET_STDCALL(c, 2, (uint32_t)(slen + 1u));
}

static void k32_GetFullPathNameA(CPU *c) {
    char wp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    uint32_t buflen = GTA4_ARG(c, 1);
    uint32_t buf_va = GTA4_ARG(c, 2);
    uint32_t fp_va  = GTA4_ARG(c, 3);
    char full[1024];
    if (isalpha((unsigned char)wp[0]) && wp[1] == ':') snprintf(full, sizeof(full), "%s", wp);
    else snprintf(full, sizeof(full), "%s\\%s", g_cwd_win, wp);
    size_t len = strlen(full);
    if (buf_va && buflen > len) {
        memcpy(GTA4_PTR(buf_va), full, len + 1u);
        if (fp_va) {
            char *last = strrchr(full, '\\');
            wr32(fp_va, last ? (buf_va + (uint32_t)(last - full + 1)) : buf_va);
        }
        GTA4_RET_STDCALL(c, 4, (uint32_t)len);
        return;
    }
    GTA4_RET_STDCALL(c, 4, (uint32_t)(len + 1u));
}

static void k32_GetFullPathNameW(CPU *c) {
    char wp[1024];
    gta4_read_wstr_utf8(GTA4_ARG(c, 0), wp, sizeof(wp));
    uint32_t buflen = GTA4_ARG(c, 1);
    uint32_t buf_va = GTA4_ARG(c, 2);
    uint32_t fp_va  = GTA4_ARG(c, 3);
    char full[1024];
    if (isalpha((unsigned char)wp[0]) && wp[1] == ':') snprintf(full, sizeof(full), "%s", wp);
    else snprintf(full, sizeof(full), "%s\\%s", g_cwd_win, wp);
    size_t len = strlen(full);
    if (buf_va && buflen > len) {
        size_t n = gta4_write_wstr_from_utf8(buf_va, buflen, full);
        if (fp_va) {
            char *last = strrchr(full, '\\');
            uint32_t off = last ? (uint32_t)(last - full + 1) : 0u;
            wr32(fp_va, buf_va + off * 2u);
        }
        GTA4_RET_STDCALL(c, 4, (uint32_t)n);
        return;
    }
    GTA4_RET_STDCALL(c, 4, (uint32_t)(len + 1u));
}

static void k32_GetDriveTypeW(CPU *c) { GTA4_RET_STDCALL(c, 1, 3u); } /* DRIVE_FIXED */

static void k32_GetDiskFreeSpaceExA(CPU *c) {
    uint32_t dir_va   = GTA4_ARG(c, 0);
    uint32_t avail_va = GTA4_ARG(c, 1);
    uint32_t total_va = GTA4_ARG(c, 2);
    uint32_t free_va  = GTA4_ARG(c, 3);

    char wp[1024], hp[1024];
    if (dir_va) {
        gta4_read_cstr(dir_va, wp, sizeof(wp));
        gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (getenv("GTA4_TRACE_FILES")) {
        fprintf(stderr, "[VFS] GetFileAttributes('%s') -> '%s'\n", wp, hp);
    }
    } else {
        snprintf(hp, sizeof(hp), "%s", g_game_writable_dir);
    }
    uint64_t avail_b = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t total_b = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t free_b  = avail_b;
    struct statvfs sv;
    if (statvfs(hp, &sv) == 0) {
        avail_b = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        total_b = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
        free_b  = (uint64_t)sv.f_bfree  * (uint64_t)sv.f_frsize;
    }
    if (avail_va) wr64(avail_va, avail_b);
    if (total_va) wr64(total_va, total_b);
    if (free_va)  wr64(free_va,  free_b);
    GTA4_RET_STDCALL(c, 4, 1u);
}

/* ============================================================================
 * Time, Console, Pipe, Codepage / NLS / String Conversion
 * ============================================================================ */
static void k32_QueryPerformanceFrequency(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) wr64(va, 10000000ULL);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void k32_QueryPerformanceCounter(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ticks = (uint64_t)ts.tv_sec * 10000000ULL + (uint64_t)(ts.tv_nsec / 100ULL);
    if (va) wr64(va, ticks);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void write_system_time(uint32_t va, const struct tm *t, uint16_t ms) {
    if (!va || !t) return;
    wr16(va + 0u,  (uint16_t)(t->tm_year + 1900));
    wr16(va + 2u,  (uint16_t)(t->tm_mon + 1));
    wr16(va + 4u,  (uint16_t)t->tm_wday);
    wr16(va + 6u,  (uint16_t)t->tm_mday);
    wr16(va + 8u,  (uint16_t)t->tm_hour);
    wr16(va + 10u, (uint16_t)t->tm_min);
    wr16(va + 12u, (uint16_t)t->tm_sec);
    wr16(va + 14u, ms);
}

static void k32_GetSystemTime(CPU *c) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t;
    gmtime_r(&ts.tv_sec, &t);
    write_system_time(GTA4_ARG(c, 0), &t, (uint16_t)(ts.tv_nsec / 1000000L));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_GetLocalTime(CPU *c) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t;
    localtime_r(&ts.tv_sec, &t);
    write_system_time(GTA4_ARG(c, 0), &t, (uint16_t)(ts.tv_nsec / 1000000L));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_GetSystemTimeAsFileTime(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (va) wr64(va, unix_to_filetime(ts.tv_sec, ts.tv_nsec));
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void k32_FileTimeToLocalFileTime(CPU *c) {
    uint32_t in_va  = GTA4_ARG(c, 0);
    uint32_t out_va = GTA4_ARG(c, 1);
    if (in_va && out_va) wr64(out_va, rd64(in_va));
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_FileTimeToSystemTime(CPU *c) {
    uint32_t ft_va = GTA4_ARG(c, 0);
    uint32_t st_va = GTA4_ARG(c, 1);
    if (!ft_va || !st_va) { GTA4_RET_STDCALL(c, 2, 0u); return; }
    uint64_t ft = rd64(ft_va);
    const uint64_t EPOCH_DIFF = 11644473600ULL;
    uint64_t sec_total = ft / 10000000ULL;
    time_t ux = (sec_total > EPOCH_DIFF) ? (time_t)(sec_total - EPOCH_DIFF) : 0;
    struct tm t;
    gmtime_r(&ux, &t);
    write_system_time(st_va, &t, (uint16_t)((ft % 10000000ULL) / 10000ULL));
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_GetTimeZoneInformation(CPU *c) {
    uint32_t va = GTA4_ARG(c, 0);
    if (va) memset(GTA4_PTR(va), 0, 172);
    GTA4_RET_STDCALL(c, 1, 0u); /* TIME_ZONE_ID_UNKNOWN */
}

static void k32_GetTimeFormatA(CPU *c) {
    uint32_t st_va  = GTA4_ARG(c, 2);
    uint32_t buf_va = GTA4_ARG(c, 4);
    int32_t  cap    = (int32_t)GTA4_ARG(c, 5);
    uint16_t hh = 12, mm = 0, ss = 0;
    if (st_va) { hh = rd16(st_va + 8u); mm = rd16(st_va + 10u); ss = rd16(st_va + 12u); }
    else {
        time_t now = time(NULL);
        struct tm t; localtime_r(&now, &t);
        hh = (uint16_t)t.tm_hour; mm = (uint16_t)t.tm_min; ss = (uint16_t)t.tm_sec;
    }
    char out[32];
    int n = snprintf(out, sizeof(out), "%02u:%02u:%02u", hh, mm, ss);
    size_t need = (size_t)n + 1u;
    if (buf_va && cap >= (int32_t)need) memcpy(GTA4_PTR(buf_va), out, need);
    GTA4_RET_STDCALL(c, 6, (uint32_t)need);
}

static void k32_GetTimeFormatW(CPU *c) {
    uint32_t st_va  = GTA4_ARG(c, 2);
    uint32_t buf_va = GTA4_ARG(c, 4);
    int32_t  cap    = (int32_t)GTA4_ARG(c, 5);
    uint16_t hh = 12, mm = 0, ss = 0;
    if (st_va) { hh = rd16(st_va + 8u); mm = rd16(st_va + 10u); ss = rd16(st_va + 12u); }
    else {
        time_t now = time(NULL);
        struct tm t; localtime_r(&now, &t);
        hh = (uint16_t)t.tm_hour; mm = (uint16_t)t.tm_min; ss = (uint16_t)t.tm_sec;
    }
    char out[32];
    int n = snprintf(out, sizeof(out), "%02u:%02u:%02u", hh, mm, ss);
    size_t need = (size_t)n + 1u;
    if (buf_va && cap >= (int32_t)need) (void)gta4_write_wstr_from_utf8(buf_va, (size_t)cap, out);
    GTA4_RET_STDCALL(c, 6, (uint32_t)need);
}

static void k32_GetDateFormatA(CPU *c) {
    uint32_t st_va  = GTA4_ARG(c, 2);
    uint32_t buf_va = GTA4_ARG(c, 4);
    int32_t  cap    = (int32_t)GTA4_ARG(c, 5);
    uint16_t yy = 2026, mo = 1, dd = 1;
    if (st_va) { yy = rd16(st_va + 0u); mo = rd16(st_va + 2u); dd = rd16(st_va + 6u); }
    else {
        time_t now = time(NULL);
        struct tm t; localtime_r(&now, &t);
        yy = (uint16_t)(t.tm_year + 1900); mo = (uint16_t)(t.tm_mon + 1); dd = (uint16_t)t.tm_mday;
    }
    char out[32];
    int n = snprintf(out, sizeof(out), "%04u-%02u-%02u", yy, mo, dd);
    size_t need = (size_t)n + 1u;
    if (buf_va && cap >= (int32_t)need) memcpy(GTA4_PTR(buf_va), out, need);
    GTA4_RET_STDCALL(c, 6, (uint32_t)need);
}

static void k32_GetDateFormatW(CPU *c) {
    uint32_t st_va  = GTA4_ARG(c, 2);
    uint32_t buf_va = GTA4_ARG(c, 4);
    int32_t  cap    = (int32_t)GTA4_ARG(c, 5);
    uint16_t yy = 2026, mo = 1, dd = 1;
    if (st_va) { yy = rd16(st_va + 0u); mo = rd16(st_va + 2u); dd = rd16(st_va + 6u); }
    else {
        time_t now = time(NULL);
        struct tm t; localtime_r(&now, &t);
        yy = (uint16_t)(t.tm_year + 1900); mo = (uint16_t)(t.tm_mon + 1); dd = (uint16_t)t.tm_mday;
    }
    char out[32];
    int n = snprintf(out, sizeof(out), "%04u-%02u-%02u", yy, mo, dd);
    size_t need = (size_t)n + 1u;
    if (buf_va && cap >= (int32_t)need) (void)gta4_write_wstr_from_utf8(buf_va, (size_t)cap, out);
    GTA4_RET_STDCALL(c, 6, (uint32_t)need);
}

static void k32_GetSystemTimes(CPU *c) {
    uint32_t idle_va = GTA4_ARG(c, 0);
    uint32_t kern_va = GTA4_ARG(c, 1);
    uint32_t user_va = GTA4_ARG(c, 2);
    struct timespec wall_ts, proc_ts;
    clock_gettime(CLOCK_MONOTONIC, &wall_ts);
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &proc_ts);
    uint64_t wall_ticks = (uint64_t)wall_ts.tv_sec * 10000000ULL + (uint64_t)(wall_ts.tv_nsec / 100ULL);
    uint64_t proc_ticks = (uint64_t)proc_ts.tv_sec * 10000000ULL + (uint64_t)(proc_ts.tv_nsec / 100ULL);
    uint64_t total_ticks = wall_ticks * 8ull;
    if (proc_ticks > total_ticks) proc_ticks = total_ticks;
    uint64_t idle_ticks = total_ticks - proc_ticks;
    uint64_t kern_ticks = idle_ticks + (proc_ticks / 4ull);
    uint64_t user_ticks = proc_ticks - (proc_ticks / 4ull);
    if (idle_va) wr64(idle_va, idle_ticks);
    if (kern_va) wr64(kern_va, kern_ticks);
    if (user_va) wr64(user_va, user_ticks);
    GTA4_RET_STDCALL(c, 3, 1u);
}

static void k32_GetStdHandle(CPU *c) {
    int32_t std_id = (int32_t)GTA4_ARG(c, 0);
    if (std_id == -10) GTA4_RET_STDCALL(c, 1, g_std_handles[0]);
    else if (std_id == -11) GTA4_RET_STDCALL(c, 1, g_std_handles[1]);
    else if (std_id == -12) GTA4_RET_STDCALL(c, 1, g_std_handles[2]);
    else GTA4_RET_STDCALL(c, 1, 0xFFFFFFFFu);
}

static void k32_SetStdHandle(CPU *c) {
    int32_t std_id = (int32_t)GTA4_ARG(c, 0);
    uint32_t h = GTA4_ARG(c, 1);
    if (std_id == -10) g_std_handles[0] = h;
    else if (std_id == -11) g_std_handles[1] = h;
    else if (std_id == -12) g_std_handles[2] = h;
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_GetConsoleMode(CPU *c) {
    uint32_t mode_va = GTA4_ARG(c, 1);
    if (mode_va) wr32(mode_va, 0x0007u);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void k32_GetConsoleCP(CPU *c) { GTA4_RET_STDCALL(c, 0, 65001u); }

static void k32_ReadConsoleW(CPU *c) {
    uint32_t read_va = GTA4_ARG(c, 3);
    if (read_va) wr32(read_va, 0u);
    GTA4_RET_STDCALL(c, 5, 0u);
}

static void k32_WriteConsoleW(CPU *c) {
    uint32_t buf_va  = GTA4_ARG(c, 1);
    uint32_t nchars  = GTA4_ARG(c, 2);
    uint32_t writ_va = GTA4_ARG(c, 3);
    if (buf_va && nchars > 0u) {
        char tmp[1024];
        size_t lim = nchars < 511u ? nchars : 511u;
        size_t o = 0u;
        for (size_t i = 0u; i < lim; ++i) {
            uint16_t ch = rd16(buf_va + (uint32_t)(i * 2u));
            tmp[o++] = (ch < 0x80u) ? (char)ch : '?';
        }
        tmp[o] = '\0';
        fputs(tmp, stderr);
    }
    if (writ_va) wr32(writ_va, nchars);
    GTA4_RET_STDCALL(c, 5, 1u);
}

static void k32_PeekNamedPipe(CPU *c) {
    uint32_t avail_va = GTA4_ARG(c, 4);
    if (avail_va) wr32(avail_va, 0u);
    gta4_set_last_error(c, GTA4_ERROR_BROKEN_PIPE);
    GTA4_RET_STDCALL(c, 6, 0u);
}

static void k32_GetACP(CPU *c)               { GTA4_RET_STDCALL(c, 0, 1252u); }
static void k32_GetOEMCP(CPU *c)             { GTA4_RET_STDCALL(c, 0, 437u); }
static void k32_IsValidCodePage(CPU *c)      { GTA4_RET_STDCALL(c, 1, 1u); }
static void k32_GetUserDefaultUILanguage(CPU *c) { GTA4_RET_STDCALL(c, 0, 0x0409u); }
static void k32_AreFileApisANSI(CPU *c)      { GTA4_RET_STDCALL(c, 0, 1u); }

static const uint16_t kCp1252Ext[32] = {
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x0000, 0x017D, 0x0000,
    0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178
};

static uint32_t resolve_cp(uint32_t cp) {
    if (cp == 0u || cp == 3u) return 1252u;
    if (cp == 1u || cp == 2u) return 437u;
    return cp;
}

static void k32_GetCPInfo(CPU *c) {
    uint32_t cp = resolve_cp(GTA4_ARG(c, 0));
    uint32_t va = GTA4_ARG(c, 1);
    if (!va) { GTA4_RET_STDCALL(c, 2, 0u); return; }
    memset(GTA4_PTR(va), 0, 20);
    wr32(va + 0u, (cp == 65001u) ? 4u : 1u);
    wr8(va + 4u, (uint8_t)'?');
    GTA4_RET_STDCALL(c, 2, 1u);
}

static size_t mb_to_utf16_decode(uint32_t cp, uint32_t src_va, size_t blen,
                                 uint32_t dst_va, size_t dst_cap) {
    size_t out_n = 0u;
    size_t i = 0u;
    while (i < blen) {
        uint8_t b0 = rd8(src_va + (uint32_t)i);
        if (cp == 65001u) {
            uint32_t code = 0xFFFDu;
            if (b0 < 0x80u) {
                code = b0; i += 1u;
            } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < blen) {
                code = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(rd8(src_va + (uint32_t)i + 1u) & 0x3Fu);
                i += 2u;
            } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < blen) {
                code = ((uint32_t)(b0 & 0x0Fu) << 12) |
                       ((uint32_t)(rd8(src_va + (uint32_t)i + 1u) & 0x3Fu) << 6) |
                       (uint32_t)(rd8(src_va + (uint32_t)i + 2u) & 0x3Fu);
                i += 3u;
            } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < blen) {
                code = ((uint32_t)(b0 & 0x07u) << 18) |
                       ((uint32_t)(rd8(src_va + (uint32_t)i + 1u) & 0x3Fu) << 12) |
                       ((uint32_t)(rd8(src_va + (uint32_t)i + 2u) & 0x3Fu) << 6) |
                       (uint32_t)(rd8(src_va + (uint32_t)i + 3u) & 0x3Fu);
                i += 4u;
            } else {
                i += 1u;
            }
            if (code <= 0xFFFFu) {
                if (dst_va && out_n < dst_cap) wr16(dst_va + (uint32_t)(out_n * 2u), (uint16_t)code);
                out_n += 1u;
            } else {
                uint32_t v = code - 0x10000u;
                if (dst_va && out_n + 1u < dst_cap) {
                    wr16(dst_va + (uint32_t)(out_n * 2u), (uint16_t)(0xD800u + (v >> 10)));
                    wr16(dst_va + (uint32_t)((out_n + 1u) * 2u), (uint16_t)(0xDC00u + (v & 0x3FFu)));
                }
                out_n += 2u;
            }
        } else {
            uint16_t wc = b0;
            if (cp == 1252u && b0 >= 0x80u && b0 <= 0x9Fu && kCp1252Ext[b0 - 0x80u] != 0u) {
                wc = kCp1252Ext[b0 - 0x80u];
            }
            if (dst_va && out_n < dst_cap) wr16(dst_va + (uint32_t)(out_n * 2u), wc);
            out_n += 1u;
            i += 1u;
        }
    }
    return out_n;
}

static void k32_MultiByteToWideChar(CPU *c) {
    uint32_t cp     = resolve_cp(GTA4_ARG(c, 0));
    uint32_t src_va = GTA4_ARG(c, 2);
    int32_t  cb_mb  = (int32_t)GTA4_ARG(c, 3);
    uint32_t dst_va = GTA4_ARG(c, 4);
    int32_t  cch_wc = (int32_t)GTA4_ARG(c, 5);

    if (!src_va || cch_wc < 0) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 6, 0u);
        return;
    }
    size_t blen = 0u;
    if (cb_mb < 0) {
        while (rd8(src_va + (uint32_t)blen) != 0u) blen++;
        blen++;
    } else {
        blen = (size_t)cb_mb;
    }

    size_t need = mb_to_utf16_decode(cp, src_va, blen, 0u, 0u);
    if (cch_wc == 0 || !dst_va) {
        gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
        GTA4_RET_STDCALL(c, 6, (uint32_t)need);
        return;
    }
    if (need > (size_t)cch_wc) {
        (void)mb_to_utf16_decode(cp, src_va, blen, dst_va, (size_t)cch_wc);
        gta4_set_last_error(c, GTA4_ERROR_INSUFFICIENT_BUFFER);
        GTA4_RET_STDCALL(c, 6, 0u);
        return;
    }
    size_t written = mb_to_utf16_decode(cp, src_va, blen, dst_va, (size_t)cch_wc);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 6, (uint32_t)written);
}

static size_t utf16_to_mb_encode(uint32_t cp, uint32_t src_va, size_t wlen,
                                 uint32_t dst_va, size_t dst_cap, uint8_t def_ch,
                                 int *out_used_def) {
    size_t out_n = 0u;
    size_t i = 0u;
    int used_def = 0;
    while (i < wlen) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2u));
        if (cp == 65001u) {
            uint32_t code = ch;
            if (ch >= 0xD800u && ch <= 0xDBFFu && i + 1u < wlen) {
                uint16_t lo = rd16(src_va + (uint32_t)((i + 1u) * 2u));
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    code = 0x10000u + (((uint32_t)(ch - 0xD800u) << 10) | (uint32_t)(lo - 0xDC00u));
                    i += 1u;
                }
            }
            if (code < 0x80u) {
                if (dst_va && out_n + 1u <= dst_cap) wr8(dst_va + (uint32_t)out_n, (uint8_t)code);
                out_n += 1u;
            } else if (code < 0x800u) {
                if (dst_va && out_n + 2u <= dst_cap) {
                    wr8(dst_va + (uint32_t)out_n, (uint8_t)(0xC0u | (code >> 6)));
                    wr8(dst_va + (uint32_t)(out_n + 1u), (uint8_t)(0x80u | (code & 0x3Fu)));
                }
                out_n += 2u;
            } else if (code < 0x10000u) {
                if (dst_va && out_n + 3u <= dst_cap) {
                    wr8(dst_va + (uint32_t)out_n, (uint8_t)(0xE0u | (code >> 12)));
                    wr8(dst_va + (uint32_t)(out_n + 1u), (uint8_t)(0x80u | ((code >> 6) & 0x3Fu)));
                    wr8(dst_va + (uint32_t)(out_n + 2u), (uint8_t)(0x80u | (code & 0x3Fu)));
                }
                out_n += 3u;
            } else {
                if (dst_va && out_n + 4u <= dst_cap) {
                    wr8(dst_va + (uint32_t)out_n, (uint8_t)(0xF0u | (code >> 18)));
                    wr8(dst_va + (uint32_t)(out_n + 1u), (uint8_t)(0x80u | ((code >> 12) & 0x3Fu)));
                    wr8(dst_va + (uint32_t)(out_n + 2u), (uint8_t)(0x80u | ((code >> 6) & 0x3Fu)));
                    wr8(dst_va + (uint32_t)(out_n + 3u), (uint8_t)(0x80u | (code & 0x3Fu)));
                }
                out_n += 4u;
            }
            i += 1u;
        } else {
            uint8_t b = def_ch;
            if (ch < 0x100u && (cp != 1252u || ch < 0x80u || ch >= 0xA0u)) {
                b = (uint8_t)ch;
            } else if (cp == 1252u) {
                int found = 0;
                for (int k = 0; k < 32; ++k) {
                    if (kCp1252Ext[k] == ch) { b = (uint8_t)(0x80 + k); found = 1; break; }
                }
                if (!found) used_def = 1;
            } else {
                used_def = 1;
            }
            if (dst_va && out_n + 1u <= dst_cap) wr8(dst_va + (uint32_t)out_n, b);
            out_n += 1u;
            i += 1u;
        }
    }
    if (out_used_def) *out_used_def = used_def;
    return out_n;
}

static void k32_WideCharToMultiByte(CPU *c) {
    uint32_t cp      = resolve_cp(GTA4_ARG(c, 0));
    uint32_t src_va  = GTA4_ARG(c, 2);
    int32_t  cch_wc  = (int32_t)GTA4_ARG(c, 3);
    uint32_t dst_va  = GTA4_ARG(c, 4);
    int32_t  cb_mb   = (int32_t)GTA4_ARG(c, 5);
    uint32_t def_va  = GTA4_ARG(c, 6);
    uint32_t used_va = GTA4_ARG(c, 7);

    if (used_va) wr32(used_va, 0u);
    if (!src_va || cb_mb < 0) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 8, 0u);
        return;
    }
    uint8_t def_ch = (def_va && rd8(def_va) != 0u) ? rd8(def_va) : (uint8_t)'?';
    size_t wlen = 0u;
    if (cch_wc < 0) {
        while (rd16(src_va + (uint32_t)(wlen * 2u)) != 0u) wlen++;
        wlen++;
    } else {
        wlen = (size_t)cch_wc;
    }

    int used_def = 0;
    size_t need = utf16_to_mb_encode(cp, src_va, wlen, 0u, 0u, def_ch, &used_def);
    if (cb_mb == 0 || !dst_va) {
        if (used_va && cp != 65001u) wr32(used_va, (uint32_t)used_def);
        gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
        GTA4_RET_STDCALL(c, 8, (uint32_t)need);
        return;
    }
    if (need > (size_t)cb_mb) {
        (void)utf16_to_mb_encode(cp, src_va, wlen, dst_va, (size_t)cb_mb, def_ch, &used_def);
        if (used_va && cp != 65001u) wr32(used_va, (uint32_t)used_def);
        gta4_set_last_error(c, GTA4_ERROR_INSUFFICIENT_BUFFER);
        GTA4_RET_STDCALL(c, 8, 0u);
        return;
    }
    size_t written = utf16_to_mb_encode(cp, src_va, wlen, dst_va, (size_t)cb_mb, def_ch, &used_def);
    if (used_va && cp != 65001u) wr32(used_va, (uint32_t)used_def);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 8, (uint32_t)written);
}

static void k32_GetStringTypeW(CPU *c) {
    uint32_t info_type = GTA4_ARG(c, 0);
    uint32_t src_va    = GTA4_ARG(c, 1);
    int32_t  cch       = (int32_t)GTA4_ARG(c, 2);
    uint32_t out_va    = GTA4_ARG(c, 3);
    if (!src_va || !out_va) { GTA4_RET_STDCALL(c, 4, 0u); return; }
    size_t len = 0u;
    if (cch < 0) {
        while (rd16(src_va + (uint32_t)(len * 2u)) != 0u) len++;
        len++;
    } else {
        len = (size_t)cch;
    }
    for (size_t i = 0u; i < len; ++i) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2u));
        uint16_t ct = 0u;
        if (info_type == 1u) {
            if (ch < 128u) {
                int ic = (int)ch;
                if (isupper(ic)) ct |= 0x0001u;
                if (islower(ic)) ct |= 0x0002u;
                if (isdigit(ic)) ct |= 0x0004u;
                if (isspace(ic)) ct |= 0x0008u;
                if (ispunct(ic)) ct |= 0x0010u;
                if (iscntrl(ic)) ct |= 0x0020u;
                if (ic == ' ' || ic == '\t') ct |= 0x0040u;
                if (isxdigit(ic)) ct |= 0x0080u;
                if (isalpha(ic)) ct |= 0x0100u;
            } else {
                ct |= 0x0100u;
            }
        }
        wr16(out_va + (uint32_t)(i * 2u), ct);
    }
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void k32_LCMapStringW(CPU *c) {
    uint32_t flags   = GTA4_ARG(c, 1);
    uint32_t src_va  = GTA4_ARG(c, 2);
    int32_t  cch_src = (int32_t)GTA4_ARG(c, 3);
    uint32_t dst_va  = GTA4_ARG(c, 4);
    int32_t  cch_dst = (int32_t)GTA4_ARG(c, 5);
    if (!src_va) { GTA4_RET_STDCALL(c, 6, 0u); return; }
    size_t len = 0u;
    if (cch_src < 0) {
        while (rd16(src_va + (uint32_t)(len * 2u)) != 0u) len++;
        len++;
    } else {
        len = (size_t)cch_src;
    }
    if (cch_dst == 0 || !dst_va) { GTA4_RET_STDCALL(c, 6, (uint32_t)len); return; }
    size_t n = len < (size_t)cch_dst ? len : (size_t)cch_dst;
    for (size_t i = 0u; i < n; ++i) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2u));
        if (ch < 128u) {
            if (flags & 0x00000100u) ch = (uint16_t)tolower((int)ch);
            if (flags & 0x00000200u) ch = (uint16_t)toupper((int)ch);
        }
        wr16(dst_va + (uint32_t)(i * 2u), ch);
    }
    GTA4_RET_STDCALL(c, 6, (uint32_t)n);
}

static void k32_CompareStringW(CPU *c) {
    uint32_t flags = GTA4_ARG(c, 1);
    uint32_t s1_va = GTA4_ARG(c, 2);
    int32_t  cch1  = (int32_t)GTA4_ARG(c, 3);
    uint32_t s2_va = GTA4_ARG(c, 4);
    int32_t  cch2  = (int32_t)GTA4_ARG(c, 5);
    if (!s1_va || !s2_va) { GTA4_RET_STDCALL(c, 6, 0u); return; }

    size_t l1 = 0u, l2 = 0u;
    if (cch1 < 0) { while (rd16(s1_va + (uint32_t)(l1 * 2u)) != 0u) l1++; } else l1 = (size_t)cch1;
    if (cch2 < 0) { while (rd16(s2_va + (uint32_t)(l2 * 2u)) != 0u) l2++; } else l2 = (size_t)cch2;

    int nocase = (flags & 0x00000001u) != 0u; /* NORM_IGNORECASE */
    size_t m = l1 < l2 ? l1 : l2;
    for (size_t i = 0u; i < m; ++i) {
        uint16_t a = rd16(s1_va + (uint32_t)(i * 2u));
        uint16_t b = rd16(s2_va + (uint32_t)(i * 2u));
        if (nocase) {
            if (a < 128u) a = (uint16_t)tolower((int)a);
            if (b < 128u) b = (uint16_t)tolower((int)b);
        }
        if (a < b) { GTA4_RET_STDCALL(c, 6, 1u); return; } /* CSTR_LESS_THAN */
        if (a > b) { GTA4_RET_STDCALL(c, 6, 3u); return; } /* CSTR_GREATER_THAN */
    }
    if (l1 < l2) GTA4_RET_STDCALL(c, 6, 1u);
    else if (l1 > l2) GTA4_RET_STDCALL(c, 6, 3u);
    else GTA4_RET_STDCALL(c, 6, 2u); /* CSTR_EQUAL */
}

static void k32_FoldStringW(CPU *c) {
    uint32_t src_va  = GTA4_ARG(c, 1);
    int32_t  cch_src = (int32_t)GTA4_ARG(c, 2);
    uint32_t dst_va  = GTA4_ARG(c, 3);
    int32_t  cch_dst = (int32_t)GTA4_ARG(c, 4);
    if (!src_va) { GTA4_RET_STDCALL(c, 5, 0u); return; }
    size_t len = 0u;
    if (cch_src < 0) {
        while (rd16(src_va + (uint32_t)(len * 2u)) != 0u) len++;
        len++;
    } else {
        len = (size_t)cch_src;
    }
    if (cch_dst == 0 || !dst_va) { GTA4_RET_STDCALL(c, 5, (uint32_t)len); return; }
    size_t n = len < (size_t)cch_dst ? len : (size_t)cch_dst;
    for (size_t i = 0u; i < n; ++i) {
        wr16(dst_va + (uint32_t)(i * 2u), rd16(src_va + (uint32_t)(i * 2u)));
    }
    GTA4_RET_STDCALL(c, 5, (uint32_t)n);
}

/* ============================================================================
 * Registration of all 167 KERNEL32.dll imports of GTAIV.exe
 * ============================================================================ */
void gta4_register_kernel32_shims(void) {
#define REG_K32(fn) gta4_register_import("KERNEL32.dll", #fn, k32_##fn)
    REG_K32(AreFileApisANSI);
    REG_K32(CloseHandle);
    REG_K32(CompareStringW);
    REG_K32(CopyFileA);
    REG_K32(CreateDirectoryA);
    REG_K32(CreateDirectoryW);
    REG_K32(CreateEventA);
    REG_K32(CreateFileA);
    REG_K32(CreateFileMappingA);
    REG_K32(CreateFileW);
    REG_K32(CreateMutexA);
    REG_K32(CreateProcessA);
    REG_K32(CreateSemaphoreA);
    REG_K32(CreateThread);
    REG_K32(DecodePointer);
    REG_K32(DeleteCriticalSection);
    REG_K32(DeleteFileA);
    REG_K32(DeleteFileW);
    REG_K32(EncodePointer);
    REG_K32(EnterCriticalSection);
    REG_K32(ExitProcess);
    REG_K32(ExpandEnvironmentStringsA);
    REG_K32(FileTimeToLocalFileTime);
    REG_K32(FileTimeToSystemTime);
    REG_K32(FindClose);
    REG_K32(FindFirstFileA);
    REG_K32(FindFirstFileExA);
    REG_K32(FindFirstFileExW);
    REG_K32(FindFirstFileW);
    REG_K32(FindNextFileA);
    REG_K32(FindNextFileW);
    REG_K32(FlushFileBuffers);
    REG_K32(FoldStringW);
    REG_K32(FormatMessageA);
    REG_K32(FreeEnvironmentStringsW);
    REG_K32(FreeLibrary);
    REG_K32(GetACP);
    REG_K32(GetCPInfo);
    REG_K32(GetCommandLineA);
    REG_K32(GetCommandLineW);
    REG_K32(GetConsoleCP);
    REG_K32(GetConsoleMode);
    REG_K32(GetCurrentDirectoryW);
    REG_K32(GetCurrentProcess);
    REG_K32(GetCurrentProcessId);
    REG_K32(GetCurrentThread);
    REG_K32(GetCurrentThreadId);
    REG_K32(GetDateFormatA);
    REG_K32(GetDateFormatW);
    REG_K32(GetDiskFreeSpaceExA);
    REG_K32(GetDriveTypeW);
    REG_K32(GetEnvironmentStringsW);
    REG_K32(GetFileAttributesA);
    REG_K32(GetFileAttributesExW);
    REG_K32(GetFileAttributesW);
    REG_K32(GetFileInformationByHandle);
    REG_K32(GetFileSizeEx);
    REG_K32(GetFileType);
    REG_K32(GetFullPathNameA);
    REG_K32(GetFullPathNameW);
    REG_K32(GetLastError);
    REG_K32(GetLocalTime);
    REG_K32(GetModuleFileNameA);
    REG_K32(GetModuleFileNameW);
    REG_K32(GetModuleHandleA);
    REG_K32(GetModuleHandleExW);
    REG_K32(GetModuleHandleW);
    REG_K32(GetOEMCP);
    REG_K32(GetOverlappedResult);
    REG_K32(GetProcAddress);
    REG_K32(GetProcessAffinityMask);
    REG_K32(GetProcessHeap);
    REG_K32(GetProcessId);
    REG_K32(GetStartupInfoW);
    REG_K32(GetStdHandle);
    REG_K32(GetStringTypeW);
    REG_K32(GetSystemDirectoryA);
    REG_K32(GetSystemInfo);
    REG_K32(GetSystemTime);
    REG_K32(GetSystemTimeAsFileTime);
    REG_K32(GetSystemTimes);
    REG_K32(GetThreadPriority);
    REG_K32(GetTimeFormatA);
    REG_K32(GetTimeFormatW);
    REG_K32(GetTimeZoneInformation);
    REG_K32(GetUserDefaultUILanguage);
    REG_K32(GetVersionExA);
    REG_K32(GetWindowsDirectoryA);
    REG_K32(GlobalAlloc);
    REG_K32(GlobalFree);
    REG_K32(GlobalMemoryStatus);
    REG_K32(GlobalMemoryStatusEx);
    REG_K32(HeapAlloc);
    REG_K32(HeapFree);
    REG_K32(HeapReAlloc);
    REG_K32(HeapSetInformation);
    REG_K32(HeapSize);
    REG_K32(InitializeCriticalSection);
    REG_K32(InitializeCriticalSectionAndSpinCount);
    REG_K32(InitializeSListHead);
    REG_K32(InterlockedCompareExchange);
    REG_K32(InterlockedDecrement);
    REG_K32(InterlockedExchange);
    REG_K32(InterlockedExchangeAdd);
    REG_K32(InterlockedFlushSList);
    REG_K32(InterlockedIncrement);
    REG_K32(InterlockedPopEntrySList);
    REG_K32(InterlockedPushEntrySList);
    REG_K32(IsDebuggerPresent);
    REG_K32(IsProcessorFeaturePresent);
    REG_K32(IsValidCodePage);
    REG_K32(LCMapStringW);
    REG_K32(LeaveCriticalSection);
    REG_K32(LoadLibraryA);
    REG_K32(LoadLibraryExW);
    REG_K32(LoadLibraryW);
    REG_K32(LocalAlloc);
    REG_K32(LocalFree);
    REG_K32(MapViewOfFile);
    REG_K32(MoveFileA);
    REG_K32(MultiByteToWideChar);
    REG_K32(OpenFile);
    REG_K32(OpenProcess);
    REG_K32(OpenThread);
    REG_K32(OutputDebugStringW);
    REG_K32(PeekNamedPipe);
    REG_K32(QueryPerformanceCounter);
    REG_K32(QueryPerformanceFrequency);
    REG_K32(RaiseException);
    REG_K32(ReadConsoleW);
    REG_K32(ReadFile);
    REG_K32(ReleaseMutex);
    REG_K32(ReleaseSemaphore);
    REG_K32(RemoveDirectoryA);
    REG_K32(ResetEvent);
    REG_K32(ResumeThread);
    REG_K32(RtlUnwind);
    REG_K32(SetEndOfFile);
    REG_K32(SetEnvironmentVariableA);
    REG_K32(SetEvent);
    REG_K32(SetFileAttributesA);
    REG_K32(SetFilePointer);
    REG_K32(SetFilePointerEx);
    REG_K32(SetFileTime);
    REG_K32(SetLastError);
    REG_K32(SetStdHandle);
    REG_K32(SetThreadAffinityMask);
    REG_K32(SetThreadPriority);
    REG_K32(SetThreadPriorityBoost);
    REG_K32(SetUnhandledExceptionFilter);
    REG_K32(Sleep);
    REG_K32(SwitchToThread);
    REG_K32(TerminateProcess);
    REG_K32(TlsAlloc);
    REG_K32(TlsFree);
    REG_K32(TlsGetValue);
    REG_K32(TlsSetValue);
    REG_K32(TryEnterCriticalSection);
    REG_K32(UnhandledExceptionFilter);
    REG_K32(UnmapViewOfFile);
    REG_K32(VirtualAlloc);
    REG_K32(VirtualFree);
    REG_K32(VirtualQuery);
    REG_K32(WaitForMultipleObjects);
    REG_K32(WaitForSingleObject);
    REG_K32(WideCharToMultiByte);
    REG_K32(WriteConsoleW);
    REG_K32(WriteFile);
#undef REG_K32
}
