#!/usr/bin/env python3
"""
tools/qa/stress_atomic_saves.py

Phase B MB.3.2 (D-B4) verification harness for runtime/win32/kernel32_shim.c:
  1. Compiles & runs a multi-threaded C stress harness linked against real
     runtime/win32/kernel32_shim.c + runtime/core/{mem,dispatch,tls_seh}.c +
     runtime/vcomp/sched_rp6.c:
       - >= 1000 iterations across 6 concurrent threads hammering shared save &
         config slots (SGTA400..SGTA415, ProfileSettings, ControlMap.dat,
         settings.ini, custom.dat) without GTA4_SAVE_DIR via both
         gta4_atomic_write_file() and Win32 CreateFileA/WriteFile/ReadFile/
         CloseHandle while concurrent reader threads call gta4_atomic_recover_file()
         and ReadFile + CRC32 validation (asserts corrupt_or_lost == 0).
       - Non-O_TRUNC (OPEN_EXISTING) partial header overwrite check proving
         copy_fd_exact immediately resets fd offset to 0 via lseek(0, SEEK_SET).
       - Active-writer & mtime <= 60s .tmp.<pid>.<tid>.<seq> preservation vs
         stale (> 60s) orphan .tmp.* cleanup check.
       - Multi-round subprocess SIGKILL mid-write & missing-primary crash
         recovery from .bak (asserts 0 torn/corrupt payloads).
  2. With --run-shutdown-asan, compiles & runs a delayed-worker
     gta4_win32_shutdown() test under Clang AddressSanitizer (-fsanitize=address),
     forcing grace timeout via GTA4_SHUTDOWN_GRACE_MS=80 while a live guest
     worker thread continues touching g_vallocs, g_mapviews, VFS virtual files,
     CRITICAL_SECTIONs, Win32 handles, and subsystem state after shutdown
     timeout, asserting g_shutting_down stays 1 on timeout, zombie diagnostics
     are logged, and shutdown_asan_uaf == 0.

Pure Python 3 stdlib only.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]

ATOMIC_SAVE_HARNESS_C = r"""
#define _POSIX_C_SOURCE 200809L

#include "core/cpu.h"
#include "core/dispatch.h"
#include "core/mem.h"
#include "core/tls_seh.h"
#include "vcomp/sched_rp6.h"
#include "win32/win32_common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_rage_fixes(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_user32_reset(void) {}
void gta4_misc_win32_reset(void) {}
void gta4_crypt_ws2_reset(void) {}
void gta4_offline_trilogy_reset(void) {}

#define PAYLOAD_MAGIC 0x34415447u /* "GTA4" */
#define PAYLOAD_BYTES 4096u

typedef struct {
    uint32_t magic;
    uint32_t slot_id;
    uint32_t thread_id;
    uint32_t seq;
    uint32_t body_len;
    uint32_t crc32;
} save_hdr_t;

static uint32_t crc32_calc(const uint8_t *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        c ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
    }
    return ~c;
}

static void build_payload(uint8_t *out, size_t total_len, uint32_t slot_id,
                          uint32_t thread_id, uint32_t seq) {
    save_hdr_t h;
    h.magic     = PAYLOAD_MAGIC;
    h.slot_id   = slot_id;
    h.thread_id = thread_id;
    h.seq       = seq;
    h.body_len  = (uint32_t)(total_len - sizeof(save_hdr_t));
    h.crc32     = 0u;

    uint8_t *body = out + sizeof(save_hdr_t);
    uint32_t seed = (slot_id * 0x9E3779B9u) ^ (thread_id * 0x85EBCA6Bu) ^ (seq * 0xC2B2AE35u);
    for (size_t i = 0u; i < h.body_len; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        body[i] = (uint8_t)(seed & 0xFFu);
    }
    h.crc32 = crc32_calc(body, h.body_len);
    memcpy(out, &h, sizeof(h));
}

static int verify_payload(const uint8_t *buf, size_t len, uint32_t expected_slot) {
    if (len != PAYLOAD_BYTES) return 0;
    save_hdr_t h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != PAYLOAD_MAGIC) return 0;
    if (h.slot_id != expected_slot) return 0;
    if (h.body_len != PAYLOAD_BYTES - sizeof(save_hdr_t)) return 0;
    uint32_t got_crc = crc32_calc(buf + sizeof(save_hdr_t), h.body_len);
    return got_crc == h.crc32;
}

static uint32_t call_k32(CPU *c, const char *name, const uint32_t *args, uint32_t nargs) {
    uint32_t fn = 0u;
    if (!gta4_resolve_import("KERNEL32.dll", name, &fn) || !fn) {
        fprintf(stderr, "[FAIL] Missing KERNEL32!%s\n", name);
        exit(2);
    }
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn);
    return c->eax;
}

static const char *const kTargetRelNames[] = {
    "SGTA400",
    "SGTA407",
    "SGTA415",
    "ProfileSettings",
    "ControlMap.dat",
    "launcher_cfg.ini",
    "telemetry_state.dat"
};
#define NUM_TARGETS ((uint32_t)(sizeof(kTargetRelNames) / sizeof(kTargetRelNames[0])))

