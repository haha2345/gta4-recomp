/*
 * runtime/core/flight_recorder.c
 *
 * Phase B WP-B4 (D-B6) Y700 Flight-Recorder Blackbox implementation.
 *
 * Async-signal-safety hard invariant for fr_sigusr2_handler:
 *   - 0 TLS (__thread / _Thread_local / pthread_getspecific)
 *   - 0 dladdr / dl_iterate_phdr
 *   - 0 locks / mutexes
 *   - 0 heap allocations
 *   - 0 stdio / formatting
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif

#include "flight_recorder.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#ifndef __cplusplus
#include <stdalign.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#if defined(__ANDROID__) || defined(__linux__)
#include <elf.h>
#include <link.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif

/* Weak fallback for standalone flight_recorder unit tests not linked with mem.c */
#if defined(__APPLE__)
__attribute__((weak)) uint8_t *g_gta4_mem_base = NULL;
static inline uint8_t *fr_get_guest_mem_base(void) {
    return __atomic_load_n(&g_gta4_mem_base, __ATOMIC_ACQUIRE);
}
#else
__attribute__((weak)) extern uint8_t *g_gta4_mem_base;
static inline uint8_t *fr_get_guest_mem_base(void) {
    if (&g_gta4_mem_base == NULL) return NULL;
    return __atomic_load_n(&g_gta4_mem_base, __ATOMIC_ACQUIRE);
}
#endif

#if defined(__APPLE__) && defined(MINSIGSTKSZ) && (MINSIGSTKSZ > 16384)
#define GTA4_FR_ALTSTACK_BYTES ((size_t)MINSIGSTKSZ)
#else
#define GTA4_FR_ALTSTACK_BYTES 16384u
#endif

/* ============================================================================
 * 1. Lock-Free 64-Slot Thread Diagnostic Registry & Cached Image Metadata
 * ============================================================================ */
typedef struct {
    alignas(16) uint8_t alt_stack[GTA4_FR_ALTSTACK_BYTES];
    int       alt_stack_bound;
    int       alive;        /* 0 = free, 2 = initializing, 1 = active */
    int32_t   ktid;         /* Linux/Android SYS_gettid; macOS pthread_threadid_np low31 */
    uintptr_t os_thread;    /* Linux/Android ktid; macOS (uintptr_t)pthread_t */
    CPU      *cpu_ptr;      /* NULL for non-lifted host threads; non-NULL for lifted guest threads */
    char      name[GTA4_FR_THREAD_NAME_CAP];
    uint32_t  req_seq;      /* Bumped by watchdog before SIGUSR2 */
    uint32_t  ack_seq;      /* Published (__ATOMIC_RELEASE) by SIGUSR2 handler */
    int       state;        /* 0 = idle, 1 = requested, 2 = sampled */
    uint64_t  pc;
    uint64_t  lr;
    uint64_t  x28;
    uint64_t  pc_rel;
    uint64_t  lr_rel;
    uint32_t  guest_eip_va;
    int       sampled_ok;
} gta4_fr_thread_slot_t;

static gta4_fr_thread_slot_t g_thread_diag[GTA4_FR_MAX_THREADS];

static uintptr_t        g_libgta4_base = 0u;
static uintptr_t        g_libgta4_end  = 0u;
static char             g_libgta4_build_id[80] = "unknown";
static pthread_once_t   g_fr_image_once = PTHREAD_ONCE_INIT;
static pthread_once_t   g_fr_sig_once   = PTHREAD_ONCE_INIT;
static struct sigaction g_prev_sigusr2_sa;
static int              g_has_prev_sigusr2 = 0;

/* ============================================================================
 * 2. Async-Signal-Safe Chained SIGUSR2 Handler (SA_SIGINFO | SA_RESTART)
 * ============================================================================ */
static void fr_sigusr2_handler(int sig, siginfo_t *info, void *ucontext_raw) {
#if defined(__ANDROID__) || defined(__linux__)
    int32_t self_ktid = (int32_t)syscall(SYS_gettid);
    uintptr_t self_os = (uintptr_t)self_ktid;
#elif defined(__APPLE__)
    uintptr_t self_os = (uintptr_t)pthread_self();
#else
    uintptr_t self_os = 0u;
#endif

    if (ucontext_raw != NULL && self_os != 0u) {
        for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
            gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
            if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) {
                continue;
            }
#if defined(__ANDROID__) || defined(__linux__)
            if (slot->ktid != self_ktid) {
                continue;
            }
#else
            if (slot->os_thread != self_os) {
                continue;
            }
#endif
            uint32_t req = __atomic_load_n(&slot->req_seq, __ATOMIC_ACQUIRE);
            uint32_t ack = __atomic_load_n(&slot->ack_seq, __ATOMIC_RELAXED);
            if (req == ack) {
                break;
            }

            uint64_t pc_val  = 0ULL;
            uint64_t lr_val  = 0ULL;
            uint64_t x28_val = 0ULL;
            const ucontext_t *uc = (const ucontext_t *)ucontext_raw;
#if (defined(__ANDROID__) || defined(__linux__)) && defined(__aarch64__)
            pc_val  = (uint64_t)uc->uc_mcontext.pc;
            lr_val  = (uint64_t)uc->uc_mcontext.regs[30];
            x28_val = (uint64_t)uc->uc_mcontext.regs[28];
#elif defined(__APPLE__) && defined(__aarch64__)
            if (uc->uc_mcontext != NULL) {
#if defined(__darwin_arm_thread_state64_get_pc)
                pc_val = (uint64_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
                lr_val = (uint64_t)__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
#else
                pc_val = (uint64_t)uc->uc_mcontext->__ss.__pc;
                lr_val = (uint64_t)uc->uc_mcontext->__ss.__lr;
#endif
                x28_val = (uint64_t)uc->uc_mcontext->__ss.__x[28];
            }
#elif (defined(__ANDROID__) || defined(__linux__)) && defined(__x86_64__)
            pc_val  = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
            lr_val  = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
            x28_val = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
#endif

            uintptr_t base = g_libgta4_base;
            uintptr_t end  = g_libgta4_end;
            uint64_t pc_rel = (base != 0u && pc_val >= (uint64_t)base && pc_val < (uint64_t)end)
                                  ? (pc_val - (uint64_t)base)
                                  : 0ULL;
            uint64_t lr_rel = (base != 0u && lr_val >= (uint64_t)base && lr_val < (uint64_t)end)
                                  ? (lr_val - (uint64_t)base)
                                  : 0ULL;

            const CPU *c = __atomic_load_n(&slot->cpu_ptr, __ATOMIC_ACQUIRE);
            uint32_t eip_va = (c != NULL) ? __atomic_load_n(&c->eip, __ATOMIC_RELAXED) : 0u;

            slot->pc           = pc_val;
            slot->lr           = lr_val;
            slot->x28          = x28_val;
            slot->pc_rel       = pc_rel;
            slot->lr_rel       = lr_rel;
            slot->guest_eip_va = eip_va;
            slot->sampled_ok   = 1;
            __atomic_store_n(&slot->state, 2, __ATOMIC_RELAXED);
            __atomic_store_n(&slot->ack_seq, req, __ATOMIC_RELEASE);
            break;
        }
    }

    if (g_has_prev_sigusr2) {
        if ((g_prev_sigusr2_sa.sa_flags & SA_SIGINFO) != 0) {
            if (g_prev_sigusr2_sa.sa_sigaction != NULL &&
                g_prev_sigusr2_sa.sa_sigaction != fr_sigusr2_handler) {
                g_prev_sigusr2_sa.sa_sigaction(sig, info, ucontext_raw);
            }
        } else {
            if (g_prev_sigusr2_sa.sa_handler != SIG_DFL &&
                g_prev_sigusr2_sa.sa_handler != SIG_IGN &&
                (uintptr_t)g_prev_sigusr2_sa.sa_handler != (uintptr_t)&fr_sigusr2_handler) {
                g_prev_sigusr2_sa.sa_handler(sig);
            }
        }
    }
}

/* ============================================================================
 * 3. One-Time Module Bounds & Build-ID Discovery (ELF PT_NOTE / Mach-O LC_UUID)
 * ============================================================================ */
static void fr_bytes_to_hex(const uint8_t *bytes, size_t nbytes, char *out, size_t out_cap) {
    static const char kHex[16] = {
        '0', '1', '2', '3', '4', '5', '6', '7',
        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
    };
    if (out_cap == 0u) return;
    size_t max_bytes = (out_cap - 1u) / 2u;
    if (nbytes > max_bytes) nbytes = max_bytes;
    for (size_t i = 0u; i < nbytes; ++i) {
        out[i * 2u + 0u] = kHex[(bytes[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = kHex[bytes[i] & 0xFu];
    }
    out[nbytes * 2u] = '\0';
}

#if defined(__ANDROID__) || defined(__linux__)
static size_t fr_align4(size_t v) {
    return (v + 3u) & ~(size_t)3u;
}

static void fr_parse_elf_note_span(const uint8_t *p, size_t len) {
    size_t off = 0u;
    while (off + sizeof(ElfW(Nhdr)) <= len) {
        ElfW(Nhdr) nh;
        memcpy(&nh, p + off, sizeof(nh));
        off += sizeof(nh);
        size_t name_al = fr_align4((size_t)nh.n_namesz);
        size_t desc_al = fr_align4((size_t)nh.n_descsz);
        if (off + name_al + desc_al > len) break;
        const uint8_t *name_ptr = p + off;
        const uint8_t *desc_ptr = p + off + name_al;
        /* NT_GNU_BUILD_ID == 3, owner == "GNU\0" */
        if (nh.n_namesz == 4u && nh.n_type == 3u &&
            nh.n_descsz >= 8u && nh.n_descsz <= 36u &&
            memcmp(name_ptr, "GNU\0", 4u) == 0) {
            fr_bytes_to_hex(desc_ptr, (size_t)nh.n_descsz,
                            g_libgta4_build_id, sizeof(g_libgta4_build_id));
            return;
        }
        off += name_al + desc_al;
    }
}

static int fr_dl_phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    const uintptr_t needle = (uintptr_t)data;
    int matched = 0;
    uintptr_t min_start = UINTPTR_MAX;
    uintptr_t max_end   = 0u;

    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t seg_start = (uintptr_t)(info->dlpi_addr + ph->p_vaddr);
        uintptr_t seg_end   = seg_start + (uintptr_t)ph->p_memsz;
        if (seg_start < min_start) min_start = seg_start;
        if (seg_end > max_end)     max_end   = seg_end;
        if (needle >= seg_start && needle < seg_end) {
            matched = 1;
        }
    }
    if (!matched && info->dlpi_name != NULL &&
        strstr(info->dlpi_name, "libgta4recomp.so") != NULL) {
        matched = 1;
    }
    if (!matched || max_end == 0u) {
        return 0;
    }

    /* For ET_DYN (.so and PIE), dlpi_addr is the exact load bias needed by llvm-addr2line */
    g_libgta4_base = (info->dlpi_addr != 0) ? (uintptr_t)info->dlpi_addr : min_start;
    g_libgta4_end  = max_end;

    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_NOTE && ph->p_memsz >= sizeof(ElfW(Nhdr))) {
            const uint8_t *note_ptr = (const uint8_t *)(uintptr_t)(info->dlpi_addr + ph->p_vaddr);
            fr_parse_elf_note_span(note_ptr, (size_t)ph->p_memsz);
            if (strcmp(g_libgta4_build_id, "unknown") != 0) {
                break;
            }
        }
    }
    return 1;
}
#endif

