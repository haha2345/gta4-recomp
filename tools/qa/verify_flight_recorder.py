#!/usr/bin/env python3
"""
tools/qa/verify_flight_recorder.py

Phase B WP-B4 (MB.4.1 / D-B6) Y700 Flight-Recorder Blackbox Validator:
  1. Validates hang_dump_*.json and jank_spike_*.jsonl artifacts strictly against
     docs/y700_gates_v2.json -> flight_recorder_policy (schema_version 2.1.0).
  2. Performs a static async-signal-safety audit of fr_sigusr2_handler in
     runtime/core/flight_recorder.c (enforcing 0 TLS, 0 dladdr, 0 locks,
     0 heap, and 0 stdio inside the SIGUSR2 signal handler).
  3. Supports deterministic artifact replay (--hang-json, --jank-jsonl,
     --telemetry-dir, --source) for L1 fault-injection & MB.6.2 device checks.
  4. With --self-test, compiles and runs a real native multi-threaded C harness
     linked against runtime/core/flight_recorder.c verifying:
       - Chained SIGUSR2 handler preservation
       - Cached build_id and lib_base_hex + non-zero pc_rel / lr_rel
       - Lifted thread (CPU* != NULL -> guest_eip_va) vs non-lifted host thread
         (CPU* == NULL -> guest_eip_va == 0 while preserving raw ARM64 x28)
       - Dead-thread alive=0 cleanup before exit
       - Pause / inactive-surface false-positive immunity
       - Startup Watchdog (default 30000ms verified + real startup_stall dump)
       - Main Present Watchdog (real >=2000ms stall via GTA4_QA_INJECT_HANG_MS)
       - 64-slot lock-free breadcrumb ring wraparound
       - 5-bucket >33.0ms jank_spike_*.jsonl via multi-bucket & GTA4_QA_INJECT_JANK_MS

Pure Python 3 stdlib only. Exit 0 on PASS, 1 on FAIL, 3 on invalid CLI/gates.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]

HEX_0X_RE = re.compile(r"^0x[0-9a-fA-F]+$")
HEX_32_0X_RE = re.compile(r"^0x[0-9a-fA-F]{1,8}$")
BUILD_ID_HEX_RE = re.compile(r"^[0-9a-fA-F]{16,128}$")

FORBIDDEN_SIG_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("__thread", re.compile(r"\b__thread\b")),
    ("_Thread_local", re.compile(r"\b_Thread_local\b")),
    ("thread_local", re.compile(r"\bthread_local\b")),
    ("pthread_getspecific", re.compile(r"\bpthread_getspecific\b")),
    ("pthread_setspecific", re.compile(r"\bpthread_setspecific\b")),
    ("dladdr", re.compile(r"\bdladdr\b")),
    ("dl_iterate_phdr", re.compile(r"\bdl_iterate_phdr\b")),
    ("dlopen_dlsym", re.compile(r"\b(?:dlopen|dlsym)\b")),
    ("pthread_mutex", re.compile(r"\bpthread_mutex_\w+\b")),
    ("pthread_rwlock", re.compile(r"\bpthread_rwlock_\w+\b")),
    ("heap_alloc", re.compile(r"\b(?:malloc|calloc|realloc|free)\b")),
    ("stdio_fmt", re.compile(r"\b(?:printf|fprintf|snprintf|vsnprintf|sprintf|fopen|fclose|fwrite)\b")),
    ("android_log", re.compile(r"\b__android_log_\w+\b")),
)

NATIVE_SELFTEST_C = r"""
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif

#include "flight_recorder.h"

#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_chained_sigusr2_hits = 0;

static void prev_sigusr2_handler(int sig, siginfo_t *info, void *ucontext_raw) {
    (void)sig;
    (void)info;
    (void)ucontext_raw;
    g_chained_sigusr2_hits = g_chained_sigusr2_hits + 1;
}

static void sleep_ms_uninterruptible(uint32_t ms) {
    struct timespec req;
    req.tv_sec  = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&req, &req) != 0) {
        /* Restart remaining sleep on EINTR */
    }
}

typedef struct {
    volatile int ready;
    volatile int stop;
    CPU         *cpu;
    const char  *name;
    uint64_t     host_x28_sentinel;
} worker_ctx_t;

GTA4_NOINLINE static void spin_inside_module(volatile int *stop_flag, uint64_t x28_sentinel, int set_x28) {
#if defined(__aarch64__) && !defined(GTA4_LIFTED_FIXED_X28)
    if (set_x28) {
        uint64_t val = x28_sentinel;
        __asm__ volatile(
            "str x28, [sp, #-16]!\n\t"
            "mov x28, %1\n\t"
            "1:\n\t"
            "ldr w9, [%0]\n\t"
            "cbz w9, 1b\n\t"
            "ldr x28, [sp], #16\n\t"
            :
            : "r"(stop_flag), "r"(val)
            : "x9", "cc", "memory"
        );
        return;
    }
#else
    (void)x28_sentinel;
    (void)set_x28;
#endif
    while (!__atomic_load_n(stop_flag, __ATOMIC_ACQUIRE)) {
        for (volatile uint32_t k = 0u; k < 16384u; ++k) {
            __asm__ volatile("" ::: "memory");
        }
    }
}