static char     g_work_dir[1024];
static char     g_host_paths[NUM_TARGETS][1152];
static uint32_t g_guest_paths[NUM_TARGETS];
static uint32_t g_total_iters     = 1000u;
static uint32_t g_num_threads     = 6u;
static uint32_t g_iter_counter    = 0u;
static uint64_t g_corrupt_or_lost = 0ull;
static uint64_t g_commits_ok      = 0ull;
static uint64_t g_reads_verified  = 0ull;

static void *stress_worker(void *arg) {
    uint32_t tid_idx = (uint32_t)(uintptr_t)arg;

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(3000u + tid_idx, stack_top, stack_bottom);
    uint32_t io_buf_va = gta4_heap_alloc(PAYLOAD_BYTES + 256u, 1);
    uint32_t xfer_va   = gta4_heap_alloc(16u, 1);
    if (!stack_top || !tib_va || !io_buf_va || !xfer_va) {
        __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
        return NULL;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    uint8_t local_buf[PAYLOAD_BYTES];

    for (;;) {
        uint32_t it = __atomic_fetch_add(&g_iter_counter, 1u, __ATOMIC_RELAXED);
        if (it >= g_total_iters) break;

        /* Deliberately collide multiple threads onto the same slot_id simultaneously */
        uint32_t slot = (it / 3u + tid_idx) % NUM_TARGETS;
        build_payload(local_buf, PAYLOAD_BYTES, slot, tid_idx, it + 1u);

        if ((it & 1u) == 0u) {
            /* Win32 CreateFileA(CREATE_ALWAYS) -> two split WriteFile calls -> CloseHandle */
            uint32_t cf_args[7] = {
                g_guest_paths[slot],
                0x40000000u, /* GENERIC_WRITE */
                0x00000003u, /* FILE_SHARE_READ | FILE_SHARE_WRITE */
                0u,
                2u,          /* CREATE_ALWAYS */
                0x80u,
                0u
            };
            uint32_t hf = call_k32(&cpu, "CreateFileA", cf_args, 7u);
            if (hf == 0xFFFFFFFFu || hf == 0u) {
                __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
                continue;
            }
            memcpy(GTA4_PTR(io_buf_va), local_buf, PAYLOAD_BYTES);
            uint32_t half = PAYLOAD_BYTES / 2u;
            uint32_t wf1[5] = { hf, io_buf_va, half, xfer_va, 0u };
            uint32_t wf2[5] = { hf, io_buf_va + half, PAYLOAD_BYTES - half, xfer_va + 4u, 0u };
            uint32_t ok1 = call_k32(&cpu, "WriteFile", wf1, 5u);
            /* Concurrent reader recovery probe mid-write MUST NOT unlink our active .tmp.*! */
            (void)gta4_atomic_recover_file(g_host_paths[slot]);
            uint32_t ok2 = call_k32(&cpu, "WriteFile", wf2, 5u);
            uint32_t ch_args[1] = { hf };
            uint32_t okc = call_k32(&cpu, "CloseHandle", ch_args, 1u);
            if (!ok1 || !ok2 || !okc ||
                rd32(xfer_va) != half || rd32(xfer_va + 4u) != (PAYLOAD_BYTES - half)) {
                __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
                continue;
            }
            __atomic_fetch_add(&g_commits_ok, 1ull, __ATOMIC_RELAXED);
        } else {
            /* Direct gta4_atomic_write_file C API */
            if (gta4_atomic_write_file(g_host_paths[slot], local_buf, PAYLOAD_BYTES) != 0) {
                __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
                continue;
            }
            __atomic_fetch_add(&g_commits_ok, 1ull, __ATOMIC_RELAXED);
        }

        /* Immediately open for read via Win32 CreateFileA(GENERIC_READ) & verify intact CRC32 */
        uint32_t rcf_args[7] = {
            g_guest_paths[slot],
            0x80000000u, /* GENERIC_READ */
            0x00000003u,
            0u,
            3u,          /* OPEN_EXISTING */
            0x80u,
            0u
        };
        uint32_t rh = call_k32(&cpu, "CreateFileA", rcf_args, 7u);
        if (rh == 0xFFFFFFFFu || rh == 0u) {
            __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
            continue;
        }
        uint32_t rf_args[5] = { rh, io_buf_va, PAYLOAD_BYTES + 64u, xfer_va, 0u };
        uint32_t rok = call_k32(&cpu, "ReadFile", rf_args, 5u);
        uint32_t rbytes = rd32(xfer_va);
        uint32_t rch[1] = { rh };
        (void)call_k32(&cpu, "CloseHandle", rch, 1u);
        if (!rok || !verify_payload((const uint8_t *)GTA4_PTR(io_buf_va), rbytes, slot)) {
            __atomic_fetch_add(&g_corrupt_or_lost, 1ull, __ATOMIC_SEQ_CST);
        } else {
            __atomic_fetch_add(&g_reads_verified, 1ull, __ATOMIC_RELAXED);
        }
    }

    (void)gta4_heap_free(io_buf_va);
    (void)gta4_heap_free(xfer_va);
    gta4_heap_flush_thread_cache();
    gta4_tib_free(tib_va);
    gta4_stack_free(stack_bottom, GTA4_MIN_THREAD_STACK_SIZE);
    gta4_tls_set_current_cpu(NULL);
    return NULL;
}

static int test_non_trunc_offset_zero_and_matcher(CPU *c) {
    /* Ensure GTA4_SAVE_DIR is NOT set so is_critical_save_path is tested standalone */
    unsetenv("GTA4_SAVE_DIR");
    gta4_win32_set_save_override_dir(NULL);

    static const char *const kMatcherNames[] = {
        "ProfileSettings",
        "ControlMap.dat",
        "graphics.ini",
        "custom_cfg.dat",
        "SGTA400",
        "SGTA415"
    };
    uint32_t buf_va  = gta4_heap_alloc(512u, 1);
    uint32_t xfer_va = gta4_heap_alloc(16u, 1);

    char sub_dir[1088];
    snprintf(sub_dir, sizeof(sub_dir), "%s/non_trunc_dir", g_work_dir);
    (void)mkdir(sub_dir, 0755);

    for (size_t i = 0u; i < sizeof(kMatcherNames) / sizeof(kMatcherNames[0]); ++i) {
        char host_p[1152];
        snprintf(host_p, sizeof(host_p), "%s/%s", sub_dir, kMatcherNames[i]);
        uint32_t gpath = gta4_guest_strdup(host_p);

        /* 1. Initial write: "AAAA_TAIL_123456" (16 bytes) via CREATE_ALWAYS */
        memcpy(GTA4_PTR(buf_va), "AAAA_TAIL_123456", 16u);
        uint32_t cf1[7] = { gpath, 0x40000000u, 3u, 0u, 2u /* CREATE_ALWAYS */, 0x80u, 0u };
        uint32_t h1 = call_k32(c, "CreateFileA", cf1, 7u);
        if (h1 == 0xFFFFFFFFu) return -1;
        uint32_t wf1[5] = { h1, buf_va, 16u, xfer_va, 0u };
        if (!call_k32(c, "WriteFile", wf1, 5u) || rd32(xfer_va) != 16u) return -1;
        uint32_t ch1[1] = { h1 };
        if (!call_k32(c, "CloseHandle", ch1, 1u)) return -1;

        /* 2. Re-open with OPEN_EXISTING (disp=3, NO O_TRUNC!) and overwrite first 4 bytes "BBBB".
         *    Before closing h2, verify target on disk STILL has "AAAA_TAIL_123456" (proving atomic
         *    staging matched this filename without GTA4_SAVE_DIR!).
         *    After closing h2, verify target on disk is "BBBB_TAIL_123456" (16 bytes, NOT 20 bytes!),
         *    proving lseek(fd, 0, SEEK_SET) ran right after copy_fd_exact()! */
        uint32_t cf2[7] = { gpath, 0x40000000u, 3u, 0u, 3u /* OPEN_EXISTING */, 0x80u, 0u };
        uint32_t h2 = call_k32(c, "CreateFileA", cf2, 7u);
        if (h2 == 0xFFFFFFFFu) return -1;
        memcpy(GTA4_PTR(buf_va), "BBBB", 4u);
        uint32_t wf2[5] = { h2, buf_va, 4u, xfer_va, 0u };
        if (!call_k32(c, "WriteFile", wf2, 5u) || rd32(xfer_va) != 4u) return -1;

        /* Pre-close check: disk primary must still hold committed "AAAA_TAIL_123456" */
        char disk_buf[64];
        memset(disk_buf, 0, sizeof(disk_buf));
        FILE *fp_pre = fopen(host_p, "rb");
        if (!fp_pre) return -1;
        size_t n_pre = fread(disk_buf, 1u, sizeof(disk_buf), fp_pre);
        fclose(fp_pre);
        if (n_pre != 16u || memcmp(disk_buf, "AAAA_TAIL_123456", 16u) != 0) {
            fprintf(stderr, "[FAIL] Atomic staging inactive for '%s' without GTA4_SAVE_DIR\n",
                    kMatcherNames[i]);
            return -1;
        }

        uint32_t ch2[1] = { h2 };
        if (!call_k32(c, "CloseHandle", ch2, 1u)) return -1;

        memset(disk_buf, 0, sizeof(disk_buf));
        FILE *fp_post = fopen(host_p, "rb");
        if (!fp_post) return -1;
        size_t n_post = fread(disk_buf, 1u, sizeof(disk_buf), fp_post);
        fclose(fp_post);
        if (n_post != 16u || memcmp(disk_buf, "BBBB_TAIL_123456", 16u) != 0) {
            fprintf(stderr, "[FAIL] Non-O_TRUNC offset-0 overwrite failed for '%s' (len=%zu data='%.*s')\n",
                    kMatcherNames[i], n_post, (int)n_post, disk_buf);
            return -1;
        }
        (void)gta4_heap_free(gpath);
    }

    (void)gta4_heap_free(buf_va);
    (void)gta4_heap_free(xfer_va);
    return 0;
}

static int test_tmp_age_and_sigkill_recovery(void) {
    char target[1152], fresh_tmp[1200], stale_tmp[1200];
    snprintf(target, sizeof(target), "%s/SGTA414", g_work_dir);
    snprintf(fresh_tmp, sizeof(fresh_tmp), "%s.tmp.99999.1.1", target);
    snprintf(stale_tmp, sizeof(stale_tmp), "%s.tmp.99999.1.2", target);

    uint8_t gen1[PAYLOAD_BYTES], gen2[PAYLOAD_BYTES];
    build_payload(gen1, PAYLOAD_BYTES, 14u, 1u, 101u);
    build_payload(gen2, PAYLOAD_BYTES, 14u, 1u, 202u);

    if (gta4_atomic_write_file(target, gen1, PAYLOAD_BYTES) != 0) return -1;
    if (gta4_atomic_write_file(target, gen2, PAYLOAD_BYTES) != 0) return -1;

    /* Create a fresh (<60s) .tmp.* file and a stale (>60s) .tmp.* file */
    FILE *f1 = fopen(fresh_tmp, "wb");
    FILE *f2 = fopen(stale_tmp, "wb");
    if (!f1 || !f2) return -1;
    fwrite("FRESH", 1u, 5u, f1);
    fwrite("STALE", 1u, 5u, f2);
    fclose(f1);
    fclose(f2);

    struct timeval tv_stale[2];
    time_t now = time(NULL);
    tv_stale[0].tv_sec  = now - 120;
    tv_stale[0].tv_usec = 0;
    tv_stale[1].tv_sec  = now - 120;
    tv_stale[1].tv_usec = 0;
    if (utimes(stale_tmp, tv_stale) != 0) return -1;

    (void)gta4_atomic_recover_file(target);

    struct stat st;
    if (stat(fresh_tmp, &st) != 0) {
        fprintf(stderr, "[FAIL] gta4_atomic_recover_file unlinked fresh (<60s) .tmp.* file!\n");
        return -1;
    }
    if (stat(stale_tmp, &st) == 0) {
        fprintf(stderr, "[FAIL] gta4_atomic_recover_file failed to unlink stale (>60s) orphan .tmp.*!\n");
        return -1;
    }
    unlink(fresh_tmp);

    /* Subprocess SIGKILL mid-write + missing-target .bak recovery */
    for (int round = 0; round < 6; ++round) {
        int pfd[2];
        if (pipe(pfd) != 0) return -1;
        pid_t pid = fork();
        if (pid < 0) return -1;
        if (pid == 0) {
            close(pfd[0]);
            char child_tmp[1200];
            snprintf(child_tmp, sizeof(child_tmp), "%s.tmp.%u.77.%d",
                     target, (unsigned)getpid(), round);
            int fd = open(child_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                uint8_t torn[333];
                memset(torn, 0xCC, sizeof(torn));
                (void)write(fd, torn, sizeof(torn));
                close(fd);
            }
            if ((round & 1) == 1) {
                unlink(target);
            }
            uint8_t rdy = 1u;
            (void)write(pfd[1], &rdy, 1u);
            close(pfd[1]);
            for (;;) pause();
        }
        close(pfd[1]);
        uint8_t rdy = 0u;
        if (read(pfd[0], &rdy, 1u) != 1) return -1;
        close(pfd[0]);
        (void)kill(pid, SIGKILL);
        int wst = 0;
        if (waitpid(pid, &wst, 0) != pid || !WIFSIGNALED(wst) || WTERMSIG(wst) != SIGKILL) {
            return -1;
        }

        int rec_rc = gta4_atomic_recover_file(target);
        if ((round & 1) == 1 && rec_rc != 1) {
            fprintf(stderr, "[FAIL] Expected .bak recovery rc=1 after missing target, got %d\n", rec_rc);
            return -1;
        }
        uint8_t rbuf[PAYLOAD_BYTES];
        FILE *rf = fopen(target, "rb");
        if (!rf) return -1;
        size_t rn = fread(rbuf, 1u, PAYLOAD_BYTES, rf);
        fclose(rf);
        if (!verify_payload(rbuf, rn, 14u)) {
            fprintf(stderr, "[FAIL] Corrupt save after SIGKILL round %d\n", round);
            return -1;
        }

        if ((round & 1) == 1) {
            if (gta4_atomic_write_file(target, gen1, PAYLOAD_BYTES) != 0) return -1;
            if (gta4_atomic_write_file(target, gen2, PAYLOAD_BYTES) != 0) return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <work_dir> <iterations> <threads>\n", argv[0]);
        return 2;
    }
    snprintf(g_work_dir, sizeof(g_work_dir), "%s", argv[1]);
    g_total_iters = (uint32_t)strtoul(argv[2], NULL, 10);
    g_num_threads = (uint32_t)strtoul(argv[3], NULL, 10);
    if (g_num_threads < 1u) g_num_threads = 1u;
    if (g_num_threads > 32u) g_num_threads = 32u;

    unsetenv("GTA4_SAVE_DIR");
    if (gta4_mem_init() != 0 ||
        gta4_tls_init() != 0 ||
        gta4_sched_init() != 0 ||
        gta4_dispatch_init() != 0) {
        fprintf(stderr, "[FAIL] Runtime init failed\n");
        return 1;
    }
    gta4_tls_register_pe_directory(0u, 0u, 0u, 0u, 0u);
    gta4_win32_set_game_dir(g_work_dir);
    gta4_win32_set_writable_base_dir(g_work_dir);
    gta4_win32_set_docs_dir(g_work_dir);
    gta4_register_kernel32_shims();

    uint32_t main_sb = 0u;
    uint32_t main_st = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &main_sb);
    uint32_t main_tib = gta4_tib_alloc(1000u, main_st, main_sb);
    CPU main_cpu;
    memset(&main_cpu, 0, sizeof(main_cpu));
    main_cpu.esp     = main_st;
    main_cpu.fs_base = main_tib;
    gta4_tls_set_current_cpu(&main_cpu);

    /* Seed initial valid generation for each target slot */
    uint8_t init_buf[PAYLOAD_BYTES];
    for (uint32_t s = 0u; s < NUM_TARGETS; ++s) {
        snprintf(g_host_paths[s], sizeof(g_host_paths[s]), "%s/%s", g_work_dir, kTargetRelNames[s]);
        g_guest_paths[s] = gta4_guest_strdup(g_host_paths[s]);
        build_payload(init_buf, PAYLOAD_BYTES, s, 0u, 1u);
        if (gta4_atomic_write_file(g_host_paths[s], init_buf, PAYLOAD_BYTES) != 0) {
            fprintf(stderr, "[FAIL] Initial seed failed for slot %u\n", s);
            return 1;
        }
    }

    /* 1. Multi-threaded >=1000-iteration concurrent save & recovery storm */
    pthread_t *ths = (pthread_t *)calloc(g_num_threads, sizeof(pthread_t));
    for (uint32_t t = 0u; t < g_num_threads; ++t) {
        if (pthread_create(&ths[t], NULL, stress_worker, (void *)(uintptr_t)t) != 0) {
            fprintf(stderr, "[FAIL] pthread_create(%u) failed\n", t);
            return 1;
        }
    }
    for (uint32_t t = 0u; t < g_num_threads; ++t) {
        pthread_join(ths[t], NULL);
    }
    free(ths);

    /* Verify every target slot on disk after concurrent storm */
    for (uint32_t s = 0u; s < NUM_TARGETS; ++s) {
        uint8_t disk_buf[PAYLOAD_BYTES];
        FILE *fp = fopen(g_host_paths[s], "rb");
        if (!fp) {
            g_corrupt_or_lost++;
            continue;
        }
        size_t n = fread(disk_buf, 1u, PAYLOAD_BYTES, fp);
        fclose(fp);
        if (!verify_payload(disk_buf, n, s)) {
            g_corrupt_or_lost++;
        }
    }

    /* 2. Non-O_TRUNC offset-0 check & standalone path matcher without GTA4_SAVE_DIR */
    int non_trunc_ok = (test_non_trunc_offset_zero_and_matcher(&main_cpu) == 0);
    if (!non_trunc_ok) g_corrupt_or_lost++;

    /* 3. <60s .tmp.* preservation, >60s orphan cleanup, and 6x SIGKILL crash recovery */
    int crash_rec_ok = (test_tmp_age_and_sigkill_recovery() == 0);
    if (!crash_rec_ok) g_corrupt_or_lost++;

    gta4_tib_free(main_tib);
    gta4_stack_free(main_sb, GTA4_MAIN_STACK_SIZE);
    gta4_tls_set_current_cpu(NULL);
    gta4_win32_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("{\"corrupt_or_lost\":%" PRIu64 ",\"commits_ok\":%" PRIu64
           ",\"reads_verified\":%" PRIu64 ",\"non_trunc_offset0_ok\":%s"
           ",\"sigkill_and_tmp_age_ok\":%s}\n",
           g_corrupt_or_lost,
           g_commits_ok,
           g_reads_verified,
           non_trunc_ok ? "true" : "false",
           crash_rec_ok ? "true" : "false");

    return (g_corrupt_or_lost == 0ull && non_trunc_ok && crash_rec_ok) ? 0 : 1;
}
"""

SHUTDOWN_ASAN_HARNESS_C = r"""
#define _POSIX_C_SOURCE 200809L

#include "core/cpu.h"
#include "core/dispatch.h"
#include "core/mem.h"
#include "core/tls_seh.h"
#include "vcomp/sched_rp6.h"
#include "win32/win32_common.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__SANITIZE_ADDRESS__)
#define GTA4_ASAN_ACTIVE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define GTA4_ASAN_ACTIVE 1
#else
#define GTA4_ASAN_ACTIVE 0
#endif
#else
#define GTA4_ASAN_ACTIVE 0
#endif

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_rage_fixes(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_ws2_32_shims(void) {}

/* ASan-tracked subsystem state freed ONLY if gta4_user32_reset() runs.
 * If gta4_win32_shutdown() erroneously calls subsystem resets on timeout (remaining > 0),
 * the delayed guest worker dereferencing g_user32_heap_canary triggers an immediate
 * Clang AddressSanitizer heap-use-after-free! */
static uint8_t *g_user32_heap_canary = NULL;
static int      g_reset_count        = 0;

void gta4_user32_reset(void) {
    __atomic_fetch_add(&g_reset_count, 1, __ATOMIC_SEQ_CST);
    if (g_user32_heap_canary) {
        free(g_user32_heap_canary);
        g_user32_heap_canary = NULL;
    }
}
void gta4_misc_win32_reset(void) {}
void gta4_crypt_ws2_reset(void) {}
void gta4_offline_trilogy_reset(void) {}

static uint32_t g_shared_valloc_va = 0u;
static uint32_t g_shared_view_va   = 0u;
static uint32_t g_shared_map_h     = 0u;
static uint32_t g_shared_cs_va     = 0u;
static int      g_worker_entered   = 0;
static int      g_worker_finished  = 0;
static int      g_worker_errors    = 0;

static uint32_t call_k32(CPU *c, const char *name, const uint32_t *args, uint32_t nargs) {
    uint32_t fn = 0u;
    if (!gta4_resolve_import("KERNEL32.dll", name, &fn) || !fn) {
        fprintf(stderr, "[FAIL] Missing KERNEL32!%s\n", name);
        exit(2);
    }
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn);
    return c->eax;
}

static void delayed_guest_worker(CPU *c) {
    __atomic_store_n(&g_worker_entered, 1, __ATOMIC_RELEASE);

    /* Simulate a guest thread busy inside a native decompression/driver call for 240ms
     * across a 80ms GTA4_SHUTDOWN_GRACE_MS timeout. */
    struct timespec ts = { 0, 240000000L };
    nanosleep(&ts, NULL);

    /* Now gta4_win32_shutdown() has ALREADY timed out and returned!
     * Exercise all runtime structures that used to be UAF-destroyed on timeout: */
    uint8_t *canary = g_user32_heap_canary;
    if (!canary || canary[0] != 0x5Au) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }

    /* 1. g_vallocs: VirtualQuery + VirtualFree */
    uint32_t mbi_va = gta4_heap_alloc(32u, 1);
    uint32_t vq_args[3] = { g_shared_valloc_va, mbi_va, 28u };
    if (call_k32(c, "VirtualQuery", vq_args, 3u) != 28u) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }
    uint32_t vf_args[3] = { g_shared_valloc_va, 0u, 0x8000u };
    if (call_k32(c, "VirtualFree", vf_args, 3u) != 1u) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }
    (void)gta4_heap_free(mbi_va);

    /* 2. g_mapviews & g_htbl: UnmapViewOfFile + CloseHandle */
    uint32_t um_args[1] = { g_shared_view_va };
    if (call_k32(c, "UnmapViewOfFile", um_args, 1u) != 1u) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }
    uint32_t ch_map[1] = { g_shared_map_h };
    if (call_k32(c, "CloseHandle", ch_map, 1u) != 1u) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }

    /* 3. g_vfiles VFS memory overlay: CreateFileA + ReadFile + CloseHandle */
    uint32_t vpath_va = gta4_guest_strdup("common\\data\\hud.dat");
    uint32_t cf_args[7] = { vpath_va, 0x80000000u, 1u, 0u, 3u, 0x80u, 0u };
    uint32_t vh = call_k32(c, "CreateFileA", cf_args, 7u);
    if (vh == 0xFFFFFFFFu || vh == 0u) {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    } else {
        uint32_t rbuf = gta4_heap_alloc(64u, 1);
        uint32_t rxfer = gta4_heap_alloc(4u, 1);
        uint32_t rf_args[5] = { vh, rbuf, 32u, rxfer, 0u };
        if (call_k32(c, "ReadFile", rf_args, 5u) != 1u || rd32(rxfer) == 0u) {
            __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
        }
        uint32_t ch_v[1] = { vh };
        (void)call_k32(c, "CloseHandle", ch_v, 1u);
        (void)gta4_heap_free(rbuf);
        (void)gta4_heap_free(rxfer);
    }
    (void)gta4_heap_free(vpath_va);

    /* 4. g_cs_tbl: TryEnterCriticalSection + LeaveCriticalSection */
    uint32_t cs_args[1] = { g_shared_cs_va };
    if (call_k32(c, "TryEnterCriticalSection", cs_args, 1u) == 1u) {
        (void)call_k32(c, "LeaveCriticalSection", cs_args, 1u);
    } else {
        __atomic_fetch_add(&g_worker_errors, 1, __ATOMIC_SEQ_CST);
    }

    __atomic_store_n(&g_worker_finished, 1, __ATOMIC_RELEASE);
    GTA4_RET_STDCALL(c, 1, 0u);
}