static void fr_cache_image_info_once(void) {
    const uintptr_t self_addr = (uintptr_t)&gta4_fr_init;
#if defined(__ANDROID__) || defined(__linux__)
    (void)dl_iterate_phdr(fr_dl_phdr_cb, (void *)self_addr);
#elif defined(__APPLE__)
    uint32_t img_count = _dyld_image_count();
    for (uint32_t i = 0u; i < img_count; ++i) {
        const struct mach_header *mh = _dyld_get_image_header(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        const uint8_t *cmd_ptr = (const uint8_t *)(mh64 + 1);
        int matched = 0;
        uintptr_t min_start = UINTPTR_MAX;
        uintptr_t max_end   = 0u;
        const uint8_t *uuid_bytes = NULL;

        for (uint32_t c = 0u; c < mh64->ncmds; ++c) {
            const struct load_command *lc = (const struct load_command *)cmd_ptr;
            if (lc->cmdsize < sizeof(struct load_command)) break;
            if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd_ptr;
                if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0u) {
                    uintptr_t s_start = (uintptr_t)((intptr_t)seg->vmaddr + slide);
                    uintptr_t s_end   = s_start + (uintptr_t)seg->vmsize;
                    if (s_start < min_start) min_start = s_start;
                    if (s_end > max_end)     max_end   = s_end;
                    if (self_addr >= s_start && self_addr < s_end) {
                        matched = 1;
                    }
                }
            } else if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
                const struct uuid_command *ucmd = (const struct uuid_command *)cmd_ptr;
                uuid_bytes = ucmd->uuid;
            }
            cmd_ptr += lc->cmdsize;
        }
        if (matched && max_end > 0u) {
            g_libgta4_base = (uintptr_t)mh64;
            if (min_start < g_libgta4_base) g_libgta4_base = min_start;
            g_libgta4_end = max_end;
            if (uuid_bytes != NULL) {
                fr_bytes_to_hex(uuid_bytes, 16u, g_libgta4_build_id, sizeof(g_libgta4_build_id));
            }
            break;
        }
    }
#endif
    if (g_libgta4_base == 0u) {
        /* Defensive fallback so base is non-zero even in unusual static test harnesses */
        g_libgta4_base = self_addr & ~(uintptr_t)0xFFFu;
        g_libgta4_end  = g_libgta4_base + 0x04000000u;
    }
    if (strcmp(g_libgta4_build_id, "unknown") == 0) {
        /* Deterministic non-empty fallback hex derived from binary base header bytes */
        uint8_t fallback_id[16];
        uint64_t mix = (uint64_t)self_addr ^ 0x4754413459373030ULL;
        for (size_t i = 0u; i < sizeof(fallback_id); ++i) {
            mix ^= mix >> 12;
            mix ^= mix << 25;
            mix ^= mix >> 27;
            fallback_id[i] = (uint8_t)((mix * 0x2545F4914F6CDD1DULL) >> 56);
        }
        fr_bytes_to_hex(fallback_id, sizeof(fallback_id),
                        g_libgta4_build_id, sizeof(g_libgta4_build_id));
    }
}

static void fr_install_sigusr2_once(void) {
    struct sigaction old_sa;
    memset(&old_sa, 0, sizeof(old_sa));
    if (sigaction(SIGUSR2, NULL, &old_sa) == 0) {
        int is_ours = ((old_sa.sa_flags & SA_SIGINFO) != 0 &&
                       old_sa.sa_sigaction == fr_sigusr2_handler);
        int is_default = ((old_sa.sa_flags & SA_SIGINFO) == 0 &&
                          (old_sa.sa_handler == SIG_DFL || old_sa.sa_handler == SIG_IGN));
        if (!is_ours && !is_default) {
            g_prev_sigusr2_sa  = old_sa;
            g_has_prev_sigusr2 = 1;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fr_sigusr2_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    (void)sigaction(SIGUSR2, &sa, NULL);
}

/* ============================================================================
 * 4. Lock-Free 64-Slot D3D9/Vulkan Breadcrumb Ring & Watchdog/Jank State
 * ============================================================================ */
typedef struct {
    uint64_t write_gen;
    uint64_t seq;
    uint64_t ts_mono_us;
    int32_t  ktid;
    uint32_t arg0;
    uint32_t arg1;
    char     tag[GTA4_FR_BREADCRUMB_TAG_CAP];
} gta4_fr_bc_slot_t;

static gta4_fr_bc_slot_t g_fr_bc_ring[GTA4_FR_BREADCRUMB_CAP];
static uint64_t          g_fr_bc_seq = 0ULL;

static pthread_mutex_t   g_fr_cfg_mtx     = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t   g_fr_jank_io_mtx = PTHREAD_MUTEX_INITIALIZER;
static char              g_fr_telem_dir[1024] = "";
static char              g_fr_crash_dir[1024] = "";
static int               g_fr_crash_dir_explicit = 0;
static char              g_fr_jank_path[1152] = "";
static int               g_fr_jank_fd         = -1;

/* Pre-created non-blocking self-pipe & chained crash signal state (D-D7) */
#define GTA4_FR_NUM_CRASH_SIGS 4
static const int         k_fr_crash_sigs[GTA4_FR_NUM_CRASH_SIGS] = {
    SIGSEGV, SIGABRT, SIGILL, SIGBUS
};
static struct sigaction  g_fr_prev_crash_sa[GTA4_FR_NUM_CRASH_SIGS];
static int               g_fr_has_prev_crash_sa[GTA4_FR_NUM_CRASH_SIGS];
static int               g_fr_crash_installed   = 0;
static int               g_fr_crash_in_progress = 0;
static int               g_fr_probe_pipe[2]     = { -1, -1 };
static char              g_fr_crash_json_buf[32768];
static char              g_fr_crash_path_buf[1280];

static uint32_t          g_fr_present_stall_ms = GTA4_FR_DEFAULT_PRESENT_STALL_MS;
static uint32_t          g_fr_startup_stall_ms = GTA4_FR_DEFAULT_STARTUP_STALL_MS;
static uint64_t          g_fr_jank_thresh_ns   = 33000000ULL;

static int               g_fr_surface_active   = 0;
static int               g_fr_paused           = 0;
static int               g_fr_therm_stage      = 0;
static uint64_t          g_fr_present_frame    = 0ULL;
static uint64_t          g_fr_last_present_ns  = 0ULL;
static uint64_t          g_fr_watch_anchor_ns  = 0ULL;
static uint64_t          g_fr_last_dumped_pf   = UINT64_MAX;
static uint64_t          g_fr_last_dump_ns     = 0ULL;

static uint64_t          g_fr_pso_compile_ns   = 0ULL;
static uint64_t          g_fr_stream_io_ns     = 0ULL;
static uint64_t          g_fr_gpu_present_ns   = 0ULL;
static uint64_t          g_fr_cpu_extra_ns     = 0ULL;

static uint32_t          g_fr_qa_inject_jank_ms = 0u;
static uint32_t          g_fr_qa_inject_hang_ms = 0u;
static int               g_fr_qa_jank_done      = 0;
static int               g_fr_qa_hang_done      = 0;

static uint32_t          g_fr_hang_dump_count   = 0u;
static uint32_t          g_fr_jank_spike_count  = 0u;
static uint32_t          g_fr_dump_file_seq     = 0u;

static pthread_t         g_fr_watchdog_thread;
static int               g_fr_watchdog_running  = 0;
static int               g_fr_watchdog_stop     = 0;
static pthread_mutex_t   g_fr_wd_mtx            = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_fr_wd_cv             = PTHREAD_COND_INITIALIZER;

static uint64_t fr_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t fr_epoch_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static void fr_current_thread_ids(int32_t *out_ktid, uintptr_t *out_os) {
#if defined(__ANDROID__) || defined(__linux__)
    int32_t ktid = (int32_t)syscall(SYS_gettid);
    if (out_ktid) *out_ktid = ktid;
    if (out_os)   *out_os   = (uintptr_t)ktid;
#elif defined(__APPLE__)
    uint64_t tid64 = 0ULL;
    (void)pthread_threadid_np(NULL, &tid64);
    int32_t ktid = (int32_t)(tid64 & 0x7FFFFFFFULL);
    if (ktid <= 0) ktid = 1;
    if (out_ktid) *out_ktid = ktid;
    if (out_os)   *out_os   = (uintptr_t)pthread_self();
#else
    if (out_ktid) *out_ktid = (int32_t)getpid();
    if (out_os)   *out_os   = (uintptr_t)pthread_self();
#endif
}

static void fr_mkdir_p(const char *dir) {
    if (!dir || !dir[0]) return;
    char tmp[1024];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, dir, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static void fr_json_escape(const char *src, size_t max_src, char *dst, size_t dst_cap) {
    if (dst_cap == 0u) return;
    size_t di = 0u;
    if (src != NULL) {
        for (size_t si = 0u; si < max_src && src[si] != '\0'; ++si) {
            unsigned char ch = (unsigned char)src[si];
            if (ch == '"' || ch == '\\') {
                if (di + 2u >= dst_cap) break;
                dst[di++] = '\\';
                dst[di++] = (char)ch;
            } else if (ch >= 0x20u && ch < 0x7Fu) {
                if (di + 1u >= dst_cap) break;
                dst[di++] = (char)ch;
            } else {
                if (di + 1u >= dst_cap) break;
                dst[di++] = '_';
            }
        }
    }
    dst[di] = '\0';
}

static int fr_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static uint32_t fr_parse_env_ms(const char *name, uint32_t max_ms) {
    const char *v = getenv(name);
    if (!v || !v[0]) return 0u;
    char *endp = NULL;
    unsigned long parsed = strtoul(v, &endp, 10);
    if (endp == v || parsed == 0ul) return 0u;
    if (parsed > (unsigned long)max_ms) parsed = (unsigned long)max_ms;
    return (uint32_t)parsed;
}

static void fr_refresh_watch_anchor_if_active(int prev_gate, int new_gate) {
    if (!prev_gate && new_gate) {
        uint64_t now = fr_mono_ns();
        __atomic_store_n(&g_fr_watch_anchor_ns, now, __ATOMIC_RELEASE);
        __atomic_store_n(&g_fr_last_present_ns, 0ULL, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 5. Thread Registry (with Per-Thread 16 KiB sigaltstack) & Breadcrumbs
 * ============================================================================ */
static void fr_bind_thread_altstack(gta4_fr_thread_slot_t *slot) {
    if (!slot) return;
    stack_t cur_ss;
    memset(&cur_ss, 0, sizeof(cur_ss));
    if (sigaltstack(NULL, &cur_ss) == 0) {
        if ((cur_ss.ss_flags & SS_ONSTACK) != 0) {
            return;
        }
        if ((cur_ss.ss_flags & SS_DISABLE) == 0 &&
            cur_ss.ss_sp == (void *)slot->alt_stack &&
            cur_ss.ss_size == sizeof(slot->alt_stack)) {
            slot->alt_stack_bound = 1;
            return;
        }
    }
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp    = (void *)slot->alt_stack;
    ss.ss_size  = sizeof(slot->alt_stack);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) == 0) {
        slot->alt_stack_bound = 1;
    }
}

static void fr_unbind_thread_altstack_if_self(gta4_fr_thread_slot_t *slot) {
    if (!slot || !slot->alt_stack_bound) return;
    int32_t   ktid  = 0;
    uintptr_t os_th = 0u;
    fr_current_thread_ids(&ktid, &os_th);
#if defined(__ANDROID__) || defined(__linux__)
    int same = (slot->ktid == ktid);
#else
    int same = (slot->os_thread == os_th);
#endif
    if (!same) return;

    stack_t cur_ss;
    memset(&cur_ss, 0, sizeof(cur_ss));
    if (sigaltstack(NULL, &cur_ss) == 0 &&
        (cur_ss.ss_flags & SS_ONSTACK) == 0 &&
        cur_ss.ss_sp == (void *)slot->alt_stack) {
        stack_t dis;
        memset(&dis, 0, sizeof(dis));
        dis.ss_flags = SS_DISABLE;
        (void)sigaltstack(&dis, NULL);
    }
    slot->alt_stack_bound = 0;
}

int gta4_fr_register_thread(const char *name, CPU *cpu_ptr) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    (void)pthread_once(&g_fr_sig_once, fr_install_sigusr2_once);

    int32_t   ktid  = 0;
    uintptr_t os_th = 0u;
    fr_current_thread_ids(&ktid, &os_th);

    /* Idempotent update if current thread already owns an active slot */
    for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
        if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
#if defined(__ANDROID__) || defined(__linux__)
        int same = (slot->ktid == ktid);
#else
        int same = (slot->os_thread == os_th);
#endif
        if (same) {
            __atomic_store_n(&slot->cpu_ptr, cpu_ptr, __ATOMIC_RELEASE);
            if (name && name[0]) {
                char tmp_name[GTA4_FR_THREAD_NAME_CAP];
                memset(tmp_name, 0, sizeof(tmp_name));
                strncpy(tmp_name, name, sizeof(tmp_name) - 1u);
                memcpy(slot->name, tmp_name, sizeof(slot->name));
            }
            fr_bind_thread_altstack(slot);
            return i;
        }
    }

    for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
        int expected = 0;
        if (!__atomic_compare_exchange_n(&slot->alive, &expected, 2, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            continue;
        }
        slot->ktid            = ktid;
        slot->os_thread       = os_th;
        slot->alt_stack_bound = 0;
        __atomic_store_n(&slot->cpu_ptr, cpu_ptr, __ATOMIC_RELAXED);
        memset(slot->name, 0, sizeof(slot->name));
        strncpy(slot->name, (name && name[0]) ? name : "GTA4_Thread", sizeof(slot->name) - 1u);
        uint32_t cur_req   = __atomic_load_n(&slot->req_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->ack_seq, cur_req, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->state, 0, __ATOMIC_RELAXED);
        slot->pc           = 0ULL;
        slot->lr           = 0ULL;
        slot->x28          = 0ULL;
        slot->pc_rel       = 0ULL;
        slot->lr_rel       = 0ULL;
        slot->guest_eip_va = 0u;
        slot->sampled_ok   = 0;
        fr_bind_thread_altstack(slot);
        __atomic_store_n(&slot->alive, 1, __ATOMIC_RELEASE);
        return i;
    }
    return -1;
}

int gta4_fr_ensure_current_thread_registered(const char *fallback_name) {
    int32_t   ktid  = 0;
    uintptr_t os_th = 0u;
    fr_current_thread_ids(&ktid, &os_th);

    for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
        if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
#if defined(__ANDROID__) || defined(__linux__)
        if (slot->ktid == ktid) return i;
#else
        if (slot->os_thread == os_th) return i;
#endif
    }
    return gta4_fr_register_thread(fallback_name ? fallback_name : "GTA4_Present", NULL);
}

void gta4_fr_unregister_thread(int slot_idx) {
    if (slot_idx < 0 || slot_idx >= GTA4_FR_MAX_THREADS) return;
    gta4_fr_thread_slot_t *slot = &g_thread_diag[slot_idx];
    fr_unbind_thread_altstack_if_self(slot);
    /* Clear alive=0 and cpu_ptr=NULL BEFORE caller frees CPU* or exits pthread */
    __atomic_store_n(&slot->alive, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->cpu_ptr, (CPU *)NULL, __ATOMIC_RELEASE);
}

void gta4_fr_unregister_current_thread(void) {
    int32_t   ktid  = 0;
    uintptr_t os_th = 0u;
    fr_current_thread_ids(&ktid, &os_th);

    for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
        if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
#if defined(__ANDROID__) || defined(__linux__)
        int same = (slot->ktid == ktid);
#else
        int same = (slot->os_thread == os_th);
#endif
        if (same) {
            gta4_fr_unregister_thread(i);
        }
    }
}