static void *worker_thread_main(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;
    int slot = gta4_fr_register_thread(ctx->name, ctx->cpu);
    if (slot < 0) {
        __atomic_store_n(&ctx->ready, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    __atomic_store_n(&ctx->ready, 1, __ATOMIC_RELEASE);
    spin_inside_module((volatile int *)&ctx->stop, ctx->host_x28_sentinel, ctx->cpu == NULL ? 1 : 0);
    gta4_fr_unregister_thread(slot);
    return NULL;
}

static void *ephemeral_thread_main(void *arg) {
    (void)arg;
    int slot = gta4_fr_register_thread("GTA4_Ephemeral", NULL);
    gta4_fr_breadcrumb("ephemeral_alive", (uint32_t)slot, 1u);
    gta4_fr_unregister_thread(slot);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <startup_dir> <present_dir>\n", argv[0]);
        return 2;
    }
    const char *startup_dir = argv[1];
    const char *present_dir = argv[2];

    /* 1. Install previous SIGUSR2 handler BEFORE gta4_fr_init to verify chaining */
    struct sigaction prev_sa;
    memset(&prev_sa, 0, sizeof(prev_sa));
    prev_sa.sa_sigaction = prev_sigusr2_handler;
    sigemptyset(&prev_sa.sa_mask);
    prev_sa.sa_flags = SA_SIGINFO | SA_RESTART;
    if (sigaction(SIGUSR2, &prev_sa, NULL) != 0) {
        fprintf(stderr, "FAIL: sigaction(prev_sa) failed\n");
        return 1;
    }

    unsetenv("GTA4_TELEMETRY_DIR");
    unsetenv("GTA4_QA_INJECT_JANK_MS");
    unsetenv("GTA4_QA_INJECT_HANG_MS");

    if (gta4_fr_init(startup_dir) != 0) {
        fprintf(stderr, "FAIL: gta4_fr_init(startup_dir) failed\n");
        return 1;
    }

    uint32_t def_pres_ms = 0u, def_boot_ms = 0u;
    gta4_fr_get_thresholds_ms(&def_pres_ms, &def_boot_ms);
    if (def_pres_ms != 2000u || def_boot_ms != 30000u) {
        fprintf(stderr, "FAIL: default thresholds (%u, %u) != (2000, 30000)\n",
                def_pres_ms, def_boot_ms);
        return 1;
    }
    if (gta4_fr_get_lib_base() == 0u || gta4_fr_get_lib_end() <= gta4_fr_get_lib_base()) {
        fprintf(stderr, "FAIL: invalid cached lib bounds\n");
        return 1;
    }
    if (strlen(gta4_fr_get_build_id()) < 16u) {
        fprintf(stderr, "FAIL: invalid cached build_id '%s'\n", gta4_fr_get_build_id());
        return 1;
    }

    /* 2. Ephemeral thread registration & clean alive=0 unregister before exit */
    pthread_t eph_th;
    if (pthread_create(&eph_th, NULL, ephemeral_thread_main, NULL) != 0) {
        return 1;
    }
    (void)pthread_join(eph_th, NULL);

    /* 3. Pause / inactive-surface immunity + Startup Watchdog (present_frame == 0) */
    CPU boot_cpu;
    memset(&boot_cpu, 0, sizeof(boot_cpu));
    boot_cpu.eip = 0x00D90100u;
    int main_slot = gta4_fr_register_thread("GTA4_Main", &boot_cpu);
    if (main_slot < 0) return 1;

    gta4_fr_set_thresholds_ms(120u, 120u);
    gta4_fr_set_surface_active(1);
    gta4_fr_set_paused(1);
    if (gta4_fr_start_watchdog() != 0) return 1;
    sleep_ms_uninterruptible(230u);
    if (gta4_fr_get_hang_dump_count() != 0u) {
        fprintf(stderr, "FAIL: watchdog fired while paused=1\n");
        return 1;
    }
    gta4_fr_set_surface_active(0);
    gta4_fr_set_paused(0);
    sleep_ms_uninterruptible(230u);
    if (gta4_fr_get_hang_dump_count() != 0u) {
        fprintf(stderr, "FAIL: watchdog fired while surface_active=0\n");
        return 1;
    }

    /* Unpause + active surface with present_frame == 0 -> Startup Watchdog must fire */
    gta4_fr_set_thresholds_ms(2000u, 200u);
    gta4_fr_breadcrumb("boot_pe_load", 0x00D90000u, 1u);
    gta4_fr_set_surface_active(1);
    for (int w = 0; w < 30 && gta4_fr_get_hang_dump_count() == 0u; ++w) {
        sleep_ms_uninterruptible(30u);
    }
    if (gta4_fr_get_hang_dump_count() != 1u) {
        fprintf(stderr, "FAIL: startup_stall dump count=%u (expected 1)\n",
                gta4_fr_get_hang_dump_count());
        return 1;
    }
    gta4_fr_unregister_thread(main_slot);
    gta4_fr_shutdown();

    /* 4. Real 2000ms Main Present Watchdog + Jank Spike Buckets + QA Env Injections */
    setenv("GTA4_TELEMETRY_DIR", present_dir, 1);
    setenv("GTA4_QA_INJECT_JANK_MS", "48", 1);
    setenv("GTA4_QA_INJECT_HANG_MS", "2250", 1);

    if (gta4_fr_init("/tmp/ignored_due_to_env_override") != 0) {
        return 1;
    }
    if (strcmp(gta4_fr_get_telemetry_dir(), present_dir) != 0) {
        fprintf(stderr, "FAIL: GTA4_TELEMETRY_DIR override not applied\n");
        return 1;
    }

    CPU main_cpu;
    CPU guest_worker_cpu;
    memset(&main_cpu, 0, sizeof(main_cpu));
    memset(&guest_worker_cpu, 0, sizeof(guest_worker_cpu));
    main_cpu.eip         = 0x01290780u;
    guest_worker_cpu.eip = 0x00D9CAFEu;

    main_slot = gta4_fr_register_thread("GTA4_Main", &main_cpu);
    if (main_slot < 0) return 1;

    worker_ctx_t lifted_w;
    memset(&lifted_w, 0, sizeof(lifted_w));
    lifted_w.cpu  = &guest_worker_cpu;
    lifted_w.name = "GTA4_GuestJob";

    worker_ctx_t host_w;
    memset(&host_w, 0, sizeof(host_w));
    host_w.cpu               = NULL;
    host_w.name              = "GTA4_HostVk";
    host_w.host_x28_sentinel = 0x1122334455667788ULL;

    pthread_t th_lifted, th_host;
    if (pthread_create(&th_lifted, NULL, worker_thread_main, &lifted_w) != 0) return 1;
    if (pthread_create(&th_host, NULL, worker_thread_main, &host_w) != 0) return 1;
    while (__atomic_load_n(&lifted_w.ready, __ATOMIC_ACQUIRE) == 0 ||
           __atomic_load_n(&host_w.ready, __ATOMIC_ACQUIRE) == 0) {
        sleep_ms_uninterruptible(2u);
    }
    if (lifted_w.ready < 0 || host_w.ready < 0) return 1;

    /* Push 72 breadcrumbs to verify 64-slot lock-free ring wraparound */
    for (uint32_t b = 0u; b < 72u; ++b) {
        gta4_fr_breadcrumb("vk_draw_indexed", b, 0xABCD0000u | b);
    }

    gta4_fr_set_therm_stage(1);
    gta4_fr_set_surface_active(1);
    gta4_fr_set_paused(0);
    if (gta4_fr_start_watchdog() != 0) return 1;

    /* Present 22 frames:
     *   - Frame 5: explicit multi-bucket >33ms spike (PSO + StreamIO + GPU + CPU)
     *   - Frame 11 (after pf >= 10): GTA4_QA_INJECT_JANK_MS=48 fires automatically
     *   - Frame 21 (after pf >= 20): GTA4_QA_INJECT_HANG_MS=2250 fires automatically,
     *     triggering the real 2000ms Main Present Watchdog!
     */
    for (uint32_t f = 1u; f <= 22u; ++f) {
        if (f == 5u) {
            gta4_fr_add_pso_compile_ns(15000000ULL);
            gta4_fr_add_stream_io_ns(12000000ULL);
            gta4_fr_add_gpu_present_ns(6000000ULL);
            sleep_ms_uninterruptible(42u);
        } else {
            sleep_ms_uninterruptible(2u);
        }
        gta4_fr_on_present();
    }

    uint32_t pres_dumps = gta4_fr_get_hang_dump_count();
    uint32_t jank_lines = gta4_fr_get_jank_spike_count();

    __atomic_store_n(&lifted_w.stop, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&host_w.stop, 1, __ATOMIC_RELEASE);
    (void)pthread_join(th_lifted, NULL);
    (void)pthread_join(th_host, NULL);

    gta4_fr_unregister_thread(main_slot);
    gta4_fr_shutdown();

    if (pres_dumps != 1u) {
        fprintf(stderr, "FAIL: present_stall dump count=%u (expected 1)\n", pres_dumps);
        return 1;
    }
    if (jank_lines < 2u) {
        fprintf(stderr, "FAIL: jank_spike count=%u (expected >= 2)\n", jank_lines);
        return 1;
    }
    if (g_chained_sigusr2_hits <= 0) {
        fprintf(stderr, "FAIL: previous SIGUSR2 handler was not chained (hits=%d)\n",
                (int)g_chained_sigusr2_hits);
        return 1;
    }

    printf("SELFTEST_OK chained_hits=%d pres_dumps=%u jank_lines=%u build_id=%s\n",
           (int)g_chained_sigusr2_hits, pres_dumps, jank_lines, gta4_fr_get_build_id());
    return 0;
}
"""


def _is_real_number(val: Any) -> bool:
    return not isinstance(val, bool) and isinstance(val, (int, float)) and math.isfinite(float(val))


def _is_nonbool_int(val: Any) -> bool:
    return not isinstance(val, bool) and isinstance(val, int)


def load_flight_recorder_policy(gates_path: pathlib.Path) -> Dict[str, Any]:
    data = json.loads(gates_path.read_text(encoding="utf-8"))
    if data.get("schema_version") != "2.1.0":
        raise ValueError(f"Unsupported gates schema_version: {data.get('schema_version')!r}")
    policy = data.get("flight_recorder_policy")
    if not isinstance(policy, dict):
        raise ValueError("Missing flight_recorder_policy in gates JSON")
    hw = policy.get("hang_watchdog")
    js = policy.get("jank_spike_recorder")
    if not isinstance(hw, dict) or not isinstance(js, dict):
        raise ValueError("Malformed hang_watchdog or jank_spike_recorder in flight_recorder_policy")
    return policy


def _strip_c_comments_and_strings(src: str) -> str:
    out: List[str] = []
    i = 0
    n = len(src)
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
        elif ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        elif ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n and src[i] != quote:
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if src[i] == "\n":
                    out.append("\n")
                i += 1
            i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def audit_sigusr2_handler_source(source_text: str) -> Tuple[bool, Dict[str, Any]]:
    cleaned = _strip_c_comments_and_strings(source_text)
    m = re.search(r"\bfr_sigusr2_handler\s*\([^)]*\)\s*\{", cleaned)
    if not m:
        return False, {
            "handler_found": False,
            "sa_siginfo_present": False,
            "sa_restart_present": False,
            "violations": ["fr_sigusr2_handler definition not found"],
        }

    brace_start = m.end() - 1
    depth = 0
    brace_end = -1
    for idx in range(brace_start, len(cleaned)):
        c = cleaned[idx]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                brace_end = idx
                break

    if brace_end < 0:
        return False, {
            "handler_found": True,
            "sa_siginfo_present": False,
            "sa_restart_present": False,
            "violations": ["unbalanced braces in fr_sigusr2_handler"],
        }

    body = cleaned[brace_start + 1 : brace_end]
    violations: List[str] = []
    for label, pat in FORBIDDEN_SIG_PATTERNS:
        hits = pat.findall(body)
        if hits:
            violations.append(f"forbidden {label} in SIGUSR2 handler: {sorted(set(hits))}")

    has_siginfo = bool(re.search(r"\bSA_SIGINFO\b", cleaned))
    has_restart = bool(re.search(r"\bSA_RESTART\b", cleaned))
    if not has_siginfo:
        violations.append("missing SA_SIGINFO in sigaction setup")
    if not has_restart:
        violations.append("missing SA_RESTART in sigaction setup")

    ok = len(violations) == 0
    return ok, {
        "handler_found": True,
        "sa_siginfo_present": has_siginfo,
        "sa_restart_present": has_restart,
        "violations": violations,
    }


def validate_hang_dump_dict(obj: Any, policy: Dict[str, Any]) -> List[str]:
    errs: List[str] = []
    if not isinstance(obj, dict):
        return ["hang_dump root is not a JSON object"]

    hw = policy["hang_watchdog"]
    req_fields = list(hw.get("required_fields", []))
    for extra in ("watchdog_kind", "lib_base_hex"):
        if extra not in req_fields:
            req_fields.append(extra)

    missing = [f for f in req_fields if f not in obj]
    if missing:
        errs.append(f"missing required hang_dump fields: {missing}")
        return errs

    wk = obj.get("watchdog_kind")
    if wk not in ("present_stall", "startup_stall"):
        errs.append(f"invalid watchdog_kind: {wk!r}")

    pf = obj.get("present_frame")
    if not _is_nonbool_int(pf) or pf < 0:
        errs.append(f"invalid present_frame: {pf!r}")

    stalled = obj.get("stalled_duration_ms")
    if not _is_real_number(stalled) or float(stalled) <= 0.0:
        errs.append(f"invalid stalled_duration_ms: {stalled!r}")
    elif wk == "present_stall":
        min_stall = float(hw.get("present_stall_threshold_ms", 2000))
        if _is_nonbool_int(pf) and pf <= 0:
            errs.append(f"present_stall requires present_frame > 0, got {pf}")
        if float(stalled) < min_stall:
            errs.append(f"present_stall stalled_duration_ms {stalled} < threshold {min_stall}")
    elif wk == "startup_stall":
        if _is_nonbool_int(pf) and pf != 0:
            errs.append(f"startup_stall requires present_frame == 0, got {pf}")

    build_id = obj.get("build_id")
    if not isinstance(build_id, str) or not BUILD_ID_HEX_RE.match(build_id):
        errs.append(f"invalid build_id hex string: {build_id!r}")

    lib_base = obj.get("lib_base_hex")
    if not isinstance(lib_base, str) or not HEX_0X_RE.match(lib_base) or int(lib_base, 16) <= 0:
        errs.append(f"invalid lib_base_hex: {lib_base!r}")

    geip = obj.get("guest_eip_va")
    if not isinstance(geip, str) or not HEX_32_0X_RE.match(geip):
        errs.append(f"invalid top-level guest_eip_va: {geip!r}")

    if "sample_wait_us" in obj:
        sw = obj["sample_wait_us"]
        if not _is_real_number(sw) or float(sw) < 0.0 or float(sw) > 25000.0:
            errs.append(f"sample_wait_us exceeds <=25ms budget or invalid: {sw!r}")

    threads = obj.get("threads_arm64_pc_lr_x28")
    if not isinstance(threads, list) or len(threads) == 0 or len(threads) > 64:
        errs.append("threads_arm64_pc_lr_x28 must be a non-empty list of <= 64 thread entries")
    else:
        req_t_fields = (
            "name",
            "ktid",
            "is_lifted",
            "pc",
            "lr",
            "x28",
            "pc_rel",
            "lr_rel",
            "guest_eip_va",
            "sampled_ok",
        )
        for idx, th in enumerate(threads):
            if not isinstance(th, dict):
                errs.append(f"thread[{idx}] is not a JSON object")
                continue
            t_miss = [k for k in req_t_fields if k not in th]
            if t_miss:
                errs.append(f"thread[{idx}] missing fields: {t_miss}")
                continue
            tname = th["name"]
            if not isinstance(tname, str) or len(tname) == 0 or len(tname) > 24:
                errs.append(f"thread[{idx}] invalid name: {tname!r}")
            if not _is_nonbool_int(th["ktid"]) or th["ktid"] <= 0:
                errs.append(f"thread[{idx}] invalid ktid: {th['ktid']!r}")
            if not isinstance(th["is_lifted"], bool):
                errs.append(f"thread[{idx}] is_lifted must be bool")
            if not isinstance(th["sampled_ok"], bool):
                errs.append(f"thread[{idx}] sampled_ok must be bool")
            for rkey in ("pc", "lr", "x28", "pc_rel", "lr_rel"):
                rv = th[rkey]
                if not isinstance(rv, str) or not HEX_0X_RE.match(rv):
                    errs.append(f"thread[{idx}] invalid {rkey}: {rv!r}")
            teip = th["guest_eip_va"]
            if not isinstance(teip, str) or not HEX_32_0X_RE.match(teip):
                errs.append(f"thread[{idx}] invalid guest_eip_va: {teip!r}")
            elif th["is_lifted"] is False and int(teip, 16) != 0:
                errs.append(f"thread[{idx}] non-lifted thread must have guest_eip_va == 0, got {teip}")

    bcs = obj.get("last_d3d9_vk_breadcrumbs")
    if not isinstance(bcs, list) or len(bcs) > 64:
        errs.append("last_d3d9_vk_breadcrumbs must be a list of <= 64 entries")
    else:
        for idx, bc in enumerate(bcs):
            if not isinstance(bc, dict):
                errs.append(f"breadcrumb[{idx}] is not a JSON object")
                continue
            for bkey in ("tag", "arg0", "arg1"):
                if bkey not in bc:
                    errs.append(f"breadcrumb[{idx}] missing {bkey}")
            if "tag" in bc and (not isinstance(bc["tag"], str) or not bc["tag"]):
                errs.append(f"breadcrumb[{idx}] invalid tag: {bc.get('tag')!r}")

    return errs


def validate_hang_dump_file(
    path: pathlib.Path, policy: Dict[str, Any]
) -> Tuple[bool, List[str], Optional[Dict[str, Any]]]:
    if not path.is_file():
        return False, [f"hang_dump file not found: {path}"], None
    try:
        obj = json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:
        return False, [f"invalid JSON in {path.name}: {exc}"], None
    errs = validate_hang_dump_dict(obj, policy)
    return len(errs) == 0, errs, obj if isinstance(obj, dict) else None


def validate_jank_spike_record(rec: Any, policy: Dict[str, Any]) -> List[str]:
    errs: List[str] = []
    if not isinstance(rec, dict):
        return ["jank_spike line is not a JSON object"]

    js = policy["jank_spike_recorder"]
    thresh_ms = float(js.get("frame_spike_threshold_ms", 33.0))
    buckets = list(js.get("attribution_buckets", []))

    base_req = ["frame_ms", "present_frame", "timestamp_ms"] + buckets
    missing = [k for k in base_req if k not in rec]
    if missing:
        errs.append(f"missing required jank_spike fields/buckets: {missing}")
        return errs

    fms = rec["frame_ms"]
    if not _is_real_number(fms) or float(fms) <= thresh_ms:
        errs.append(f"frame_ms must be > {thresh_ms}, got {fms!r}")

    pf = rec["present_frame"]
    if not _is_nonbool_int(pf) or pf < 1:
        errs.append(f"present_frame must be int >= 1, got {pf!r}")

    ts = rec["timestamp_ms"]
    if not _is_nonbool_int(ts) or ts <= 0:
        errs.append(f"timestamp_ms must be positive int, got {ts!r}")

    for b in buckets:
        val = rec[b]
        if b == "therm_stage":
            if not _is_nonbool_int(val) or val < 0 or val > 4:
                errs.append(f"invalid therm_stage: {val!r}")
        else:
            if not _is_real_number(val) or float(val) < 0.0:
                errs.append(f"invalid bucket {b}: {val!r}")

    return errs


def validate_jank_spike_jsonl_text(
    text: str, policy: Dict[str, Any]
) -> Tuple[bool, List[str], List[Dict[str, Any]]]:
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines:
        return False, ["empty jank_spike JSONL"], []

    errs: List[str] = []
    records: List[Dict[str, Any]] = []
    for idx, line in enumerate(lines, start=1):
        try:
            obj = json.loads(line)
        except json.JSONDecodeError as exc:
            errs.append(f"line {idx}: corrupt JSON ({exc})")
            continue
        r_errs = validate_jank_spike_record(obj, policy)
        for e in r_errs:
            errs.append(f"line {idx}: {e}")
        if isinstance(obj, dict):
            records.append(obj)

    return len(errs) == 0, errs, records


def validate_jank_spike_file(
    path: pathlib.Path, policy: Dict[str, Any]
) -> Tuple[bool, List[str], List[Dict[str, Any]]]:
    if not path.is_file():
        return False, [f"jank_spike file not found: {path}"], []
    try:
        txt = path.read_text(encoding="utf-8")
    except Exception as exc:
        return False, [f"failed reading {path.name}: {exc}"], []
    return validate_jank_spike_jsonl_text(txt, policy)


def run_native_selftest(repo_root: pathlib.Path, policy: Dict[str, Any]) -> Tuple[bool, Dict[str, Any]]:
    fr_c = repo_root / "runtime" / "core" / "flight_recorder.c"
    fr_h = repo_root / "runtime" / "core" / "flight_recorder.h"
    if not fr_c.is_file() or not fr_h.is_file():
        return False, {"error": f"missing flight_recorder sources in {repo_root}"}

    with tempfile.TemporaryDirectory(prefix="gta4_fr_selftest_") as td:
        tdir = pathlib.Path(td)
        harness_c = tdir / "fr_selftest.c"
        bin_path = tdir / "fr_selftest_bin"
        startup_dir = tdir / "telem_startup"
        present_dir = tdir / "telem_present"
        startup_dir.mkdir(parents=True, exist_ok=True)
        present_dir.mkdir(parents=True, exist_ok=True)
        harness_c.write_text(NATIVE_SELFTEST_C, encoding="utf-8")

        cc = os.environ.get("CC", "cc")
        compile_cmd = [
            cc,
            "-std=c11",
            "-O2",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pthread",
            f"-I{repo_root / 'runtime'}",
            f"-I{repo_root / 'runtime' / 'core'}",
            str(harness_c),
            str(fr_c),
            "-o",
            str(bin_path),
        ]
        c_proc = subprocess.run(compile_cmd, capture_output=True, text=True)
        if c_proc.returncode != 0:
            return False, {
                "compiled": False,
                "compile_rc": c_proc.returncode,
                "compile_stderr": c_proc.stderr[-2000:],
            }

        r_proc = subprocess.run(
            [str(bin_path), str(startup_dir), str(present_dir)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if r_proc.returncode != 0:
            return False, {
                "compiled": True,
                "run_rc": r_proc.returncode,
                "run_stdout": r_proc.stdout[-2000:],
                "run_stderr": r_proc.stderr[-2000:],
            }

        startup_dumps = sorted(startup_dir.glob("hang_dump_*.json"))
        present_dumps = sorted(present_dir.glob("hang_dump_*.json"))
        jank_files = sorted(present_dir.glob("jank_spike_*.jsonl"))

        if len(startup_dumps) != 1 or len(present_dumps) != 1 or len(jank_files) != 1:
            return False, {
                "compiled": True,
                "run_rc": 0,
                "error": (
                    f"unexpected artifact counts: startup={len(startup_dumps)} "
                    f"present={len(present_dumps)} jank={len(jank_files)}"
                ),
            }

        st_ok, st_errs, st_obj = validate_hang_dump_file(startup_dumps[0], policy)
        pr_ok, pr_errs, pr_obj = validate_hang_dump_file(present_dumps[0], policy)
        jk_ok, jk_errs, jk_recs = validate_jank_spike_file(jank_files[0], policy)

        extra_errs: List[str] = []
        if st_obj is not None:
            if st_obj.get("watchdog_kind") != "startup_stall" or st_obj.get("present_frame") != 0:
                extra_errs.append("startup dump did not record watchdog_kind=startup_stall & present_frame=0")
            st_names = {t.get("name") for t in st_obj.get("threads_arm64_pc_lr_x28", []) if isinstance(t, dict)}
            if "GTA4_Ephemeral" in st_names:
                extra_errs.append("exited thread GTA4_Ephemeral remained alive in g_thread_diag")

        lifted_verified = False
        non_lifted_verified = False
        main_pc_rel_verified = False
        if pr_obj is not None:
            if pr_obj.get("watchdog_kind") != "present_stall":
                extra_errs.append(f"expected present_stall, got {pr_obj.get('watchdog_kind')!r}")
            if pr_obj.get("present_frame") != 20:
                extra_errs.append(f"expected stall at present_frame==20, got {pr_obj.get('present_frame')!r}")
            if pr_obj.get("guest_eip_va") != "0x01290780":
                extra_errs.append(f"expected top guest_eip_va==0x01290780, got {pr_obj.get('guest_eip_va')!r}")
            if len(pr_obj.get("last_d3d9_vk_breadcrumbs", [])) != 64:
                extra_errs.append("expected 64 wrapped breadcrumbs in last_d3d9_vk_breadcrumbs")

            for th in pr_obj.get("threads_arm64_pc_lr_x28", []):
                if not isinstance(th, dict):
                    continue
                nm = th.get("name")
                if nm == "GTA4_Main":
                    if th.get("sampled_ok") is True and int(th.get("pc_rel", "0x0"), 16) > 0:
                        main_pc_rel_verified = True
                elif nm == "GTA4_GuestJob":
                    if (
                        th.get("is_lifted") is True
                        and th.get("sampled_ok") is True
                        and th.get("guest_eip_va") == "0x00D9CAFE"
                        and int(th.get("pc_rel", "0x0"), 16) > 0
                    ):
                        lifted_verified = True
                elif nm == "GTA4_HostVk":
                    x28_int = int(th.get("x28", "0x0"), 16)
                    x28_ok = (os.uname().machine not in ("arm64", "aarch64")) or (
                        x28_int == 0x1122334455667788
                    )
                    if (
                        th.get("is_lifted") is False
                        and th.get("sampled_ok") is True
                        and th.get("guest_eip_va") == "0x00000000"
                        and x28_ok
                    ):
                        non_lifted_verified = True

            if not main_pc_rel_verified:
                extra_errs.append("GTA4_Main in-module pc_rel / sampled_ok verification failed")
            if not lifted_verified:
                extra_errs.append("GTA4_GuestJob lifted EIP / pc_rel verification failed")
            if not non_lifted_verified:
                extra_errs.append("GTA4_HostVk non-lifted raw x28 / zero EIP verification failed")

        multi_bucket_verified = any(
            float(r.get("pso_compile_ms", 0.0)) >= 10.0
            and float(r.get("stream_io_decompress_ms", 0.0)) >= 10.0
            and float(r.get("gpu_present_ms", 0.0)) >= 5.0
            and int(r.get("therm_stage", -1)) == 1
            for r in jk_recs
        )
        qa_jank_verified = any(
            int(r.get("present_frame", 0)) == 11 and float(r.get("cpu_logic_ms", 0.0)) >= 40.0
            for r in jk_recs
        )
        if not multi_bucket_verified:
            extra_errs.append("multi-bucket jank attribution record missing")
        if not qa_jank_verified:
            extra_errs.append("GTA4_QA_INJECT_JANK_MS frame-11 cpu_logic_ms spike missing")

        hang_schema_ok = bool(st_ok and pr_ok)
        jank_buckets_ok = bool(jk_ok and len(jk_recs) >= 2 and multi_bucket_verified and qa_jank_verified)
        all_ok = bool(hang_schema_ok and jank_buckets_ok and len(extra_errs) == 0)

        return all_ok, {
            "compiled": True,
            "run_rc": 0,
            "hang_dump_schema_ok": hang_schema_ok,
            "jank_spike_buckets_ok": jank_buckets_ok,
            "startup_watchdog_verified": st_ok,
            "present_2s_watchdog_verified": pr_ok,
            "lifted_thread_eip_verified": lifted_verified,
            "non_lifted_raw_x28_verified": non_lifted_verified,
            "in_module_pc_rel_verified": main_pc_rel_verified,
            "jank_records_validated": len(jk_recs),
            "present_stalled_duration_ms": pr_obj.get("stalled_duration_ms") if pr_obj else 0,
            "present_sample_wait_us": pr_obj.get("sample_wait_us") if pr_obj else -1,
            "build_id": pr_obj.get("build_id") if pr_obj else "",
            "errors": st_errs + pr_errs + jk_errs + extra_errs,
        }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Verify GTA IV Recomp Y700 Flight Recorder (D-B6)")
    ap.add_argument("--repo-root", default=str(REPO_ROOT_DEFAULT), help="Repository root path")
    ap.add_argument("--gates", default="", help="Path to docs/y700_gates_v2.json")
    ap.add_argument("--source", default="", help="Path to runtime/core/flight_recorder.c for static scan")
    ap.add_argument("--no-static-scan", action="store_true", help="Skip C source static SIGUSR2 scan")
    ap.add_argument("--self-test", action="store_true", help="Compile and run native C flight_recorder self-test")
    ap.add_argument("--hang-json", default="", help="Validate a hang_dump_*.json artifact")
    ap.add_argument("--jank-jsonl", default="", help="Validate a jank_spike_*.jsonl artifact")
    ap.add_argument("--telemetry-dir", default="", help="Validate hang/jank artifacts in a telemetry dir")
    ap.add_argument("--json", default="", help="Write verification report JSON to path")
    args = ap.parse_args(argv)

    repo_root = pathlib.Path(args.repo_root).resolve()
    gates_path = pathlib.Path(args.gates) if args.gates else (repo_root / "docs" / "y700_gates_v2.json")
    source_path = pathlib.Path(args.source) if args.source else (repo_root / "runtime" / "core" / "flight_recorder.c")

    try:
        policy = load_flight_recorder_policy(gates_path)
    except Exception as exc:
        print(f"[ERR] Failed to load flight_recorder_policy from {gates_path}: {exc}", file=sys.stderr)
        return 3

    if not (args.self_test or args.hang_json or args.jank_jsonl or args.telemetry_dir or args.source):
        ap.error("Specify --self-test or at least one of --hang-json / --jank-jsonl / --telemetry-dir / --source")

    static_ok = True
    static_info: Dict[str, Any] = {"skipped": True}
    if not args.no_static_scan and (args.self_test or args.source or source_path.is_file()):
        if not source_path.is_file():
            static_ok = False
            static_info = {"error": f"source file not found: {source_path}"}
        else:
            static_ok, static_info = audit_sigusr2_handler_source(source_path.read_text(encoding="utf-8"))

    hang_ok = True
    jank_ok = True
    checked_any_hang = False
    checked_any_jank = False
    errors: List[str] = []
    if not static_ok:
        errors.extend(static_info.get("violations", [static_info.get("error", "static scan failed")]))

    native_details: Optional[Dict[str, Any]] = None
    if args.self_test:
        n_ok, native_details = run_native_selftest(repo_root, policy)
        checked_any_hang = True
        checked_any_jank = True
        hang_ok = hang_ok and bool(native_details.get("hang_dump_schema_ok", False))
        jank_ok = jank_ok and bool(native_details.get("jank_spike_buckets_ok", False))
        if not n_ok:
            hang_ok = hang_ok and n_ok
            errors.extend(native_details.get("errors", [native_details.get("error", "native selftest failed")]))

    hang_files: List[pathlib.Path] = []
    jank_files: List[pathlib.Path] = []
    if args.hang_json:
        hang_files.append(pathlib.Path(args.hang_json))
    if args.jank_jsonl:
        jank_files.append(pathlib.Path(args.jank_jsonl))
    if args.telemetry_dir:
        tdir = pathlib.Path(args.telemetry_dir)
        if not tdir.is_dir():
            errors.append(f"telemetry directory not found: {tdir}")
            hang_ok = False
            jank_ok = False
        else:
            hw_glob = str(policy["hang_watchdog"].get("artifact_glob", "hang_dump_*.json"))
            js_glob = str(policy["jank_spike_recorder"].get("artifact_glob", "jank_spike_*.jsonl"))
            found_h = sorted(tdir.glob(hw_glob))
            found_j = sorted(tdir.glob(js_glob))
            if not found_h and not found_j:
                errors.append(f"no blackbox artifacts found in {tdir}")
                hang_ok = False
                jank_ok = False
            hang_files.extend(found_h)
            jank_files.extend(found_j)

    for hf in hang_files:
        checked_any_hang = True
        ok, h_errs, _ = validate_hang_dump_file(hf, policy)
        if not ok:
            hang_ok = False
            errors.extend([f"{hf.name}: {e}" for e in h_errs])

    for jf in jank_files:
        checked_any_jank = True
        ok, j_errs, _ = validate_jank_spike_file(jf, policy)
        if not ok:
            jank_ok = False
            errors.extend([f"{jf.name}: {e}" for e in j_errs])

    hang_schema_field = bool(hang_ok and checked_any_hang)
    jank_buckets_field = bool(jank_ok and checked_any_jank)
    passed = bool(
        static_ok
        and len(errors) == 0
        and (not checked_any_hang or hang_ok)
        and (not checked_any_jank or jank_ok)
    )

    report: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MB.4.1",
        "pass": passed,
        "hang_dump_schema_ok": hang_schema_field,
        "jank_spike_buckets_ok": jank_buckets_field,
        "sigusr2_async_signal_safe": static_ok,
        "static_scan": static_info,
        "errors": errors,
    }
    if native_details is not None:
        report["native_selftest"] = native_details

    if args.json:
        out_p = pathlib.Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(report, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