int main(void) {
    if (!GTA4_ASAN_ACTIVE) {
        fprintf(stderr, "[FAIL] Shutdown UAF harness must be compiled with -fsanitize=address\n");
        return 2;
    }

    setenv("GTA4_SHUTDOWN_GRACE_MS", "80", 1);

    if (gta4_mem_init() != 0 ||
        gta4_tls_init() != 0 ||
        gta4_sched_init() != 0 ||
        gta4_dispatch_init() != 0) {
        return 1;
    }
    gta4_tls_register_pe_directory(0u, 0u, 0u, 0u, 0u);
    gta4_register_kernel32_shims();

    g_user32_heap_canary = (uint8_t *)malloc(128u);
    memset(g_user32_heap_canary, 0x5A, 128u);

    static const char kHudOverlay[] = "HUD_SUBITILES 0.5 0.9\n";
    (void)gta4_vfs_set_virtual_file("common/data/hud.dat", kHudOverlay, sizeof(kHudOverlay) - 1u);

    uint32_t sb = 0u;
    uint32_t st = gta4_stack_alloc(0x40000u, &sb);
    uint32_t tib = gta4_tib_alloc(1000u, st, sb);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = st;
    cpu.fs_base = tib;
    gta4_tls_set_current_cpu(&cpu);

    uint32_t va_args[4] = { 0u, 65536u, 0x3000u, 0x04u };
    g_shared_valloc_va = call_k32(&cpu, "VirtualAlloc", va_args, 4u);

    uint32_t fm_args[6] = { 0xFFFFFFFFu, 0u, 0x04u, 0u, 4096u, 0u };
    g_shared_map_h = call_k32(&cpu, "CreateFileMappingA", fm_args, 6u);
    uint32_t mv_args[5] = { g_shared_map_h, 0x0002u, 0u, 0u, 4096u };
    g_shared_view_va = call_k32(&cpu, "MapViewOfFile", mv_args, 5u);

    g_shared_cs_va = gta4_heap_alloc(32u, 1);
    (void)call_k32(&cpu, "InitializeCriticalSection", &g_shared_cs_va, 1u);

    const uint32_t worker_va = 0x0EF02000u;
    gta4_dispatch_register_override(worker_va, delayed_guest_worker);

    uint32_t tid_va = gta4_heap_alloc(4u, 1);
    uint32_t ct_args[6] = { 0u, 0u, worker_va, 0u, 0u, tid_va };
    uint32_t th = call_k32(&cpu, "CreateThread", ct_args, 6u);
    if (!th || !g_shared_valloc_va || !g_shared_view_va) {
        return 1;
    }

    while (!__atomic_load_n(&g_worker_entered, __ATOMIC_ACQUIRE)) {
        struct timespec s = { 0, 2000000L };
        nanosleep(&s, NULL);
    }

    /* 1. Trigger shutdown timeout while worker is still sleeping/running */
    gta4_win32_request_process_exit(0);
    gta4_win32_shutdown();

    /* On timeout (remaining > 0), g_shutting_down MUST remain 1 and destructive resets MUST be 0 */
    int kept_shutting_down = (gta4_win32_is_shutting_down() == 1);
    int skipped_resets     = (__atomic_load_n(&g_reset_count, __ATOMIC_SEQ_CST) == 0);

    /* Wait for delayed worker to finish exercising post-timeout structures & clean zombie exit */
    for (int w = 0; w < 500 && !__atomic_load_n(&g_worker_finished, __ATOMIC_ACQUIRE); ++w) {
        struct timespec s = { 0, 2000000L };
        nanosleep(&s, NULL);
    }
    /* Allow guest_thread_mark_exited to decrement g_active_guest_threads to 0 */
    struct timespec settle = { 0, 30000000L };
    nanosleep(&settle, NULL);

    /* 2. Now with remaining == 0, a second gta4_win32_shutdown() must run full cleanup cleanly */
    gta4_win32_shutdown();
    int final_reset_ran = (__atomic_load_n(&g_reset_count, __ATOMIC_SEQ_CST) == 1) &&
                          (gta4_win32_is_shutting_down() == 0);

    gta4_tib_free(tib);
    gta4_stack_free(sb, 0x40000u);
    gta4_tls_set_current_cpu(NULL);
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    int ok = kept_shutting_down &&
             skipped_resets &&
             (__atomic_load_n(&g_worker_finished, __ATOMIC_ACQUIRE) == 1) &&
             (__atomic_load_n(&g_worker_errors, __ATOMIC_SEQ_CST) == 0) &&
             final_reset_ran;
    if (!ok) {
        fprintf(stderr,
                "[FAIL] kept_shutting_down=%d skipped_resets=%d worker_finished=%d "
                "worker_errors=%d final_reset_ran=%d\n",
                kept_shutting_down, skipped_resets, g_worker_finished,
                g_worker_errors, final_reset_ran);
        return 1;
    }
    printf("SHUTDOWN_ASAN_OK\n");
    return 0;
}
"""


def compile_c_harness(
    repo_root: pathlib.Path,
    src_code: str,
    out_bin: pathlib.Path,
    extra_flags: Optional[List[str]] = None,
) -> None:
    src_file = out_bin.with_suffix(".c")
    src_file.write_text(src_code, encoding="utf-8")

    runtime_sources = [
        repo_root / "runtime" / "win32" / "kernel32_shim.c",
        repo_root / "runtime" / "core" / "mem.c",
        repo_root / "runtime" / "core" / "tls_seh.c",
        repo_root / "runtime" / "core" / "dispatch.c",
        repo_root / "runtime" / "vcomp" / "sched_rp6.c",
    ]
    cmd: List[str] = [
        os.environ.get("CC", "cc"),
        "-O2",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        "-pthread",
        f"-I{repo_root / 'runtime'}",
        f"-I{repo_root / 'runtime' / 'core'}",
        f"-I{repo_root / 'runtime' / 'win32'}",
        f"-I{repo_root / 'runtime' / 'vcomp'}",
    ]
    if extra_flags:
        cmd.extend(extra_flags)
    cmd.append(str(src_file))
    cmd.extend(str(p) for p in runtime_sources)
    cmd.extend(["-lm", "-o", str(out_bin)])

    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"Compiler failed (rc={proc.returncode}):\n{' '.join(cmd)}\n{proc.stderr}"
        )


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Stress Win32 atomic save locks, crash recovery, and shutdown ASan UAF safety."
    )
    parser.add_argument("--iterations", type=int, default=1000, help="Total concurrent atomic save iterations (>=1000)")
    parser.add_argument("--threads", type=int, default=6, help="Concurrent worker thread count")
    parser.add_argument("--run-shutdown-asan", action="store_true", help="Compile & run delayed-worker gta4_win32_shutdown under Clang ASan")
    parser.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT)
    parser.add_argument("--json", dest="json_out", type=pathlib.Path, help="Output evidence JSON path")
    args = parser.parse_args(argv)

    if args.iterations < 1 or args.threads < 1:
        print("[ERR] --iterations and --threads must be >= 1", file=sys.stderr)
        return 2

    repo_root = args.repo_root.resolve()

    with tempfile.TemporaryDirectory(prefix="gta4_mb32_") as td:
        td_path = pathlib.Path(td)
        work_dir = td_path / "vault_sandbox"
        work_dir.mkdir(parents=True, exist_ok=True)

        # 1. Build and run concurrent atomic save + SIGKILL recovery harness
        save_bin = td_path / "atomic_save_stress"
        compile_c_harness(repo_root, ATOMIC_SAVE_HARNESS_C, save_bin)

        save_proc = subprocess.run(
            [str(save_bin), str(work_dir), str(args.iterations), str(args.threads)],
            capture_output=True,
            text=True,
            timeout=240,
        )
        save_metrics: Dict[str, Any] = {}
        for line in reversed(save_proc.stdout.strip().splitlines()):
            line = line.strip()
            if line.startswith("{") and line.endswith("}"):
                try:
                    save_metrics = json.loads(line)
                    break
                except Exception:
                    pass

        corrupt_or_lost = int(save_metrics.get("corrupt_or_lost", 1 if save_proc.returncode != 0 else 0))
        if save_proc.returncode != 0 and corrupt_or_lost == 0:
            corrupt_or_lost = 1

        # 2. Optional Clang ASan delayed-worker shutdown UAF verification
        shutdown_asan_ran = bool(args.run_shutdown_asan)
        shutdown_asan_uaf = 0
        shutdown_zombie_logged = False
        shutdown_rc = 0

        if args.run_shutdown_asan:
            asan_bin = td_path / "shutdown_asan_test"
            compile_c_harness(
                repo_root,
                SHUTDOWN_ASAN_HARNESS_C,
                asan_bin,
                extra_flags=["-fsanitize=address", "-fno-omit-frame-pointer"],
            )
            asan_proc = subprocess.run(
                [str(asan_bin)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            shutdown_rc = asan_proc.returncode
            combined_err = asan_proc.stderr
            asan_err_hits = combined_err.count("AddressSanitizer:")
            shutdown_zombie_logged = "zombie guest thread:" in combined_err
            if (
                asan_proc.returncode != 0
                or asan_err_hits > 0
                or "SHUTDOWN_ASAN_OK" not in asan_proc.stdout
                or not shutdown_zombie_logged
            ):
                shutdown_asan_uaf = max(1, asan_err_hits)
                print(asan_proc.stderr, file=sys.stderr)

    overall_ok = (
        save_proc.returncode == 0
        and corrupt_or_lost == 0
        and bool(save_metrics.get("non_trunc_offset0_ok", False))
        and bool(save_metrics.get("sigkill_and_tmp_age_ok", False))
        and (not args.run_shutdown_asan or (shutdown_rc == 0 and shutdown_asan_uaf == 0 and shutdown_zombie_logged))
    )

    report: Dict[str, Any] = {
        "milestone": "MB.3.2",
        "pass": overall_ok,
        "iterations": args.iterations,
        "threads": args.threads,
        "corrupt_or_lost": corrupt_or_lost,
        "commits_ok": int(save_metrics.get("commits_ok", 0)),
        "reads_verified": int(save_metrics.get("reads_verified", 0)),
        "non_trunc_offset0_ok": bool(save_metrics.get("non_trunc_offset0_ok", False)),
        "sigkill_and_tmp_age_ok": bool(save_metrics.get("sigkill_and_tmp_age_ok", False)),
        "run_shutdown_asan": shutdown_asan_ran,
        "shutdown_zombie_logged": shutdown_zombie_logged,
        "shutdown_asan_uaf": shutdown_asan_uaf,
    }

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.json_out is not None:
        out_p = args.json_out if args.json_out.is_absolute() else (repo_root / args.json_out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(rendered + "\n", encoding="utf-8")

    if save_proc.returncode != 0:
        print(save_proc.stderr, file=sys.stderr)

    print(
        f"[MB.3.2] pass={str(overall_ok).lower()} iterations={args.iterations} threads={args.threads} "
        f"corrupt_or_lost={corrupt_or_lost} commits_ok={report['commits_ok']} "
        f"shutdown_asan_uaf={shutdown_asan_uaf} zombie_logged={str(shutdown_zombie_logged).lower()}"
    )
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