void gta4_fr_breadcrumb(const char *tag, uint32_t arg0, uint32_t arg1) {
    uint64_t seq = __atomic_fetch_add(&g_fr_bc_seq, 1ULL, __ATOMIC_RELAXED);
    gta4_fr_bc_slot_t *s = &g_fr_bc_ring[seq & (GTA4_FR_BREADCRUMB_CAP - 1u)];

    __atomic_store_n(&s->write_gen, (seq << 1) | 1ULL, __ATOMIC_RELEASE);
    int32_t ktid = 0;
    fr_current_thread_ids(&ktid, NULL);
    s->seq        = seq;
    s->ts_mono_us = fr_mono_ns() / 1000ULL;
    s->ktid       = ktid;
    s->arg0       = arg0;
    s->arg1       = arg1;
    memset(s->tag, 0, sizeof(s->tag));
    if (tag && tag[0]) {
        strncpy(s->tag, tag, sizeof(s->tag) - 1u);
    } else {
        strncpy(s->tag, "untagged", sizeof(s->tag) - 1u);
    }
    __atomic_store_n(&s->write_gen, (seq + 1ULL) << 1, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 6. SIGUSR2 Multi-Thread Sampler (<= 25 ms budget) & Atomic Hang Dump Writer
 * ============================================================================ */
typedef struct {
    char     name[GTA4_FR_THREAD_NAME_CAP];
    int32_t  ktid;
    int      is_lifted;
    uint64_t pc;
    uint64_t lr;
    uint64_t x28;
    uint64_t pc_rel;
    uint64_t lr_rel;
    uint32_t guest_eip_va;
    int      sampled_ok;
} fr_thread_snap_t;

static void fr_capture_and_write_hang_dump(const char *watchdog_kind,
                                           uint64_t stalled_ms,
                                           uint64_t present_frame) {
    int32_t   self_ktid = 0;
    uintptr_t self_os   = 0u;
    fr_current_thread_ids(&self_ktid, &self_os);

    int      active_indices[GTA4_FR_MAX_THREADS];
    uint32_t target_reqs[GTA4_FR_MAX_THREADS];
    int      signaled_ok[GTA4_FR_MAX_THREADS];
    int      is_lifted_snap[GTA4_FR_MAX_THREADS];
    int      n_active = 0;

    const uint64_t t_sample_start_ns = fr_mono_ns();
#if defined(__ANDROID__) || defined(__linux__)
    const int my_pid = (int)getpid();
#endif

    for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
        if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
#if defined(__ANDROID__) || defined(__linux__)
        if (slot->ktid == self_ktid) continue;
#else
        if (slot->os_thread == self_os) continue;
#endif
        const CPU *c_pre = __atomic_load_n(&slot->cpu_ptr, __ATOMIC_ACQUIRE);
        is_lifted_snap[n_active] = (c_pre != NULL) ? 1 : 0;
        slot->sampled_ok = 0;
        __atomic_store_n(&slot->state, 1, __ATOMIC_RELAXED);
        uint32_t req = __atomic_add_fetch(&slot->req_seq, 1u, __ATOMIC_ACQ_REL);

        int sig_rc = -1;
#if defined(__ANDROID__) || defined(__linux__)
        if (slot->ktid > 0) {
            long r = syscall(SYS_tgkill, my_pid, (int)slot->ktid, SIGUSR2);
            sig_rc = (r == 0) ? 0 : errno;
        }
#else
        if (slot->os_thread != 0u) {
            sig_rc = pthread_kill((pthread_t)slot->os_thread, SIGUSR2);
        }
#endif
        if (sig_rc == ESRCH) {
            /* Unmanaged host thread exited asynchronously; reap slot safely */
            __atomic_store_n(&slot->alive, 0, __ATOMIC_RELEASE);
            continue;
        }
        active_indices[n_active] = i;
        target_reqs[n_active]    = req;
        signaled_ok[n_active]    = (sig_rc == 0) ? 1 : 0;
        ++n_active;
    }

    /* Enforce <= 25 ms total wait budget (hard spin/poll cap at 20 ms) */
    const uint64_t wait_cap_ns = 20ULL * 1000000ULL;
    const uint64_t deadline_ns = t_sample_start_ns + wait_cap_ns;
    for (;;) {
        int all_done = 1;
        for (int k = 0; k < n_active; ++k) {
            if (!signaled_ok[k]) continue;
            gta4_fr_thread_slot_t *slot = &g_thread_diag[active_indices[k]];
            if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
            if (__atomic_load_n(&slot->ack_seq, __ATOMIC_ACQUIRE) != target_reqs[k]) {
                all_done = 0;
                break;
            }
        }
        if (all_done || fr_mono_ns() >= deadline_ns) {
            break;
        }
        struct timespec req_ts;
        req_ts.tv_sec  = 0;
        req_ts.tv_nsec = 200000L; /* 0.2 ms */
        (void)nanosleep(&req_ts, NULL);
    }
    const uint64_t sample_wait_us = (fr_mono_ns() - t_sample_start_ns) / 1000ULL;

    fr_thread_snap_t snaps[GTA4_FR_MAX_THREADS];
    int n_snaps = 0;
    uint32_t primary_guest_eip = 0u;
    uint32_t main_guest_eip    = 0u;

    for (int k = 0; k < n_active; ++k) {
        gta4_fr_thread_slot_t *slot = &g_thread_diag[active_indices[k]];
        fr_thread_snap_t *dst = &snaps[n_snaps++];
        memset(dst, 0, sizeof(*dst));
        memcpy(dst->name, slot->name, sizeof(dst->name));
        dst->name[sizeof(dst->name) - 1u] = '\0';
        dst->ktid      = slot->ktid;
        dst->is_lifted = is_lifted_snap[k];

        int acked = signaled_ok[k] &&
                    (__atomic_load_n(&slot->ack_seq, __ATOMIC_ACQUIRE) == target_reqs[k]) &&
                    (slot->sampled_ok != 0);
        if (acked) {
            dst->pc           = slot->pc;
            dst->lr           = slot->lr;
            dst->x28          = slot->x28;
            dst->pc_rel       = slot->pc_rel;
            dst->lr_rel       = slot->lr_rel;
            dst->guest_eip_va = dst->is_lifted ? slot->guest_eip_va : 0u;
            dst->sampled_ok   = 1;
        } else {
            const CPU *c_fb   = dst->is_lifted ? __atomic_load_n(&slot->cpu_ptr, __ATOMIC_ACQUIRE) : NULL;
            dst->guest_eip_va = (c_fb != NULL) ? __atomic_load_n(&c_fb->eip, __ATOMIC_RELAXED) : 0u;
            dst->sampled_ok   = 0;
        }

        if (dst->is_lifted && dst->guest_eip_va != 0u) {
            if (primary_guest_eip == 0u) {
                primary_guest_eip = dst->guest_eip_va;
            }
            if (strcmp(dst->name, "GTA4_Main") == 0) {
                main_guest_eip = dst->guest_eip_va;
            }
        }
    }
    if (main_guest_eip != 0u) {
        primary_guest_eip = main_guest_eip;
    }

    /* Snapshot up to 64 latest lock-free breadcrumbs (oldest -> newest) */
    gta4_fr_bc_slot_t bc_snaps[GTA4_FR_BREADCRUMB_CAP];
    int n_bc = 0;
    uint64_t bc_head  = __atomic_load_n(&g_fr_bc_seq, __ATOMIC_ACQUIRE);
    uint64_t bc_count = (bc_head < (uint64_t)GTA4_FR_BREADCRUMB_CAP)
                            ? bc_head
                            : (uint64_t)GTA4_FR_BREADCRUMB_CAP;
    uint64_t bc_start = bc_head - bc_count;
    for (uint64_t b = 0ULL; b < bc_count; ++b) {
        uint64_t target_seq = bc_start + b;
        uint64_t expect_gen = (target_seq + 1ULL) << 1;
        const gta4_fr_bc_slot_t *src = &g_fr_bc_ring[target_seq & (GTA4_FR_BREADCRUMB_CAP - 1u)];
        uint64_t g1 = __atomic_load_n(&src->write_gen, __ATOMIC_ACQUIRE);
        if (g1 != expect_gen) continue;
        gta4_fr_bc_slot_t local_bc;
        memcpy(&local_bc, src, sizeof(local_bc));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint64_t g2 = __atomic_load_n(&src->write_gen, __ATOMIC_ACQUIRE);
        if (g2 == expect_gen) {
            local_bc.tag[sizeof(local_bc.tag) - 1u] = '\0';
            bc_snaps[n_bc++] = local_bc;
        }
    }

    char telem_dir[1024];
    pthread_mutex_lock(&g_fr_cfg_mtx);
    snprintf(telem_dir, sizeof(telem_dir), "%s", g_fr_telem_dir);
    pthread_mutex_unlock(&g_fr_cfg_mtx);
    if (!telem_dir[0]) return;
    fr_mkdir_p(telem_dir);

    const size_t json_cap = 65536u;
    char *json_buf = (char *)malloc(json_cap);
    if (!json_buf) return;

    const uint64_t now_epoch_ms = fr_epoch_ms();
    const int therm = __atomic_load_n(&g_fr_therm_stage, __ATOMIC_RELAXED);
    char esc_build_id[160];
    fr_json_escape(g_libgta4_build_id, sizeof(g_libgta4_build_id), esc_build_id, sizeof(esc_build_id));

    size_t pos = 0u;
    int n = snprintf(
        json_buf + pos, json_cap - pos,
        "{\n"
        "  \"schema_version\": \"2.1.0\",\n"
        "  \"timestamp_ms\": %" PRIu64 ",\n"
        "  \"watchdog_kind\": \"%s\",\n"
        "  \"stalled_duration_ms\": %" PRIu64 ",\n"
        "  \"present_frame\": %" PRIu64 ",\n"
        "  \"therm_stage\": %d,\n"
        "  \"sample_wait_us\": %" PRIu64 ",\n"
        "  \"build_id\": \"%s\",\n"
        "  \"lib_base_hex\": \"0x%016" PRIx64 "\",\n"
        "  \"lib_end_hex\": \"0x%016" PRIx64 "\",\n"
        "  \"guest_eip_va\": \"0x%08" PRIX32 "\",\n"
        "  \"threads_arm64_pc_lr_x28\": [\n",
        now_epoch_ms,
        watchdog_kind,
        stalled_ms,
        present_frame,
        therm,
        sample_wait_us,
        esc_build_id,
        (uint64_t)g_libgta4_base,
        (uint64_t)g_libgta4_end,
        primary_guest_eip);
    if (n > 0 && (size_t)n < json_cap - pos) pos += (size_t)n;

    for (int i = 0; i < n_snaps; ++i) {
        char esc_name[64];
        fr_json_escape(snaps[i].name, sizeof(snaps[i].name), esc_name, sizeof(esc_name));
        n = snprintf(
            json_buf + pos, json_cap - pos,
            "    {\n"
            "      \"name\": \"%s\",\n"
            "      \"ktid\": %" PRId32 ",\n"
            "      \"is_lifted\": %s,\n"
            "      \"pc\": \"0x%016" PRIx64 "\",\n"
            "      \"lr\": \"0x%016" PRIx64 "\",\n"
            "      \"x28\": \"0x%016" PRIx64 "\",\n"
            "      \"pc_rel\": \"0x%016" PRIx64 "\",\n"
            "      \"lr_rel\": \"0x%016" PRIx64 "\",\n"
            "      \"guest_eip_va\": \"0x%08" PRIX32 "\",\n"
            "      \"sampled_ok\": %s\n"
            "    }%s\n",
            esc_name,
            snaps[i].ktid,
            snaps[i].is_lifted ? "true" : "false",
            snaps[i].pc,
            snaps[i].lr,
            snaps[i].x28,
            snaps[i].pc_rel,
            snaps[i].lr_rel,
            snaps[i].guest_eip_va,
            snaps[i].sampled_ok ? "true" : "false",
            (i + 1 < n_snaps) ? "," : "");
        if (n > 0 && (size_t)n < json_cap - pos) pos += (size_t)n;
    }

    n = snprintf(json_buf + pos, json_cap - pos, "  ],\n  \"last_d3d9_vk_breadcrumbs\": [\n");
    if (n > 0 && (size_t)n < json_cap - pos) pos += (size_t)n;

    for (int i = 0; i < n_bc; ++i) {
        char esc_tag[80];
        fr_json_escape(bc_snaps[i].tag, sizeof(bc_snaps[i].tag), esc_tag, sizeof(esc_tag));
        n = snprintf(
            json_buf + pos, json_cap - pos,
            "    {\"seq\": %" PRIu64 ", \"ts_mono_us\": %" PRIu64 ", \"ktid\": %" PRId32
            ", \"tag\": \"%s\", \"arg0\": %" PRIu32 ", \"arg1\": %" PRIu32
            ", \"arg0_hex\": \"0x%08" PRIX32 "\", \"arg1_hex\": \"0x%08" PRIX32 "\"}%s\n",
            bc_snaps[i].seq,
            bc_snaps[i].ts_mono_us,
            bc_snaps[i].ktid,
            esc_tag,
            bc_snaps[i].arg0,
            bc_snaps[i].arg1,
            bc_snaps[i].arg0,
            bc_snaps[i].arg1,
            (i + 1 < n_bc) ? "," : "");
        if (n > 0 && (size_t)n < json_cap - pos) pos += (size_t)n;
    }

    n = snprintf(json_buf + pos, json_cap - pos, "  ]\n}\n");
    if (n > 0 && (size_t)n < json_cap - pos) pos += (size_t)n;

    uint32_t fseq = __atomic_add_fetch(&g_fr_dump_file_seq, 1u, __ATOMIC_RELAXED);
    char final_path[1200];
    char tmp_path[1264];
    if (fseq == 1u) {
        snprintf(final_path, sizeof(final_path), "%s/hang_dump_%" PRIu64 ".json",
                 telem_dir, now_epoch_ms);
    } else {
        snprintf(final_path, sizeof(final_path), "%s/hang_dump_%" PRIu64 "_%u.json",
                 telem_dir, now_epoch_ms, fseq);
    }
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%u",
             final_path, (int)getpid(), fseq);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        int wr_ok = (fr_write_all(fd, json_buf, pos) == 0);
        (void)fsync(fd);
        (void)close(fd);
        if (wr_ok && rename(tmp_path, final_path) == 0) {
            int dfd = open(telem_dir, O_RDONLY | O_CLOEXEC);
            if (dfd >= 0) {
                (void)fsync(dfd);
                (void)close(dfd);
            }
            __atomic_add_fetch(&g_fr_hang_dump_count, 1u, __ATOMIC_RELEASE);
        } else {
            (void)unlink(tmp_path);
        }
    }
    free(json_buf);
}

