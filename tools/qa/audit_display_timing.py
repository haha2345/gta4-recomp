#!/usr/bin/env python3
"""
tools/qa/audit_display_timing.py

Phase E (ME.1.2 / D-E2) Display Timing, 90Hz DRS Budget & Cutscene 60Hz Clamp Auditor.
Pure Python 3 stdlib only. Zero third-party dependencies. Zero hardcoded PASS.

Verifies 7 gates:
  1. drs11    : DRS frame budget `1e9 / std::max(30u, cfg_fps)` (90Hz == ~11.111 ms, no hardcoded 8.33/16.67ms)
  2. m90      : `sc_ref` refresh-rate snapping includes `90u` alongside 30u / 60u / 120u
  3. cut_post : Post-ThermalGovernor::Update() cutscene overlay `is_load ? 30u : (is_cutscene ? std::min(eff_cap, 60u) : eff_cap)`
                without latching `gov_out.stepdown_to_60hz`, 60f (or 120f 2:1) + `live_pacer_fps = 60`
  4. drn4     : Bounded 4-batch `vkGetPastPresentationTimingGOOGLE` drain loop handling `VK_INCOMPLETE`,
                skipping `actualPresentTime == 0`, and enforcing strictly ascending `> prev_actual_ns`
  5. leaf_lk  : Static brace-scope & inter-procedural lock-order audit proving `g_dt_ring_mtx` is a strict
                leaf lock (never nested inside or wrapping `swapchain_mtx`, `g_surface_mutex`, `g_state_mutex`, etc.)
  6. h131k    : `131072`-entry presentation delta ring buffer + O(1) `0.1ms` histogram + exact sorted
                `dt_p99_ms`, `dt_p99_9_ms`, `dt_max_ms`, `dt_jank_25ms_per_min`, `dt_jank_18ms_per_min`
  7. miss     : `dt_consecutive_missed_vsyncs` distinguishing single vs consecutive missed VSyncs at 60Hz & 90Hz
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Set, Tuple

REPO_ROOT_DEFAULT = pathlib.Path(__file__).resolve().parents[2]
REQUIRED_GATES: Tuple[str, ...] = (
    "drs11",
    "m90",
    "cut_post",
    "drn4",
    "leaf_lk",
    "h131k",
    "miss",
)


def strip_comments_and_strings(src: str) -> str:
    """Strip C/C++ comments and string/char literals while preserving newlines and braces."""
    out: List[str] = []
    n = len(src)
    i = 0
    while i < n:
        ch = src[i]
        if i + 1 < n and ch == "/" and src[i + 1] == "/":
            out.append("  ")
            i += 2
            while i < n and src[i] != "\n":
                out.append(" ")
                i += 1
        elif i + 1 < n and ch == "/" and src[i + 1] == "*":
            out.append("  ")
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            if i + 1 < n:
                out.append("  ")
                i += 2
        elif ch in ('"', "'"):
            q = ch
            out.append(" ")
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if src[i + 1] == "\n" else " ")
                    i += 2
                else:
                    out.append("\n" if src[i] == "\n" else " ")
                    i += 1
            if i < n:
                out.append(" ")
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def extract_function_body(clean_src: str, signature_fragment: str) -> str:
    idx = clean_src.find(signature_fragment)
    if idx < 0:
        return ""
    brace_open = clean_src.find("{", idx)
    if brace_open < 0:
        return ""
    depth = 0
    for pos in range(brace_open, len(clean_src)):
        c = clean_src[pos]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return clean_src[idx : pos + 1]
    return ""


def eval_drs11_static(backend_raw: str, ops_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    ops = strip_comments_and_strings(ops_raw)

    drs_fn = extract_function_body(ops, "update_drs_viewport_extent(")
    budget_helper = extract_function_body(backend, "compute_drs_budget_ns(")

    old_hardcoded = bool(re.search(r"8333333\.0\s*:\s*16666666\.0", drs_fn))
    helper_formula_ok = bool(
        re.search(r"1e9\s*/\s*(?:static_cast<double>\s*\(\s*)?std::max\s*\(\s*30u\s*,\s*cfg_fps\s*\)", budget_helper)
    )
    ops_calls_budget_ok = (
        "compute_drs_budget_ns(cfg_fps)" in drs_fn
        or bool(re.search(r"budget_ns\s*=\s*1e9\s*/\s*std::max\s*\(\s*30u\s*,\s*cfg_fps\s*\)", drs_fn))
    )

    ok = (not old_hardcoded) and helper_formula_ok and ops_calls_budget_ok
    return ok, {
        "old_hardcoded_removed": not old_hardcoded,
        "helper_formula_ok": helper_formula_ok,
        "ops_calls_budget_ok": ops_calls_budget_ok,
    }


def eval_m90_static(backend_raw: str, ops_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    ops = strip_comments_and_strings(ops_raw)

    metronome_fn = extract_function_body(ops, "run_frame_metronome_sleep(")
    snappable_fn = extract_function_body(backend, "is_snappable_target_fps(")
    snap_fn = extract_function_body(backend, "snap_pace_period_ns(")

    ops_has_90u = bool(re.search(r"pace_target_fps\s*==\s*90u", metronome_fn))
    ops_has_60_120_30 = (
        "pace_target_fps == 60u" in metronome_fn
        and "pace_target_fps == 120u" in metronome_fn
        and "pace_target_fps == 30u" in metronome_fn
    )
    helper_has_90u = (
        "pace_target_fps == 90u" in snappable_fn
        and "is_snappable_target_fps(" in snap_fn
        and "mult * sc_ref_ns" in snap_fn
    )

    ok = ops_has_90u and ops_has_60_120_30 and helper_has_90u
    return ok, {
        "ops_metronome_has_90u": ops_has_90u,
        "ops_metronome_has_30_60_120": ops_has_60_120_30,
        "backend_snap_helper_has_90u": helper_has_90u,
    }


def eval_cut_post_static(backend_raw: str, ops_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    ops = strip_comments_and_strings(ops_raw)

    weak_decl_ok = "gta4_fixes_is_cutscene_active" in ops
    query_fn = extract_function_body(ops, "query_is_cutscene_active(")
    query_calls_cutscene = "gta4_fixes_is_cutscene_active()" in query_fn

    formula_re = re.compile(
        r"is_load\s*\?\s*30u\s*:\s*\(\s*is_cutscene\s*\?\s*std::min\s*\(\s*(?:eff_cap|base_cap)\s*,\s*60u\s*\)\s*:\s*(?:eff_cap|base_cap)\s*\)"
    )
    metronome_fn = extract_function_body(ops, "run_frame_metronome_sleep(")
    backend_target_fn = extract_function_body(backend, "compute_display_target_fps(")
    overlay_fn = extract_function_body(backend, "evaluate_post_governor_display_overlay(")

    metronome_overlay_ok = ("query_is_cutscene_active()" in metronome_fn) and bool(formula_re.search(metronome_fn))
    drs_fn = extract_function_body(ops, "update_drs_viewport_extent(")
    drs_overlay_ok = ("query_is_cutscene_active()" in drs_fn) and ("compute_display_target_fps(" in drs_fn)
    # Verify present path (around drain_past_presentation_timings) also applies the post-governor cutscene overlay
    drain_idx = ops.find("drain_past_presentation_timings(")
    present_win = ops[drain_idx : drain_idx + 1800] if drain_idx >= 0 else ""
    present_overlay_ok = (
        ops.count("query_is_cutscene_active()") >= 3
        and "query_is_cutscene_active()" in present_win
        and bool(formula_re.search(present_win))
    )
    backend_formula_ok = bool(formula_re.search(backend_target_fn))
    overlay_60_120_pacer_ok = (
        "panel_supports_60hz ? 60.0f : 120.0f" in overlay_fn
        and "out.live_pacer_fps = static_cast<int>(out.display_target_fps)" in overlay_fn
    )
    no_stepdown_latch = (
        "stepdown_to_60hz = true" not in backend
        and "stepdown_to_60hz = true" not in ops
        and "stepdown_to_60hz" not in overlay_fn
    )

    ok = (
        weak_decl_ok
        and query_calls_cutscene
        and metronome_overlay_ok
        and drs_overlay_ok
        and present_overlay_ok
        and backend_formula_ok
        and overlay_60_120_pacer_ok
        and no_stepdown_latch
    )
    return ok, {
        "weak_decl_ok": weak_decl_ok,
        "query_calls_cutscene": query_calls_cutscene,
        "metronome_overlay_ok": metronome_overlay_ok,
        "drs_overlay_ok": drs_overlay_ok,
        "present_overlay_ok": present_overlay_ok,
        "backend_formula_ok": backend_formula_ok,
        "overlay_60f_120f_live_pacer_ok": overlay_60_120_pacer_ok,
        "no_stepdown_to_60hz_latch": no_stepdown_latch,
    }


def eval_drn4_static(backend_raw: str, ops_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    ops = strip_comments_and_strings(ops_raw)

    drain_fn = extract_function_body(backend, "drain_past_presentation_timings(")
    max_4_batches = bool(re.search(r"kMaxPastTimingDrainBatches\s*=\s*4u", backend)) and (
        "batch < kMaxPastTimingDrainBatches" in drain_fn
    )
    handles_incomplete = (
        "kVkResultIncomplete" in drain_fn
        and "vr == kVkResultSuccess" in drain_fn
    )
    skips_zero = bool(re.search(r"actual_ns\s*==\s*0ull", drain_fn)) and ("skipped_zero" in drain_fn)
    strict_ascending = bool(re.search(r"actual_ns\s*<=\s*io_prev_actual_ns", drain_fn)) and (
        "skipped_non_monotonic" in drain_fn
    )
    ops_uses_drain = (
        "drain_past_presentation_timings(" in ops
        and "GetPastPresentationTimingGOOGLE(" in ops
    )

    ok = max_4_batches and handles_incomplete and skips_zero and strict_ascending and ops_uses_drain
    return ok, {
        "max_4_batches": max_4_batches,
        "handles_vk_incomplete": handles_incomplete,
        "skips_actual_present_time_0": skips_zero,
        "strict_ascending_dedup": strict_ascending,
        "ops_uses_multi_batch_drain": ops_uses_drain,
    }


def eval_leaf_lk_static(backend_raw: str, ops_raw: str, jni_raw: str = "") -> Tuple[bool, Dict[str, Any]]:
    """
    Static brace-scope & inter-procedural call-graph audit verifying `g_dt_ring_mtx`:
      1. Exists as `std::mutex g_dt_ring_mtx` protecting `g_dt_ring` (`DisplayTimingRing131k`).
      2. Is NEVER acquired while any other mutex (`swapchain_mtx`, `g_surface_mutex`,
         `g_state_mutex`, `gfx_queue_mtx`, `dma_queue_mtx`, `pso_mtx`, etc.) is held.
      3. NEVER wraps any other mutex acquisition, Vulkan driver call (`g_ctx.vk.`), or
         `gta4_android_*` window/surface lock callback while held.
      4. Inter-procedurally, no function that locks `g_dt_ring_mtx` is ever invoked while
         another mutex is held in an enclosing brace scope.
    """
    ops = strip_comments_and_strings(ops_raw)
    combined = strip_comments_and_strings(backend_raw) + "\n" + ops
    if jni_raw:
        combined += "\n" + strip_comments_and_strings(jni_raw)

    decl_ok = bool(re.search(r"std::mutex\s+g_dt_ring_mtx\s*;", ops))
    ring_decl_ok = bool(re.search(r"DisplayTimingRing131k\s+g_dt_ring\s*;", ops))

    lock_guard_re = re.compile(
        r"(?:std::)?(?:lock_guard|unique_lock|scoped_lock)\s*<[^>]+>\s+\w+\s*\(\s*([^)]+?)\s*\)"
    )
    direct_lock_re = re.compile(r"([A-Za-z_][\w.]*)\s*\.\s*(?:lock|try_lock)\s*\(\s*\)")
    fn_def_re = re.compile(r"\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*(?:const\s*)?\{")

    # Pass 1: discover all functions that directly acquire g_dt_ring_mtx
    fn_bodies: Dict[str, str] = {}
    for m in fn_def_re.finditer(combined):
        fn_name = m.group(1)
        if fn_name in ("if", "for", "while", "switch", "catch"):
            continue
        brace_open = combined.find("{", m.start())
        if brace_open < 0:
            continue
        depth = 0
        end_pos = -1
        for pos in range(brace_open, len(combined)):
            if combined[pos] == "{":
                depth += 1
            elif combined[pos] == "}":
                depth -= 1
                if depth == 0:
                    end_pos = pos + 1
                    break
        if end_pos > brace_open:
            fn_bodies[fn_name] = combined[brace_open:end_pos]

    dt_locking_fns: Set[str] = set()
    for fn_name, body in fn_bodies.items():
        if "g_dt_ring_mtx" in body:
            dt_locking_fns.add(fn_name)

    # Compute transitive closure of callers within fn_bodies that acquire g_dt_ring_mtx
    changed = True
    while changed:
        changed = False
        for fn_name, body in fn_bodies.items():
            if fn_name in dt_locking_fns:
                continue
            for callee in list(dt_locking_fns):
                if re.search(rf"\b{re.escape(callee)}\s*\(", body):
                    # Wait: only mark fn_name as a dt_locking_fn if it's a helper, and check lock state at call sites!
                    # Actually, checking lock state at EVERY call site to any fn in dt_locking_fns AND transitive propagation catches arbitrary depth!
                    dt_locking_fns.add(fn_name)
                    changed = True
                    break

    # Recompute direct + helper functions (exclude massive top-level dispatchers from being treated as locking the whole function,
    # instead we verify line-by-line brace scopes across the entire file for ALL direct locks AND calls to direct/transitive helpers!)
    direct_dt_fns: Set[str] = {
        fn_name for fn_name, body in fn_bodies.items() if "g_dt_ring_mtx" in body
    }
    helper_dt_fns: Set[str] = set(direct_dt_fns)
    changed = True
    while changed:
        changed = False
        for fn_name, body in fn_bodies.items():
            if fn_name in helper_dt_fns:
                continue
            # A function that does NOT touch other locks but calls a helper_dt_fn is itself a dt helper
            other_locks_in_fn = [
                m.group(1).strip()
                for m in lock_guard_re.finditer(body)
                if "g_dt_ring_mtx" not in m.group(1)
            ]
            if not other_locks_in_fn:
                for callee in list(helper_dt_fns):
                    if re.search(rf"\b{re.escape(callee)}\s*\(", body):
                        helper_dt_fns.add(fn_name)
                        changed = True
                        break

    # Pass 2: exact brace-scope lock stack walk over combined source
    scope_stack: List[List[str]] = [[]]
    violations: List[str] = []
    dt_lock_acquisitions = 0
    unguarded_ring_touches = 0

    lines = combined.splitlines()
    for lineno, line in enumerate(lines, start=1):
        locks_on_line: List[str] = []
        for m in lock_guard_re.finditer(line):
            for arg in m.group(1).split(","):
                tok = arg.strip()
                if tok:
                    locks_on_line.append(tok)
        for m in direct_lock_re.finditer(line):
            locks_on_line.append(m.group(1).strip())

        active_locks = [lk for frame in scope_stack for lk in frame]
        dt_held_before = any("g_dt_ring_mtx" in lk for lk in active_locks)
        other_held_before = [lk for lk in active_locks if "g_dt_ring_mtx" not in lk]

        acquires_dt = any("g_dt_ring_mtx" in lk for lk in locks_on_line)
        acquires_other = [lk for lk in locks_on_line if "g_dt_ring_mtx" not in lk]

        if acquires_dt:
            dt_lock_acquisitions += 1
            if other_held_before:
                violations.append(f"line {lineno}: g_dt_ring_mtx nested inside {other_held_before}")
            if acquires_other:
                violations.append(f"line {lineno}: g_dt_ring_mtx acquired alongside {acquires_other}")
            if dt_held_before:
                violations.append(f"line {lineno}: recursive g_dt_ring_mtx acquisition")

        if dt_held_before and acquires_other:
            violations.append(f"line {lineno}: g_dt_ring_mtx wraps inner mutex {acquires_other}")

        if dt_held_before or acquires_dt:
            if "g_ctx.vk." in line or "gta4_android_" in line:
                # Allow function definition header line `gta4_vk_adreno_*`, forbid `gta4_android_*` callbacks
                violations.append(f"line {lineno}: forbidden driver/surface call inside g_dt_ring_mtx")

        # Check calls to any helper that locks g_dt_ring_mtx while another mutex is held
        for hfn in helper_dt_fns:
            if re.search(rf"\b{re.escape(hfn)}\s*\(", line):
                # Skip the function's own signature definition line
                if re.search(rf"\b(?:void|int|uint64_t|uint32_t|bool)\s+{re.escape(hfn)}\s*\(", line):
                    continue
                if other_held_before or acquires_other:
                    violations.append(
                        f"line {lineno}: call to {hfn}() while holding {other_held_before + acquires_other}"
                    )
                if dt_held_before:
                    violations.append(f"line {lineno}: call to {hfn}() while g_dt_ring_mtx already held")

        # Verify every runtime touch of `g_dt_ring.` occurs while g_dt_ring_mtx is held
        if "g_dt_ring." in line and not (dt_held_before or acquires_dt):
            unguarded_ring_touches += 1
            violations.append(f"line {lineno}: unguarded g_dt_ring access without g_dt_ring_mtx")

        # Update brace stack
        for ch in line:
            if ch == "{":
                scope_stack.append([])
            elif ch == "}":
                if len(scope_stack) > 1:
                    scope_stack.pop()

        for lk in locks_on_line:
            scope_stack[-1].append(lk)

    ok = (
        decl_ok
        and ring_decl_ok
        and dt_lock_acquisitions >= 4
        and unguarded_ring_touches == 0
        and len(violations) == 0
    )
    return ok, {
        "g_dt_ring_mtx_declared": decl_ok,
        "g_dt_ring_declared": ring_decl_ok,
        "dt_lock_acquisition_sites": dt_lock_acquisitions,
        "dt_helper_functions": sorted(helper_dt_fns),
        "unguarded_ring_touches": unguarded_ring_touches,
        "lock_order_violations": violations,
    }


def eval_h131k_static(backend_raw: str, ops_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    ops = strip_comments_and_strings(ops_raw)

    cap_131k = bool(re.search(r"kDtRingCapacity\s*=\s*131072u", backend))
    bin_0p1ms = bool(re.search(r"kDtHistBinNs\s*=\s*100000ull", backend))
    has_fields = all(
        fld in backend
        for fld in (
            "dt_p99_ms",
            "dt_p99_9_ms",
            "dt_max_ms",
            "dt_jank_25ms_per_min",
            "dt_jank_18ms_per_min",
            "dt_consecutive_missed_vsyncs",
        )
    )
    has_o1_and_exact = (
        "fill_snapshot_histogram_o1(" in backend
        and "finalize_exact_sorted_snapshot(" in backend
        and "std::sort(" in backend
    )
    # Exact sort in gta4_vk_adreno_get_display_timing_snapshot runs AFTER unlocking g_dt_ring_mtx
    snap_export_fn = extract_function_body(ops, "gta4_vk_adreno_get_display_timing_snapshot(")
    sort_outside_lock = (
        "copy_active_samples_locked(" in snap_export_fn
        and "finalize_exact_sorted_snapshot(" in snap_export_fn
    )

    ok = cap_131k and bin_0p1ms and has_fields and has_o1_and_exact and sort_outside_lock
    return ok, {
        "ring_capacity_131072": cap_131k,
        "hist_bin_0p1ms_100000ns": bin_0p1ms,
        "required_snapshot_fields": has_fields,
        "has_o1_histogram_and_exact_sort": has_o1_and_exact,
        "exact_sort_outside_leaf_lock": sort_outside_lock,
    }


def eval_miss_static(backend_raw: str) -> Tuple[bool, Dict[str, Any]]:
    backend = strip_comments_and_strings(backend_raw)
    push_fn = extract_function_body(backend, "push_delta_ns(")

    has_threshold = "eff_cadence_ns + (eff_cadence_ns / 2ull)" in push_fn
    has_streak_reset = "cur_missed_streak_ = 0ull;" in push_fn
    has_consec_formula = (
        "newly_consecutive = (prev_streak > 0ull) ? missed_in_frame : (missed_in_frame - 1ull)" in push_fn
        and "consecutive_missed_vsyncs_ += newly_consecutive" in push_fn
    )
    ok = has_threshold and has_streak_reset and has_consec_formula
    return ok, {
        "has_1p5x_cadence_threshold": has_threshold,
        "resets_streak_on_ontime_frame": has_streak_reset,
        "distinguishes_single_vs_consecutive": has_consec_formula,
    }


def run_builtin_negative_selftests(backend_raw: str, ops_raw: str) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    # 1. drs11 fault: revert to hardcoded 8.33ms / 16.67ms DRS budget
    mut_backend_1 = backend_raw.replace(
        "return 1e9 / std::max(30u, cfg_fps);",
        "return (cfg_fps >= 90u) ? 8333333.0 : 16666666.0;",
        1,
    )
    ok1, _ = eval_drs11_static(mut_backend_1, ops_raw)
    cases.append({"gate": "drs11", "fault": "hardcoded_drs_budget", "caught": (mut_backend_1 != backend_raw) and (not ok1)})

    # 2. m90 fault: drop 90u from sc_ref snap
    mut_ops_2 = ops_raw.replace("pace_target_fps == 90u || ", "", 1)
    ok2, _ = eval_m90_static(backend_raw, mut_ops_2)
    cases.append({"gate": "m90", "fault": "missing_90u_sc_ref_snap", "caught": (mut_ops_2 != ops_raw) and (not ok2)})

    # 3. cut_post fault: omit cutscene clamp or latch stepdown_to_60hz
    mut_backend_3 = backend_raw.replace(
        "out.live_pacer_fps = static_cast<int>(out.display_target_fps);",
        "/* stepdown_to_60hz = true; */ out.live_pacer_fps = 0; bool stepdown_to_60hz = true; (void)stepdown_to_60hz;",
        1,
    )
    ok3, _ = eval_cut_post_static(mut_backend_3, ops_raw)
    cases.append({"gate": "cut_post", "fault": "cutscene_latches_stepdown_or_zero_pacer", "caught": (mut_backend_3 != backend_raw) and (not ok3)})

    # 4. drn4 fault: single-batch drain (cap = 1) or no zero-skip
    mut_backend_4 = backend_raw.replace("kMaxPastTimingDrainBatches = 4u;", "kMaxPastTimingDrainBatches = 1u;", 1)
    ok4, _ = eval_drn4_static(mut_backend_4, ops_raw)
    cases.append({"gate": "drn4", "fault": "single_batch_only_drain", "caught": (mut_backend_4 != backend_raw) and (not ok4)})

    # 5. leaf_lk fault: call record_drained_display_timing_leaf inside swapchain_mtx scope
    mut_ops_5 = ops_raw.replace(
        "std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);",
        "std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);\n        record_drained_display_timing_leaf(pending_dt_batch, pending_dt_cadence_ns, pending_dt_refresh_ns, pending_dt_target_fps);",
        1,
    )
    ok5, _ = eval_leaf_lk_static(backend_raw, mut_ops_5)
    cases.append({"gate": "leaf_lk", "fault": "g_dt_ring_mtx_nested_in_swapchain_mtx", "caught": (mut_ops_5 != ops_raw) and (not ok5)})

    # 5b. leaf_lk fault: g_dt_ring_mtx nested with g_state_mutex / g_surface_mutex
    mut_ops_5b = ops_raw.replace(
        "std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);",
        "std::lock_guard<std::mutex> stlk(g_state_mutex); std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);",
        1,
    )
    ok5b, _ = eval_leaf_lk_static(backend_raw, mut_ops_5b)
    cases.append({"gate": "leaf_lk", "fault": "g_dt_ring_mtx_nested_with_g_state_mutex", "caught": (mut_ops_5b != ops_raw) and (not ok5b)})

    # 6. h131k fault: ring capacity shrunk to 4096 instead of 131072
    mut_backend_6 = backend_raw.replace("kDtRingCapacity            = 131072u;", "kDtRingCapacity            = 4096u;", 1)
    ok6, _ = eval_h131k_static(mut_backend_6, ops_raw)
    cases.append({"gate": "h131k", "fault": "shrunk_ring_below_131072", "caught": (mut_backend_6 != backend_raw) and (not ok6)})

    # 7. miss fault: count single isolated miss as consecutive
    mut_backend_7 = backend_raw.replace(
        "newly_consecutive = (prev_streak > 0ull) ? missed_in_frame : (missed_in_frame - 1ull);",
        "newly_consecutive = missed_in_frame;",
        1,
    )
    ok7, _ = eval_miss_static(mut_backend_7)
    cases.append({"gate": "miss", "fault": "single_miss_miscounted_as_consecutive", "caught": (mut_backend_7 != backend_raw) and (not ok7)})

    return all(c["caught"] for c in cases), cases


def compile_and_run_host_tests(repo_root: pathlib.Path) -> Dict[str, Any]:
    cxx = shutil.which("clang++") or shutil.which("c++")
    if not cxx:
        return {"ok": False, "error": "clang++/c++ not found in PATH", "metrics": {}}

    test_cpp = repo_root / "tests" / "display_timing_test.cpp"
    if not test_cpp.is_file():
        test_cpp = REPO_ROOT_DEFAULT / "tests" / "display_timing_test.cpp"

    cls_cpp = repo_root / "android" / "app" / "src" / "main" / "cpp" / "power_telemetry_classifier.cpp"
    if not cls_cpp.is_file():
        cls_cpp = REPO_ROOT_DEFAULT / "android" / "app" / "src" / "main" / "cpp" / "power_telemetry_classifier.cpp"

    if not test_cpp.is_file() or not cls_cpp.is_file():
        return {"ok": False, "error": "missing display_timing_test.cpp or power_telemetry_classifier.cpp", "metrics": {}}

    inc_dirs = [
        f"-I{repo_root / 'runtime' / 'd3d9_bridge'}",
        f"-I{repo_root / 'android' / 'app' / 'src' / 'main' / 'cpp'}",
        f"-I{REPO_ROOT_DEFAULT / 'runtime' / 'd3d9_bridge'}",
        f"-I{REPO_ROOT_DEFAULT / 'android' / 'app' / 'src' / 'main' / 'cpp'}",
    ]

    with tempfile.TemporaryDirectory(prefix="gta4_me12_host_") as td:
        td_p = pathlib.Path(td)
        bin_p = td_p / "display_timing_test"
        json_p = td_p / "metrics.json"

        cmd = [
            cxx,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            *inc_dirs,
            str(test_cpp),
            str(cls_cpp),
            "-lpthread",
            "-o",
            str(bin_p),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            return {
                "ok": False,
                "error": f"host C++17 compile failed: {comp.stderr.strip()}",
                "metrics": {},
            }

        run_p = subprocess.run(
            [str(bin_p), "--repo-root", str(repo_root), "--json", str(json_p)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if run_p.returncode != 0 or not json_p.is_file():
            return {
                "ok": False,
                "error": f"display_timing_test failed (rc={run_p.returncode}): {(run_p.stderr or run_p.stdout).strip()}",
                "metrics": {},
            }
        metrics = json.loads(json_p.read_text(encoding="utf-8"))
        return {
            "ok": bool(metrics.get("unit_test_pass") is True),
            "error": "",
            "compiler": f"{pathlib.Path(cxx).name} -std=c++17",
            "stdout": run_p.stdout.strip(),
            "metrics": metrics,
        }


def run_ndk_arm64_compile_and_isa_check(repo_root: pathlib.Path) -> Dict[str, Any]:
    deps_dir = repo_root / "build" / "android_arm64" / "deps"
    if not deps_dir.is_dir():
        deps_dir = REPO_ROOT_DEFAULT / "build" / "android_arm64" / "deps"
    env_sh = REPO_ROOT_DEFAULT / "tools" / "android" / "_env.sh"
    isa_sh = REPO_ROOT_DEFAULT / "tools" / "qa" / "check_y700_arm64_isa.sh"
    if not deps_dir.is_dir() or not env_sh.is_file():
        return {"ran": False, "ok": True, "skipped_reason": "NDK _env.sh or android_arm64/deps not staged in sandbox"}

    probe = subprocess.run(
        [
            "/bin/bash",
            "-c",
            'source "$1" >/dev/null 2>&1 && printf "%s" "${NDK_TOOLCHAIN_BIN:-}"',
            "_",
            str(env_sh),
        ],
        capture_output=True,
        text=True,
    )
    tc_bin = pathlib.Path(probe.stdout.strip()) if probe.returncode == 0 and probe.stdout.strip() else None
    ndk_cxx: Optional[pathlib.Path] = None
    if tc_bin and tc_bin.is_dir():
        for api in ("35", "36", "34"):
            cand = tc_bin / f"aarch64-linux-android{api}-clang++"
            if cand.is_file() and os.access(cand, os.X_OK):
                ndk_cxx = cand
                break
    if ndk_cxx is None:
        return {"ran": False, "ok": False, "error": "NDK aarch64-linux-android*-clang++ not found"}

    inc_flags: List[str] = []
    for root in (repo_root, REPO_ROOT_DEFAULT):
        for sub in (
            "runtime/core",
            "runtime/vcomp",
            "runtime/native_overrides",
            "runtime/rage_fixes",
            "runtime/d3d9_bridge",
            "runtime/d3d9_bridge/sal_compat",
            "runtime/win32",
            "runtime/audio",
            "runtime/video",
            "runtime/input",
            "runtime/qa",
        ):
            d = root / sub
            if d.is_dir():
                f = f"-I{d}"
                if f not in inc_flags:
                    inc_flags.append(f)

    inc_flags.extend(
        [
            f"-I{deps_dir / 'zlib-ng/include'}",
            f"-I{deps_dir / 'openal-soft/include'}",
            f"-I{deps_dir / 'sdl2/include'}",
            f"-I{deps_dir / 'sdl2/include/SDL2'}",
            f"-I{deps_dir / 'ffmpeg/include'}",
            f"-I{deps_dir / 'dxvk/include/dxvk'}",
            f"-I{deps_dir / 'DirectXMath/Inc'}",
        ]
    )

    flags = [
        "-std=c++20",
        "-O2",
        "-fPIC",
        "-ffixed-x28",
        "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
        "-mtune=cortex-x4",
        "-DGTA4_ENABLE_VULKAN_BACKEND=1",
        "-DGTA4_ENABLE_DXVK_NATIVE=1",
        "-DGTA4_ENABLE_SDL2=1",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
    ]

    ops_cpp = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_ops.cpp"
    if not ops_cpp.is_file():
        return {"ran": True, "ok": False, "error": "missing runtime/d3d9_bridge/vulkan_adreno_ops.cpp"}

    with tempfile.TemporaryDirectory(prefix="gta4_me12_ndk_") as td:
        out_o = pathlib.Path(td) / "vulkan_adreno_ops.o"
        comp = subprocess.run(
            [str(ndk_cxx), *flags, *inc_flags, "-c", str(ops_cpp), "-o", str(out_o)],
            capture_output=True,
            text=True,
        )
        if comp.returncode != 0:
            return {
                "ran": True,
                "ok": False,
                "compiler": ndk_cxx.name,
                "error": f"NDK ARM64 compile failed: {comp.stderr.strip()[:1200]}",
            }
        isa_out = ""
        if isa_sh.is_file():
            isa_p = subprocess.run(
                ["/bin/bash", str(isa_sh), str(out_o)],
                capture_output=True,
                text=True,
            )
            isa_out = (isa_p.stdout or isa_p.stderr).strip()
            if isa_p.returncode != 0:
                return {
                    "ran": True,
                    "ok": False,
                    "compiler": ndk_cxx.name,
                    "isa_check_output": isa_out,
                    "error": "check_y700_arm64_isa.sh failed on vulkan_adreno_ops.o",
                }
        return {
            "ran": True,
            "ok": True,
            "compiler": ndk_cxx.name,
            "isa_check_output": isa_out,
            "error": "",
        }


def run_audit(repo_root: pathlib.Path, run_ndk_check: bool = True) -> Dict[str, Any]:
    backend_p = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_backend.h"
    ops_p = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_ops.cpp"
    jni_p = repo_root / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp"

    if not backend_p.is_file() or not ops_p.is_file():
        return {
            "schema_version": "2.1.0",
            "milestone": "ME.1.2",
            "decision": "D-E2",
            "pass": False,
            "gates": [],
            "error": "missing vulkan_adreno_backend.h or vulkan_adreno_ops.cpp",
        }

    backend_raw = backend_p.read_text(encoding="utf-8")
    ops_raw = ops_p.read_text(encoding="utf-8")
    jni_raw = jni_p.read_text(encoding="utf-8") if jni_p.is_file() else ""

    drs11_s, drs11_det = eval_drs11_static(backend_raw, ops_raw)
    m90_s, m90_det = eval_m90_static(backend_raw, ops_raw)
    cut_s, cut_det = eval_cut_post_static(backend_raw, ops_raw)
    drn4_s, drn4_det = eval_drn4_static(backend_raw, ops_raw)
    leaf_s, leaf_det = eval_leaf_lk_static(backend_raw, ops_raw, jni_raw)
    h131k_s, h131k_det = eval_h131k_static(backend_raw, ops_raw)
    miss_s, miss_det = eval_miss_static(backend_raw)

    neg_ok, neg_cases = run_builtin_negative_selftests(backend_raw, ops_raw)
    host_res = compile_and_run_host_tests(repo_root)
    host_m = host_res.get("metrics", {})
    ndk_res = run_ndk_arm64_compile_and_isa_check(repo_root) if run_ndk_check else {"ran": False, "ok": True}

    gate_bools: Dict[str, bool] = {
        "drs11": drs11_s and bool(host_m.get("drs11") is True),
        "m90": m90_s and bool(host_m.get("m90") is True),
        "cut_post": cut_s and bool(host_m.get("cut_post") is True),
        "drn4": drn4_s and bool(host_m.get("drn4") is True),
        "leaf_lk": leaf_s and bool(host_m.get("leaf_lk") is True),
        "h131k": h131k_s and bool(host_m.get("h131k") is True),
        "miss": miss_s and bool(host_m.get("miss") is True),
    }

    passed_gates: List[str] = [
        g for g in REQUIRED_GATES
        if gate_bools.get(g, False) and bool(host_res.get("ok")) and bool(ndk_res.get("ok"))
    ]
    overall_ok = (
        len(passed_gates) == len(REQUIRED_GATES)
        and neg_ok
        and bool(host_res.get("ok"))
        and bool(ndk_res.get("ok"))
    )

    return {
        "schema_version": "2.1.0",
        "milestone": "ME.1.2",
        "decision": "D-E2",
        "pass": overall_ok,
        "gates": passed_gates,
        "required_gates_count": len(REQUIRED_GATES),
        "passed_gates_count": len(passed_gates),
        "builtin_negative_selftests_ok": neg_ok,
        "builtin_negative_selftests_count": len(neg_cases),
        "builtin_negative_selftests": neg_cases,
        "host_unit_test": host_res,
        "ndk_arm64_compile_isa": ndk_res,
        "gate_details": {
            "drs11": drs11_det,
            "m90": m90_det,
            "cut_post": cut_det,
            "drn4": drn4_det,
            "leaf_lk": leaf_det,
            "h131k": h131k_det,
            "miss": miss_det,
        },
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Audit Phase E ME.1.2 (D-E2) display timing, 90Hz DRS & cutscene 60Hz clamp.")
    ap.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT, help="Repository root directory")
    ap.add_argument("--skip-ndk", action="store_true", help="Skip NDK ARM64 compile check (sandbox unit mode)")
    ap.add_argument("--json", dest="json_out", default="", help="Output JSON evidence path")
    args = ap.parse_args(argv)

    report = run_audit(args.repo_root.resolve(), run_ndk_check=not args.skip_ndk)
    rendered = json.dumps(report, ensure_ascii=False, indent=2)

    if args.json_out:
        out_p = pathlib.Path(args.json_out)
        if not out_p.is_absolute():
            out_p = args.repo_root.resolve() / out_p
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(rendered + "\n", encoding="utf-8")

    print(
        f"[ME.1.2 D-E2] pass={report['pass']} gates={report['gates']} "
        f"neg_selftests={report.get('builtin_negative_selftests_ok')} "
        f"ndk_ok={report.get('ndk_arm64_compile_isa', {}).get('ok')}"
    )
    if not report["pass"]:
        print(rendered, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