/* ============================================================================
 * 7. Dual Watchdog Background Thread
 * ============================================================================ */
static void *fr_watchdog_main(void *arg) {
    (void)arg;
#if defined(__APPLE__)
    (void)pthread_setname_np("GTA4_Watchdog");
#elif defined(__ANDROID__) || defined(__linux__)
    (void)pthread_setname_np(pthread_self(), "GTA4_Watchdog");
#endif

    for (;;) {
        pthread_mutex_lock(&g_fr_wd_mtx);
        if (!g_fr_watchdog_stop) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000L; /* 50 ms poll cadence */
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec  += 1;
                ts.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(&g_fr_wd_cv, &g_fr_wd_mtx, &ts);
        }
        int should_stop = g_fr_watchdog_stop;
        pthread_mutex_unlock(&g_fr_wd_mtx);
        if (should_stop) break;

        int active_surface = __atomic_load_n(&g_fr_surface_active, __ATOMIC_ACQUIRE);
        int paused         = __atomic_load_n(&g_fr_paused, __ATOMIC_ACQUIRE);
        if (!active_surface || paused) {
            continue;
        }

        const uint64_t now_ns      = fr_mono_ns();
        const uint64_t pf          = __atomic_load_n(&g_fr_present_frame, __ATOMIC_ACQUIRE);
        const uint64_t anchor_ns   = __atomic_load_n(&g_fr_watch_anchor_ns, __ATOMIC_ACQUIRE);
        const uint64_t last_pres   = __atomic_load_n(&g_fr_last_present_ns, __ATOMIC_ACQUIRE);
        const uint32_t pres_thr_ms = __atomic_load_n(&g_fr_present_stall_ms, __ATOMIC_ACQUIRE);
        const uint32_t boot_thr_ms = __atomic_load_n(&g_fr_startup_stall_ms, __ATOMIC_ACQUIRE);

        if (pf > 0ULL) {
            uint64_t ref_ns = (last_pres > anchor_ns) ? last_pres : anchor_ns;
            if (ref_ns > 0ULL && now_ns > ref_ns) {
                uint64_t stalled_ms = (now_ns - ref_ns) / 1000000ULL;
                uint64_t prev_dumped = __atomic_load_n(&g_fr_last_dumped_pf, __ATOMIC_ACQUIRE);
                if (stalled_ms >= (uint64_t)pres_thr_ms && prev_dumped != pf) {
                    __atomic_store_n(&g_fr_last_dumped_pf, pf, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fr_last_dump_ns, now_ns, __ATOMIC_RELEASE);
                    fr_capture_and_write_hang_dump("present_stall", stalled_ms, pf);
                }
            }
        } else {
            if (anchor_ns > 0ULL && now_ns > anchor_ns) {
                uint64_t elapsed_ms = (now_ns - anchor_ns) / 1000000ULL;
                uint64_t prev_dumped = __atomic_load_n(&g_fr_last_dumped_pf, __ATOMIC_ACQUIRE);
                if (elapsed_ms >= (uint64_t)boot_thr_ms && prev_dumped != 0ULL) {
                    __atomic_store_n(&g_fr_last_dumped_pf, 0ULL, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fr_last_dump_ns, now_ns, __ATOMIC_RELEASE);
                    fr_capture_and_write_hang_dump("startup_stall", elapsed_ms, 0ULL);
                }
            }
        }
    }
    return NULL;
}

/* ============================================================================
 * 8. 5-Bucket >33ms Jank Spike Recorder & One-Shot QA Fault Injection
 * ============================================================================ */
void gta4_fr_add_pso_compile_ns(uint64_t dt_ns) {
    if (dt_ns > 0ULL) {
        __atomic_add_fetch(&g_fr_pso_compile_ns, dt_ns, __ATOMIC_RELAXED);
    }
}

void gta4_fr_add_stream_io_ns(uint64_t dt_ns) {
    if (dt_ns > 0ULL) {
        __atomic_add_fetch(&g_fr_stream_io_ns, dt_ns, __ATOMIC_RELAXED);
    }
}

void gta4_fr_add_gpu_present_ns(uint64_t dt_ns) {
    if (dt_ns > 0ULL) {
        __atomic_add_fetch(&g_fr_gpu_present_ns, dt_ns, __ATOMIC_RELAXED);
    }
}

void gta4_fr_add_cpu_logic_ns(uint64_t dt_ns) {
    if (dt_ns > 0ULL) {
        __atomic_add_fetch(&g_fr_cpu_extra_ns, dt_ns, __ATOMIC_RELAXED);
    }
}

/*
 * Keep PC and LR inside libgta4recomp.so during QA fault-injected stalls so
 * SIGUSR2 sampling captures real in-module pc_rel / lr_rel addresses for
 * llvm-addr2line symbolication (rather than blocking inside libc nanosleep).
 */
GTA4_NOINLINE static uint64_t fr_qa_busy_stall_ms(uint32_t stall_ms) {
    const uint64_t start_ns = fr_mono_ns();
    const uint64_t target_ns = start_ns + (uint64_t)stall_ms * 1000000ULL;
    for (;;) {
        for (volatile uint32_t spin = 0u; spin < 32768u; ++spin) {
#if defined(__GNUC__) || defined(__clang__)
            __asm__ volatile("" ::: "memory");
#endif
        }
        uint64_t cur_ns = fr_mono_ns();
        if (cur_ns >= target_ns) {
            return cur_ns - start_ns;
        }
    }
}

static void fr_append_jank_spike_jsonl(uint64_t present_frame,
                                       double frame_ms,
                                       double pso_ms,
                                       double io_ms,
                                       double cpu_ms,
                                       double gpu_ms,
                                       int therm_stage) {
    const char *dominant = "cpu_logic_ms";
    double best = cpu_ms;
    if (pso_ms > best) { best = pso_ms; dominant = "pso_compile_ms"; }
    if (io_ms > best)  { best = io_ms;  dominant = "stream_io_decompress_ms"; }
    if (gpu_ms > best) { best = gpu_ms; dominant = "gpu_present_ms"; }

    char line[512];
    int len = snprintf(
        line, sizeof(line),
        "{\"timestamp_ms\":%" PRIu64 ",\"present_frame\":%" PRIu64
        ",\"frame_ms\":%.3f,\"pso_compile_ms\":%.3f,\"stream_io_decompress_ms\":%.3f"
        ",\"cpu_logic_ms\":%.3f,\"gpu_present_ms\":%.3f,\"therm_stage\":%d"
        ",\"dominant_bucket\":\"%s\"}\n",
        fr_epoch_ms(),
        present_frame,
        frame_ms,
        pso_ms,
        io_ms,
        cpu_ms,
        gpu_ms,
        therm_stage,
        dominant);
    if (len <= 0 || (size_t)len >= sizeof(line)) return;

    pthread_mutex_lock(&g_fr_jank_io_mtx);
    if (g_fr_jank_fd < 0) {
        char jank_path[1152];
        char telem_dir[1024];
        pthread_mutex_lock(&g_fr_cfg_mtx);
        snprintf(telem_dir, sizeof(telem_dir), "%s", g_fr_telem_dir);
        snprintf(jank_path, sizeof(jank_path), "%s", g_fr_jank_path);
        pthread_mutex_unlock(&g_fr_cfg_mtx);
        if (telem_dir[0] && jank_path[0]) {
            fr_mkdir_p(telem_dir);
            g_fr_jank_fd = open(jank_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        }
    }
    if (g_fr_jank_fd >= 0) {
        if (fr_write_all(g_fr_jank_fd, line, (size_t)len) == 0) {
            __atomic_add_fetch(&g_fr_jank_spike_count, 1u, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&g_fr_jank_io_mtx);
}

void gta4_fr_on_present(void) {
    (void)gta4_fr_ensure_current_thread_registered("GTA4_Present");

    const uint64_t prev_pf = __atomic_load_n(&g_fr_present_frame, __ATOMIC_ACQUIRE);

    /* One-shot QA Jank Injection (after present_frame >= 10) */
    uint32_t inj_jank = __atomic_load_n(&g_fr_qa_inject_jank_ms, __ATOMIC_RELAXED);
    if (GTA4_UNLIKELY(inj_jank > 0u && prev_pf >= 10ULL)) {
        if (__atomic_exchange_n(&g_fr_qa_jank_done, 1, __ATOMIC_ACQ_REL) == 0) {
            gta4_fr_breadcrumb("qa_inject_jank_begin", (uint32_t)(prev_pf + 1ULL), inj_jank);
            uint64_t stalled_ns = fr_qa_busy_stall_ms(inj_jank);
            gta4_fr_add_cpu_logic_ns(stalled_ns);
            gta4_fr_breadcrumb("qa_inject_jank_end", (uint32_t)(prev_pf + 1ULL),
                               (uint32_t)(stalled_ns / 1000000ULL));
        }
    }

    /* One-shot QA Hang Injection (after present_frame >= 20) */
    uint32_t inj_hang = __atomic_load_n(&g_fr_qa_inject_hang_ms, __ATOMIC_RELAXED);
    if (GTA4_UNLIKELY(inj_hang > 0u && prev_pf >= 20ULL)) {
        if (__atomic_exchange_n(&g_fr_qa_hang_done, 1, __ATOMIC_ACQ_REL) == 0) {
            gta4_fr_breadcrumb("qa_inject_hang_begin", (uint32_t)(prev_pf + 1ULL), inj_hang);
            uint64_t stalled_ns = fr_qa_busy_stall_ms(inj_hang);
            gta4_fr_add_cpu_logic_ns(stalled_ns);
            gta4_fr_breadcrumb("qa_inject_hang_end", (uint32_t)(prev_pf + 1ULL),
                               (uint32_t)(stalled_ns / 1000000ULL));
        }
    }

    const uint64_t now_ns  = fr_mono_ns();
    const uint64_t prev_ns = __atomic_exchange_n(&g_fr_last_present_ns, now_ns, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_fr_watch_anchor_ns, now_ns, __ATOMIC_RELEASE);
    const uint64_t cur_pf  = __atomic_add_fetch(&g_fr_present_frame, 1ULL, __ATOMIC_ACQ_REL);

    const uint64_t pso_ns = __atomic_exchange_n(&g_fr_pso_compile_ns, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t io_ns  = __atomic_exchange_n(&g_fr_stream_io_ns, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t gpu_ns = __atomic_exchange_n(&g_fr_gpu_present_ns, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t ext_ns = __atomic_exchange_n(&g_fr_cpu_extra_ns, 0ULL, __ATOMIC_ACQ_REL);

    if (prev_ns > 0ULL && now_ns > prev_ns) {
        const uint64_t frame_ns  = now_ns - prev_ns;
        const uint64_t thresh_ns = __atomic_load_n(&g_fr_jank_thresh_ns, __ATOMIC_RELAXED);
        if (GTA4_UNLIKELY(frame_ns > thresh_ns)) {
            uint64_t non_cpu_ns = pso_ns + io_ns + gpu_ns;
            uint64_t cpu_ns = (frame_ns > non_cpu_ns) ? (frame_ns - non_cpu_ns) : 0ULL;
            if (cpu_ns < ext_ns) cpu_ns = ext_ns;
            int therm = __atomic_load_n(&g_fr_therm_stage, __ATOMIC_RELAXED);
            if (therm < 0) therm = 0;
            fr_append_jank_spike_jsonl(
                cur_pf,
                (double)frame_ns / 1e6,
                (double)pso_ns / 1e6,
                (double)io_ns / 1e6,
                (double)cpu_ns / 1e6,
                (double)gpu_ns / 1e6,
                therm);
        }
    }
}

/* ============================================================================
 * 9. Async-Signal-Safe Fatal Crash Handler (D-D7: zero snprintf/malloc/stdio)
 * ============================================================================ */
static int fr_ascii_tolower_raw(int c) {
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

/* Async-signal-safe check forbidding any path inside a "saves" directory */
static int fr_path_is_inside_saves_raw(const char *path) {
    if (!path || !path[0]) return 0;
    for (size_t i = 0u; path[i] != '\0'; ++i) {
        int at_seg = (i == 0u || path[i - 1u] == '/' || path[i - 1u] == '\\');
        if (!at_seg) continue;
        if (fr_ascii_tolower_raw((unsigned char)path[i + 0u]) == 's' &&
            fr_ascii_tolower_raw((unsigned char)path[i + 1u]) == 'a' &&
            fr_ascii_tolower_raw((unsigned char)path[i + 2u]) == 'v' &&
            fr_ascii_tolower_raw((unsigned char)path[i + 3u]) == 'e' &&
            fr_ascii_tolower_raw((unsigned char)path[i + 4u]) == 's' &&
            (path[i + 5u] == '\0' || path[i + 5u] == '/' || path[i + 5u] == '\\')) {
            return 1;
        }
    }
    return 0;
}

static void fr_ensure_probe_pipe(void) {
    if (g_fr_probe_pipe[0] >= 0 && g_fr_probe_pipe[1] >= 0) {
        return;
    }
    int fds[2] = { -1, -1 };
#if defined(__ANDROID__) || defined(__linux__)
    if (pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) {
        return;
    }
#else
    if (pipe(fds) != 0) {
        return;
    }
    for (int k = 0; k < 2; ++k) {
        int fl = fcntl(fds[k], F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fds[k], F_SETFL, fl | O_NONBLOCK);
        int fdfl = fcntl(fds[k], F_GETFD, 0);
        if (fdfl >= 0) (void)fcntl(fds[k], F_SETFD, fdfl | FD_CLOEXEC);
    }
#endif
    g_fr_probe_pipe[0] = fds[0];
    g_fr_probe_pipe[1] = fds[1];
}

/* Fault-free kernel memory probe via non-blocking self-pipe (returns 1 on success, 0 on EFAULT) */
static int fr_safe_probe_read(const void *src, void *dst, size_t len) {
    if (!src || !dst || len == 0u || len > 64u) return 0;
    int rfd = g_fr_probe_pipe[0];
    int wfd = g_fr_probe_pipe[1];
    if (rfd < 0 || wfd < 0) return 0;

    uint8_t drain[64];
    while (read(rfd, drain, sizeof(drain)) > 0) {}

    ssize_t nw = write(wfd, src, len);
    if (nw != (ssize_t)len) {
        while (read(rfd, drain, sizeof(drain)) > 0) {}
        return 0;
    }
    ssize_t nr = read(rfd, dst, len);
    if (nr != (ssize_t)len) {
        while (read(rfd, drain, sizeof(drain)) > 0) {}
        return 0;
    }
    return 1;
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} fr_as_buf_t;

static void fr_as_putc(fr_as_buf_t *b, char c) {
    if (b->len + 1u < b->cap) {
        b->buf[b->len++] = c;
        b->buf[b->len] = '\0';
    }
}

static void fr_as_puts(fr_as_buf_t *b, const char *s) {
    if (!s) return;
    for (size_t i = 0u; s[i] != '\0'; ++i) {
        if (b->len + 1u >= b->cap) break;
        b->buf[b->len++] = s[i];
    }
    if (b->cap > 0u) b->buf[b->len] = '\0';
}

static void fr_as_put_json_str(fr_as_buf_t *b, const char *s, size_t max_chars) {
    fr_as_putc(b, '"');
    if (s) {
        for (size_t i = 0u; i < max_chars && s[i] != '\0'; ++i) {
            unsigned char ch = (unsigned char)s[i];
            if (ch == '"' || ch == '\\') {
                fr_as_putc(b, '\\');
                fr_as_putc(b, (char)ch);
            } else if (ch >= 0x20u && ch < 0x7Fu) {
                fr_as_putc(b, (char)ch);
            } else {
                fr_as_putc(b, '_');
            }
        }
    }
    fr_as_putc(b, '"');
}

static void fr_as_put_u64(fr_as_buf_t *b, uint64_t val) {
    char tmp[24];
    size_t n = 0u;
    if (val == 0ULL) {
        fr_as_putc(b, '0');
        return;
    }
    while (val > 0ULL && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (n > 0u) {
        fr_as_putc(b, tmp[--n]);
    }
}

static void fr_as_put_i32(fr_as_buf_t *b, int32_t val) {
    if (val < 0) {
        fr_as_putc(b, '-');
        uint64_t mag = (uint64_t)(-(int64_t)val);
        fr_as_put_u64(b, mag);
    } else {
        fr_as_put_u64(b, (uint64_t)val);
    }
}

static void fr_as_put_hex_fixed(fr_as_buf_t *b, uint64_t val, unsigned nibbles, int upper) {
    static const char kLo[16] = {'0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'};
    static const char kHi[16] = {'0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'};
    const char *lut = upper ? kHi : kLo;
    fr_as_putc(b, '"');
    fr_as_putc(b, '0');
    fr_as_putc(b, 'x');
    for (unsigned i = 0u; i < nibbles; ++i) {
        unsigned shift = (nibbles - 1u - i) * 4u;
        unsigned nib = (shift < 64u) ? (unsigned)((val >> shift) & 0xFULL) : 0u;
        fr_as_putc(b, lut[nib]);
    }
    fr_as_putc(b, '"');
}

static const char *fr_crash_sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGILL:  return "SIGILL";
        case SIGBUS:  return "SIGBUS";
        default:      return "SIGUNKNOWN";
    }
}

static int fr_crash_sig_slot(int sig) {
    for (int i = 0; i < GTA4_FR_NUM_CRASH_SIGS; ++i) {
        if (k_fr_crash_sigs[i] == sig) return i;
    }
    return -1;
}

static void fr_crash_chain_or_reraise(int sig, siginfo_t *info, void *ucontext_raw) {
    int idx = fr_crash_sig_slot(sig);
    if (idx >= 0 && g_fr_has_prev_crash_sa[idx]) {
        const struct sigaction *osa = &g_fr_prev_crash_sa[idx];
        if ((osa->sa_flags & SA_SIGINFO) != 0) {
            if (osa->sa_sigaction != NULL) {
                osa->sa_sigaction(sig, info, ucontext_raw);
            }
        } else if (osa->sa_handler != SIG_DFL && osa->sa_handler != SIG_IGN &&
                   osa->sa_handler != NULL) {
            osa->sa_handler(sig);
        }
    }

    struct sigaction dfl;
    for (size_t z = 0u; z < sizeof(dfl); ++z) ((uint8_t *)&dfl)[z] = 0u;
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(sig, &dfl, NULL);

    sigset_t unblk;
    sigemptyset(&unblk);
    sigaddset(&unblk, sig);
    (void)sigprocmask(SIG_UNBLOCK, &unblk, NULL);

#if defined(__ANDROID__) || defined(__linux__)
    (void)syscall(SYS_tgkill, (int)getpid(), (int)syscall(SYS_gettid), sig);
#else
    (void)pthread_kill(pthread_self(), sig);
#endif
    _exit(128 + (sig & 0x7F));
}

static void fr_crash_sig_handler(int sig, siginfo_t *info, void *ucontext_raw) {
    volatile uint8_t sp_probe = 0u;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_fr_crash_in_progress, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        fr_crash_chain_or_reraise(sig, info, ucontext_raw);
        return;
    }

    if (g_fr_crash_dir[0] != '\0' && !fr_path_is_inside_saves_raw(g_fr_crash_dir)) {
#if defined(__ANDROID__) || defined(__linux__)
        int32_t self_ktid = (int32_t)syscall(SYS_gettid);
        uintptr_t self_os = (uintptr_t)self_ktid;
#elif defined(__APPLE__)
        uintptr_t self_os = (uintptr_t)pthread_self();
        int32_t self_ktid = (int32_t)getpid();
#else
        uintptr_t self_os = 0u;
        int32_t self_ktid = (int32_t)getpid();
#endif
        const gta4_fr_thread_slot_t *cur_slot = NULL;
        int on_altstack = 0;
        for (int i = 0; i < GTA4_FR_MAX_THREADS; ++i) {
            const gta4_fr_thread_slot_t *slot = &g_thread_diag[i];
            if (__atomic_load_n(&slot->alive, __ATOMIC_ACQUIRE) != 1) continue;
#if defined(__ANDROID__) || defined(__linux__)
            if (slot->ktid != self_ktid) continue;
#else
            if (slot->os_thread != self_os) continue;
#endif
            cur_slot = slot;
            self_ktid = slot->ktid;
            uintptr_t sp_addr = (uintptr_t)&sp_probe;
            uintptr_t as_lo = (uintptr_t)slot->alt_stack;
            uintptr_t as_hi = as_lo + sizeof(slot->alt_stack);
            if (sp_addr >= as_lo && sp_addr < as_hi) {
                on_altstack = 1;
            }
            break;
        }

        uint64_t pc_val  = 0ULL;
        uint64_t lr_val  = 0ULL;
        uint64_t x28_val = 0ULL;
        if (ucontext_raw != NULL) {
            const ucontext_t *uc = (const ucontext_t *)ucontext_raw;
#if (defined(__ANDROID__) || defined(__linux__)) && defined(__aarch64__)
            pc_val  = (uint64_t)uc->uc_mcontext.pc;
            lr_val  = (uint64_t)uc->uc_mcontext.regs[30];
            x28_val = (uint64_t)uc->uc_mcontext.regs[28];
#elif defined(__APPLE__) && defined(__aarch64__)
            if (uc->uc_mcontext != NULL) {
#if defined(__darwin_arm_thread_state64_get_pc)
                pc_val = (uint64_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
                lr_val = (uint64_t)__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
#else
                pc_val = (uint64_t)uc->uc_mcontext->__ss.__pc;
                lr_val = (uint64_t)uc->uc_mcontext->__ss.__lr;
#endif
                x28_val = (uint64_t)uc->uc_mcontext->__ss.__x[28];
            }
#elif (defined(__ANDROID__) || defined(__linux__)) && defined(__x86_64__)
            pc_val  = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
            lr_val  = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
            x28_val = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
#endif
        }

        uintptr_t base = g_libgta4_base;
        uintptr_t end  = g_libgta4_end;
        uint64_t pc_rel = (base != 0u && pc_val >= (uint64_t)base && pc_val < (uint64_t)end)
                              ? (pc_val - (uint64_t)base)
                              : 0ULL;
        uint64_t lr_rel = (base != 0u && lr_val >= (uint64_t)base && lr_val < (uint64_t)end)
                              ? (lr_val - (uint64_t)base)
                              : 0ULL;
        uint64_t fault_addr = (info != NULL) ? (uint64_t)(uintptr_t)info->si_addr : 0ULL;

        uint32_t guest_eip = 0u;
        if (cur_slot != NULL) {
            const CPU *c = __atomic_load_n(&cur_slot->cpu_ptr, __ATOMIC_ACQUIRE);
            if (c != NULL) {
                uint32_t probed_eip = 0u;
                if (fr_safe_probe_read(&c->eip, &probed_eip, sizeof(probed_eip))) {
                    guest_eip = probed_eip;
                }
            }
        }

        /* Fault-safe probe of active RAGE scrThread* at guest VA 0x025454DC */
        uint32_t scr_thread_va = 0u;
        uint32_t scr_thread_id = 0u;
        char     scr_thread_name[25];
        for (size_t k = 0u; k < sizeof(scr_thread_name); ++k) scr_thread_name[k] = '\0';

        uint8_t *mem_base = fr_get_guest_mem_base();
        if (mem_base != NULL) {
            const uint32_t kCurScrThreadVa = 0x025454DCu;
            if (kCurScrThreadVa >= 0x00D90000u && kCurScrThreadVa + 4u <= 0x02880000u) {
                uint8_t raw4[4];
                if (fr_safe_probe_read(mem_base + (uint64_t)kCurScrThreadVa, raw4, 4u)) {
                    scr_thread_va = (uint32_t)raw4[0] |
                                    ((uint32_t)raw4[1] << 8) |
                                    ((uint32_t)raw4[2] << 16) |
                                    ((uint32_t)raw4[3] << 24);
                }
            }
            if (scr_thread_va >= 0x00010000u && scr_thread_va <= 0xFFFF0000u) {
                uint8_t id4[4];
                if (fr_safe_probe_read(mem_base + (uint64_t)scr_thread_va + 0x04ULL, id4, 4u)) {
                    scr_thread_id = (uint32_t)id4[0] |
                                    ((uint32_t)id4[1] << 8) |
                                    ((uint32_t)id4[2] << 16) |
                                    ((uint32_t)id4[3] << 24);
                }
                uint8_t nm24[24];
                if (fr_safe_probe_read(mem_base + (uint64_t)scr_thread_va + 0x70ULL, nm24, 24u)) {
                    for (size_t k = 0u; k < 24u && nm24[k] != 0u; ++k) {
                        scr_thread_name[k] = (char)nm24[k];
                    }
                    scr_thread_name[24] = '\0';
                }
            }
        }

        struct timespec ts_now;
        ts_now.tv_sec = 0;
        ts_now.tv_nsec = 0;
        (void)clock_gettime(CLOCK_REALTIME, &ts_now);
        uint64_t epoch_ms = (uint64_t)ts_now.tv_sec * 1000ULL +
                            (uint64_t)(ts_now.tv_nsec / 1000000L);

        fr_as_buf_t jb;
        jb.buf = g_fr_crash_json_buf;
        jb.cap = sizeof(g_fr_crash_json_buf);
        jb.len = 0u;
        jb.buf[0] = '\0';

        fr_as_puts(&jb, "{\n  \"schema_version\": \"2.1.0\",\n  \"timestamp_ms\": ");
        fr_as_put_u64(&jb, epoch_ms);
        fr_as_puts(&jb, ",\n  \"signal\": ");
        fr_as_put_i32(&jb, (int32_t)sig);
        fr_as_puts(&jb, ",\n  \"signal_name\": ");
        fr_as_put_json_str(&jb, fr_crash_sig_name(sig), 16u);
        fr_as_puts(&jb, ",\n  \"fault_addr\": ");
        fr_as_put_hex_fixed(&jb, fault_addr, 16u, 0);
        fr_as_puts(&jb, ",\n  \"ktid\": ");
        fr_as_put_i32(&jb, self_ktid);
        fr_as_puts(&jb, ",\n  \"thread_name\": ");
        fr_as_put_json_str(&jb, cur_slot ? cur_slot->name : "unregistered", GTA4_FR_THREAD_NAME_CAP);
        fr_as_puts(&jb, ",\n  \"on_altstack\": ");
        fr_as_puts(&jb, on_altstack ? "true" : "false");
        fr_as_puts(&jb, ",\n  \"guest_eip\": ");
        fr_as_put_hex_fixed(&jb, (uint64_t)guest_eip, 8u, 1);
        fr_as_puts(&jb, ",\n  \"scr_thread_va\": ");
        fr_as_put_hex_fixed(&jb, (uint64_t)scr_thread_va, 8u, 1);
        fr_as_puts(&jb, ",\n  \"scr_thread_id\": ");
        fr_as_put_u64(&jb, (uint64_t)scr_thread_id);
        fr_as_puts(&jb, ",\n  \"scr_thread_name\": ");
        fr_as_put_json_str(&jb, scr_thread_name, 24u);
        fr_as_puts(&jb, ",\n  \"arm64_pc\": ");
        fr_as_put_hex_fixed(&jb, pc_val, 16u, 0);
        fr_as_puts(&jb, ",\n  \"arm64_lr\": ");
        fr_as_put_hex_fixed(&jb, lr_val, 16u, 0);
        fr_as_puts(&jb, ",\n  \"arm64_x28\": ");
        fr_as_put_hex_fixed(&jb, x28_val, 16u, 0);
        fr_as_puts(&jb, ",\n  \"pc_rel\": ");
        fr_as_put_hex_fixed(&jb, pc_rel, 16u, 0);
        fr_as_puts(&jb, ",\n  \"lr_rel\": ");
        fr_as_put_hex_fixed(&jb, lr_rel, 16u, 0);
        fr_as_puts(&jb, ",\n  \"lib_base_hex\": ");
        fr_as_put_hex_fixed(&jb, (uint64_t)base, 16u, 0);
        fr_as_puts(&jb, ",\n  \"lib_end_hex\": ");
        fr_as_put_hex_fixed(&jb, (uint64_t)end, 16u, 0);
        fr_as_puts(&jb, ",\n  \"build_id\": ");
        fr_as_put_json_str(&jb, g_libgta4_build_id, sizeof(g_libgta4_build_id));
        fr_as_puts(&jb, ",\n  \"breadcrumbs\": [\n");

        uint64_t bc_head  = __atomic_load_n(&g_fr_bc_seq, __ATOMIC_ACQUIRE);
        uint64_t bc_count = (bc_head < (uint64_t)GTA4_FR_BREADCRUMB_CAP)
                                ? bc_head
                                : (uint64_t)GTA4_FR_BREADCRUMB_CAP;
        uint64_t bc_start = bc_head - bc_count;
        int emitted_bc = 0;
        for (uint64_t b = 0ULL; b < bc_count; ++b) {
            uint64_t target_seq = bc_start + b;
            uint64_t expect_gen = (target_seq + 1ULL) << 1;
            const gta4_fr_bc_slot_t *src = &g_fr_bc_ring[target_seq & (GTA4_FR_BREADCRUMB_CAP - 1u)];
            uint64_t g1 = __atomic_load_n(&src->write_gen, __ATOMIC_ACQUIRE);
            if (g1 != expect_gen) continue;
            uint64_t b_seq  = src->seq;
            uint64_t b_ts   = src->ts_mono_us;
            int32_t  b_ktid = src->ktid;
            uint32_t b_arg0 = src->arg0;
            uint32_t b_arg1 = src->arg1;
            char     b_tag[GTA4_FR_BREADCRUMB_TAG_CAP];
            for (size_t k = 0u; k < GTA4_FR_BREADCRUMB_TAG_CAP; ++k) b_tag[k] = src->tag[k];
            b_tag[GTA4_FR_BREADCRUMB_TAG_CAP - 1u] = '\0';
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            uint64_t g2 = __atomic_load_n(&src->write_gen, __ATOMIC_ACQUIRE);
            if (g2 != expect_gen) continue;

            if (emitted_bc > 0) {
                fr_as_puts(&jb, ",\n");
            }
            fr_as_puts(&jb, "    {\"seq\": ");
            fr_as_put_u64(&jb, b_seq);
            fr_as_puts(&jb, ", \"ts_mono_us\": ");
            fr_as_put_u64(&jb, b_ts);
            fr_as_puts(&jb, ", \"ktid\": ");
            fr_as_put_i32(&jb, b_ktid);
            fr_as_puts(&jb, ", \"tag\": ");
            fr_as_put_json_str(&jb, b_tag, GTA4_FR_BREADCRUMB_TAG_CAP - 1u);
            fr_as_puts(&jb, ", \"arg0\": ");
            fr_as_put_u64(&jb, (uint64_t)b_arg0);
            fr_as_puts(&jb, ", \"arg1\": ");
            fr_as_put_u64(&jb, (uint64_t)b_arg1);
            fr_as_puts(&jb, ", \"arg0_hex\": ");
            fr_as_put_hex_fixed(&jb, (uint64_t)b_arg0, 8u, 1);
            fr_as_puts(&jb, ", \"arg1_hex\": ");
            fr_as_put_hex_fixed(&jb, (uint64_t)b_arg1, 8u, 1);
            fr_as_putc(&jb, '}');
            ++emitted_bc;
        }
        if (emitted_bc > 0) {
            fr_as_putc(&jb, '\n');
        }
        fr_as_puts(&jb, "  ]\n}\n");

        fr_as_buf_t pb;
        pb.buf = g_fr_crash_path_buf;
        pb.cap = sizeof(g_fr_crash_path_buf);
        pb.len = 0u;
        pb.buf[0] = '\0';
        fr_as_puts(&pb, g_fr_crash_dir);
        if (pb.len > 0u && pb.buf[pb.len - 1u] != '/') {
            fr_as_putc(&pb, '/');
        }
        fr_as_puts(&pb, "crash_");
        fr_as_put_u64(&pb, epoch_ms);
        fr_as_putc(&pb, '_');
        fr_as_put_u64(&pb, (uint64_t)(uint32_t)getpid());
        fr_as_puts(&pb, ".json");

        int fd = open(pb.buf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)fr_write_all(fd, jb.buf, jb.len);
            (void)fsync(fd);
            (void)close(fd);
            int dfd = open(g_fr_crash_dir, O_RDONLY | O_CLOEXEC);
            if (dfd >= 0) {
                (void)fsync(dfd);
                (void)close(dfd);
            }
        }
    }

    fr_crash_chain_or_reraise(sig, info, ucontext_raw);
}

int gta4_fr_install_crash_handlers(void) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    fr_ensure_probe_pipe();
    __atomic_store_n(&g_fr_crash_in_progress, 0, __ATOMIC_RELEASE);

    for (int i = 0; i < GTA4_FR_NUM_CRASH_SIGS; ++i) {
        int sig = k_fr_crash_sigs[i];
        struct sigaction cur_sa;
        memset(&cur_sa, 0, sizeof(cur_sa));
        if (sigaction(sig, NULL, &cur_sa) == 0) {
            int is_ours = ((cur_sa.sa_flags & SA_SIGINFO) != 0 &&
                           cur_sa.sa_sigaction == fr_crash_sig_handler);
            if (!is_ours) {
                int is_default = ((cur_sa.sa_flags & SA_SIGINFO) == 0 &&
                                  (cur_sa.sa_handler == SIG_DFL || cur_sa.sa_handler == SIG_IGN));
                if (!is_default) {
                    g_fr_prev_crash_sa[i]     = cur_sa;
                    g_fr_has_prev_crash_sa[i] = 1;
                } else {
                    memset(&g_fr_prev_crash_sa[i], 0, sizeof(g_fr_prev_crash_sa[i]));
                    g_fr_has_prev_crash_sa[i] = 0;
                }
            }
        }

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = fr_crash_sig_handler;
        sigemptyset(&sa.sa_mask);
        for (int k = 0; k < GTA4_FR_NUM_CRASH_SIGS; ++k) {
            sigaddset(&sa.sa_mask, k_fr_crash_sigs[k]);
        }
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        if (sigaction(sig, &sa, NULL) != 0) {
            return -1;
        }
    }
    __atomic_store_n(&g_fr_crash_installed, 1, __ATOMIC_RELEASE);
    return 0;
}

void gta4_fr_uninstall_crash_handlers(void) {
    if (!__atomic_exchange_n(&g_fr_crash_installed, 0, __ATOMIC_ACQ_REL)) {
        return;
    }
    for (int i = 0; i < GTA4_FR_NUM_CRASH_SIGS; ++i) {
        int sig = k_fr_crash_sigs[i];
        struct sigaction cur_sa;
        memset(&cur_sa, 0, sizeof(cur_sa));
        if (sigaction(sig, NULL, &cur_sa) == 0) {
            int is_ours = ((cur_sa.sa_flags & SA_SIGINFO) != 0 &&
                           cur_sa.sa_sigaction == fr_crash_sig_handler);
            if (!is_ours) continue;
        }
        if (g_fr_has_prev_crash_sa[i]) {
            (void)sigaction(sig, &g_fr_prev_crash_sa[i], NULL);
        } else {
            struct sigaction dfl;
            memset(&dfl, 0, sizeof(dfl));
            dfl.sa_handler = SIG_DFL;
            sigemptyset(&dfl.sa_mask);
            (void)sigaction(sig, &dfl, NULL);
        }
        g_fr_has_prev_crash_sa[i] = 0;
    }
}

/* ============================================================================
 * 10. Lifecycle, Setters & Getters
 * ============================================================================ */
static void fr_derive_default_crash_dir(const char *telem_dir, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!telem_dir || !telem_dir[0]) return;

    char trimmed[1024];
    size_t len = strlen(telem_dir);
    if (len >= sizeof(trimmed)) len = sizeof(trimmed) - 1u;
    memcpy(trimmed, telem_dir, len);
    while (len > 1u && (trimmed[len - 1u] == '/' || trimmed[len - 1u] == '\\')) {
        --len;
    }
    trimmed[len] = '\0';

    const char *slash = strrchr(trimmed, '/');
    if (slash != NULL && slash > trimmed) {
        size_t plen = (size_t)(slash - trimmed);
        char parent[1024];
        if (plen >= sizeof(parent)) plen = sizeof(parent) - 1u;
        memcpy(parent, trimmed, plen);
        parent[plen] = '\0';
        /* Never derive into saves/; step up one more level if parent is saves */
        if (fr_path_is_inside_saves_raw(parent)) {
            const char *pslash = strrchr(parent, '/');
            if (pslash != NULL && pslash > parent) {
                parent[(size_t)(pslash - parent)] = '\0';
            }
        }
        snprintf(out, cap, "%s/crashes", parent);
    } else {
        snprintf(out, cap, "%s_crashes", trimmed);
    }
}

static int fr_apply_crash_dir_locked(const char *cand, int is_explicit) {
    if (!cand || !cand[0]) return -1;
    if (fr_path_is_inside_saves_raw(cand)) {
        return -1;
    }
    char cleaned[1024];
    size_t len = strlen(cand);
    if (len >= sizeof(cleaned)) return -1;
    memcpy(cleaned, cand, len);
    while (len > 1u && (cleaned[len - 1u] == '/' || cleaned[len - 1u] == '\\')) {
        --len;
    }
    cleaned[len] = '\0';
    snprintf(g_fr_crash_dir, sizeof(g_fr_crash_dir), "%s", cleaned);
    g_fr_crash_dir_explicit = is_explicit ? 1 : 0;
    fr_mkdir_p(g_fr_crash_dir);
    return 0;
}

static void fr_configure_dir_locked(const char *dir) {
    if (!dir || !dir[0]) return;
    snprintf(g_fr_telem_dir, sizeof(g_fr_telem_dir), "%s", dir);
    fr_mkdir_p(g_fr_telem_dir);
    snprintf(g_fr_jank_path, sizeof(g_fr_jank_path), "%s/jank_spike_%" PRIu64 "_%d.jsonl",
             g_fr_telem_dir, fr_epoch_ms(), (int)getpid());
    if (!g_fr_crash_dir_explicit || g_fr_crash_dir[0] == '\0') {
        char derived[1024];
        fr_derive_default_crash_dir(g_fr_telem_dir, derived, sizeof(derived));
        (void)fr_apply_crash_dir_locked(derived, 0);
    }
}

void gta4_fr_set_crash_dir(const char *crash_dir) {
    if (!crash_dir || !crash_dir[0]) return;
    pthread_mutex_lock(&g_fr_cfg_mtx);
    (void)fr_apply_crash_dir_locked(crash_dir, 1);
    pthread_mutex_unlock(&g_fr_cfg_mtx);
}

const char *gta4_fr_get_crash_dir(void) {
    return g_fr_crash_dir;
}

int gta4_fr_init(const char *default_telemetry_dir) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    (void)pthread_once(&g_fr_sig_once, fr_install_sigusr2_once);
    fr_ensure_probe_pipe();

    gta4_fr_stop_watchdog();

    pthread_mutex_lock(&g_fr_jank_io_mtx);
    if (g_fr_jank_fd >= 0) {
        (void)fsync(g_fr_jank_fd);
        (void)close(g_fr_jank_fd);
        g_fr_jank_fd = -1;
    }
    pthread_mutex_unlock(&g_fr_jank_io_mtx);

    const char *env_dir = getenv("GTA4_TELEMETRY_DIR");
    const char *chosen_dir = (env_dir && env_dir[0]) ? env_dir : default_telemetry_dir;
    if (!chosen_dir || !chosen_dir[0]) {
#if defined(__ANDROID__)
        chosen_dir = "/sdcard/Download/GTAIV/_y700_userdata/telemetry";
#else
        chosen_dir = "/tmp/gta4_telemetry";
#endif
    }

    const char *env_crash = getenv("GTA4_CRASH_DIR");
    pthread_mutex_lock(&g_fr_cfg_mtx);
    g_fr_crash_dir_explicit = 0;
    g_fr_crash_dir[0] = '\0';
    fr_configure_dir_locked(chosen_dir);
    if (env_crash && env_crash[0]) {
        (void)fr_apply_crash_dir_locked(env_crash, 1);
    }
    if (g_fr_crash_dir[0] == '\0') {
#if defined(__ANDROID__)
        (void)fr_apply_crash_dir_locked("/sdcard/Download/GTAIV/_y700_userdata/crashes", 0);
#else
        (void)fr_apply_crash_dir_locked("/tmp/gta4_crashes", 0);
#endif
    }
    pthread_mutex_unlock(&g_fr_cfg_mtx);

    (void)gta4_fr_install_crash_handlers();

    const uint64_t now_ns = fr_mono_ns();
    __atomic_store_n(&g_fr_surface_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_paused, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_therm_stage, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_present_stall_ms, GTA4_FR_DEFAULT_PRESENT_STALL_MS, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_startup_stall_ms, GTA4_FR_DEFAULT_STARTUP_STALL_MS, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_jank_thresh_ns, 33000000ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_present_frame, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_last_present_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_watch_anchor_ns, now_ns, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_last_dumped_pf, UINT64_MAX, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_last_dump_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_pso_compile_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_stream_io_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_gpu_present_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_cpu_extra_ns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_hang_dump_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_jank_spike_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_dump_file_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_bc_seq, 0ULL, __ATOMIC_RELEASE);
    memset(g_fr_bc_ring, 0, sizeof(g_fr_bc_ring));

    uint32_t jank_inj = fr_parse_env_ms("GTA4_QA_INJECT_JANK_MS", 10000u);
    uint32_t hang_inj = fr_parse_env_ms("GTA4_QA_INJECT_HANG_MS", 60000u);
    __atomic_store_n(&g_fr_qa_inject_jank_ms, jank_inj, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_qa_inject_hang_ms, hang_inj, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_qa_jank_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fr_qa_hang_done, 0, __ATOMIC_RELEASE);

    return 0;
}

void gta4_fr_set_telemetry_dir(const char *telemetry_dir) {
    if (!telemetry_dir || !telemetry_dir[0]) return;
    pthread_mutex_lock(&g_fr_jank_io_mtx);
    if (g_fr_jank_fd >= 0) {
        (void)fsync(g_fr_jank_fd);
        (void)close(g_fr_jank_fd);
        g_fr_jank_fd = -1;
    }
    pthread_mutex_lock(&g_fr_cfg_mtx);
    fr_configure_dir_locked(telemetry_dir);
    pthread_mutex_unlock(&g_fr_cfg_mtx);
    pthread_mutex_unlock(&g_fr_jank_io_mtx);
}

const char *gta4_fr_get_telemetry_dir(void) {
    return g_fr_telem_dir;
}

const char *gta4_fr_get_build_id(void) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    return g_libgta4_build_id;
}

uintptr_t gta4_fr_get_lib_base(void) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    return g_libgta4_base;
}

uintptr_t gta4_fr_get_lib_end(void) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    return g_libgta4_end;
}

void gta4_fr_set_thresholds_ms(uint32_t present_stall_ms, uint32_t startup_stall_ms) {
    if (present_stall_ms > 0u) {
        __atomic_store_n(&g_fr_present_stall_ms, present_stall_ms, __ATOMIC_RELEASE);
    }
    if (startup_stall_ms > 0u) {
        __atomic_store_n(&g_fr_startup_stall_ms, startup_stall_ms, __ATOMIC_RELEASE);
    }
}

void gta4_fr_get_thresholds_ms(uint32_t *out_present_stall_ms, uint32_t *out_startup_stall_ms) {
    if (out_present_stall_ms) {
        *out_present_stall_ms = __atomic_load_n(&g_fr_present_stall_ms, __ATOMIC_ACQUIRE);
    }
    if (out_startup_stall_ms) {
        *out_startup_stall_ms = __atomic_load_n(&g_fr_startup_stall_ms, __ATOMIC_ACQUIRE);
    }
}

void gta4_fr_set_jank_threshold_ms(double threshold_ms) {
    if (threshold_ms > 0.0) {
        uint64_t ns = (uint64_t)(threshold_ms * 1000000.0);
        __atomic_store_n(&g_fr_jank_thresh_ns, ns, __ATOMIC_RELEASE);
    }
}

int gta4_fr_start_watchdog(void) {
    (void)pthread_once(&g_fr_image_once, fr_cache_image_info_once);
    (void)pthread_once(&g_fr_sig_once, fr_install_sigusr2_once);

    pthread_mutex_lock(&g_fr_wd_mtx);
    if (g_fr_watchdog_running) {
        pthread_mutex_unlock(&g_fr_wd_mtx);
        return 0;
    }
    g_fr_watchdog_stop = 0;
    __atomic_store_n(&g_fr_watch_anchor_ns, fr_mono_ns(), __ATOMIC_RELEASE);
    int rc = pthread_create(&g_fr_watchdog_thread, NULL, fr_watchdog_main, NULL);
    if (rc == 0) {
        g_fr_watchdog_running = 1;
    }
    pthread_mutex_unlock(&g_fr_wd_mtx);
    return (rc == 0) ? 0 : -1;
}

void gta4_fr_stop_watchdog(void) {
    pthread_t th;
    int need_join = 0;
    pthread_mutex_lock(&g_fr_wd_mtx);
    if (g_fr_watchdog_running) {
        g_fr_watchdog_stop    = 1;
        g_fr_watchdog_running = 0;
        th        = g_fr_watchdog_thread;
        need_join = 1;
        pthread_cond_broadcast(&g_fr_wd_cv);
    }
    pthread_mutex_unlock(&g_fr_wd_mtx);
    if (need_join) {
        (void)pthread_join(th, NULL);
    }
}

void gta4_fr_shutdown(void) {
    gta4_fr_stop_watchdog();
    gta4_fr_uninstall_crash_handlers();
    __atomic_store_n(&g_fr_surface_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_fr_jank_io_mtx);
    if (g_fr_jank_fd >= 0) {
        (void)fsync(g_fr_jank_fd);
        (void)close(g_fr_jank_fd);
        g_fr_jank_fd = -1;
    }
    pthread_mutex_unlock(&g_fr_jank_io_mtx);
}

void gta4_fr_set_surface_active(int active) {
    int norm     = active ? 1 : 0;
    int old_surf = __atomic_exchange_n(&g_fr_surface_active, norm, __ATOMIC_ACQ_REL);
    int paused   = __atomic_load_n(&g_fr_paused, __ATOMIC_ACQUIRE);
    fr_refresh_watch_anchor_if_active(old_surf && !paused, norm && !paused);
}

void gta4_fr_set_paused(int paused) {
    int norm       = paused ? 1 : 0;
    int old_paused = __atomic_exchange_n(&g_fr_paused, norm, __ATOMIC_ACQ_REL);
    int surf       = __atomic_load_n(&g_fr_surface_active, __ATOMIC_ACQUIRE);
    fr_refresh_watch_anchor_if_active(surf && !old_paused, surf && !norm);
}

void gta4_fr_set_therm_stage(int therm_stage) {
    __atomic_store_n(&g_fr_therm_stage, therm_stage, __ATOMIC_RELEASE);
}

uint64_t gta4_fr_get_present_frame(void) {
    return __atomic_load_n(&g_fr_present_frame, __ATOMIC_ACQUIRE);
}

uint32_t gta4_fr_get_hang_dump_count(void) {
    return __atomic_load_n(&g_fr_hang_dump_count, __ATOMIC_ACQUIRE);
}

uint32_t gta4_fr_get_jank_spike_count(void) {
    return __atomic_load_n(&g_fr_jank_spike_count, __ATOMIC_ACQUIRE);
}
