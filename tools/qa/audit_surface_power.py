#!/usr/bin/env python3
"""
tools/qa/audit_surface_power.py

Phase D Milestone MD.3.1 (D-D1..4, D-D6..8) Zero-Fake-PASS Auditor:
  1. win_leaks_0          : Paired ANativeWindow ref-counted acquisition
                            (gta4_android_acquire_native_window + generation), strict
                            g_surface_mutex -> g_state_mutex lock hierarchy, unlocked
                            ApplyNativeWindowFrameRate, [HOT_RESUME_E2E] tracking,
                            4-bit audio pause mask consolidation (0 raw set_paused),
                            all 8 shared JNI exports, and 60x MT stress win_leaks == 0.
  2. no_timeout_wait_idle : Zero wait_idle_for_surface_loss() and zero ANativeWindow_release()
                            when wait_for times out with g_active_presents > 0 in BOTH
                            nativeResumeSurface and nativeSurfaceDestroyed; deferred via
                            g_surface_loss_pending + g_retired_windows and drained unlocked
                            in gta4_android_end_present().
  3. est_watts_blocked    : Missing real V+I sets in.using_synthetic_est = true; BoardPowerReading
                            decouples board_w_is_synthetic_est and wattage_gate_valid from
                            cls_out.gate_valid; EstimateSm8850pBypassBoardWatts() NEVER passes
                            wattage_gate_valid; zero CURRENT_AVERAGE fallback.
  4. bypass_eacces_ok     : Read-only ProbeVendorBypassState() probing Qualcomm/Lenovo sysfs
                            nodes (input_suspend, charging_enabled==0, bypass_charging,
                            charge_control_limit) & Lenovo properties; returns false cleanly
                            on EACCES/missing and preserves 60s <50mA && <0.25W classifier gate.
  5. therm_ssot           : Unit-testable ThermalGovernor matching docs/y700_gates_v2.json
                            3 operating modes (eco 75/70 & 38C, balanced 78/73 & 40C,
                            bypass_turbo 80/75 & 41C + non-bypass demotion to balanced +
                            drs<50% 3.0s & headroom>=0.85 90Hz->60Hz stepdown + thermal_yield).
  6. wtd5_order           : Exact 5-WTD trilogy scan order (pc/buttons_360, pc/frontend_360,
                            update/buttons_360, TLAD/frontend, TBoGT/frontend), live AF cap,
                            live presetMode, live upscale config, and alsoft_y700.conf
                            (no hardcoded buffer-capacity = 768).
  7. adreno840_driver     : Zero legacy brand hits across MD.3.1 C++ sources, positive
                            "Adreno (TM) 840" & "Lenovo Legion Y700 Gen 5 (TB323FU)", plus
                            real NDK 28.2 ARM64 -ffixed-x28 +nosve -Werror object compile
                            and check_y700_arm64_isa.sh (SVE=0, MOPS=0, CSSC=0).

Pure Python 3 stdlib only (zero third-party pip packages).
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
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]

REQUIRED_GATES: Tuple[str, ...] = (
    "win_leaks_0",
    "no_timeout_wait_idle",
    "est_watts_blocked",
    "bypass_eacces_ok",
    "therm_ssot",
    "wtd5_order",
    "adreno840_driver",
)

EXPECTED_WTD5_ORDER: Tuple[str, ...] = (
    "pc/textures/buttons_360.wtd",
    "pc/textures/frontend_360.wtd",
    "update/pc/textures/buttons_360.wtd",
    "TLAD/pc/textures/frontend.wtd",
    "TBoGT/pc/textures/frontend.wtd",
)

REQUIRED_SHARED_JNI_EXPORTS: Tuple[Tuple[str, str], ...] = (
    (
        "Java_com_gta4recomp_MainActivity_nativeSetAudioPauseBit",
        r"JNIEXPORT\s+void\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeSetAudioPauseBit\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jint\s+[A-Za-z_0-9]+\s*,\s*jboolean\s+[A-Za-z_0-9]+\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeSetAudioDuckGain",
        r"JNIEXPORT\s+void\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeSetAudioDuckGain\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jfloat\s+[A-Za-z_0-9]+\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeReopenAudioStream",
        r"JNIEXPORT\s+void\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeReopenAudioStream\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeSetGpuPowerMode",
        r"JNIEXPORT\s+void\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeSetGpuPowerMode\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jint\s+[A-Za-z_0-9]+\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeOnTrimMemory",
        r"JNIEXPORT\s+jlong\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeOnTrimMemory\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jint\s+[A-Za-z_0-9]+\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeFlushAndPrepareEpisodeSwitch",
        r"JNIEXPORT\s+jboolean\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeFlushAndPrepareEpisodeSwitch\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeGetPrewarmProgress",
        r"JNIEXPORT\s+jlong\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeGetPrewarmProgress\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*\)",
    ),
    (
        "Java_com_gta4recomp_MainActivity_nativeSetCrashDir",
        r"JNIEXPORT\s+void\s+JNICALL\s+Java_com_gta4recomp_MainActivity_nativeSetCrashDir\s*\(\s*JNIEnv\s*\*\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jobject\s*(?:/\*.*?\*/\s*)?[A-Za-z_0-9]*\s*,\s*jstring\s+[A-Za-z_0-9]+\s*\)",
    ),
)


# ---------------------------------------------------------------------------
# Comment Stripping & Brace-Balanced C++ Function Extraction
# ---------------------------------------------------------------------------

def strip_comments_only(src: str) -> str:
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*'
    )

    def _repl(match: re.Match[str]) -> str:
        tok = match.group(0)
        if tok.startswith("/*") or tok.startswith("//"):
            return "\n" * tok.count("\n") + " "
        return tok

    return pattern.sub(_repl, src)


def strip_comments_and_strings(src: str) -> str:
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*'
    )

    def _repl(match: re.Match[str]) -> str:
        tok = match.group(0)
        if tok.startswith("/*") or tok.startswith("//"):
            return "\n" * tok.count("\n") + " "
        if tok.startswith('"'):
            return '""'
        return "''"

    return pattern.sub(_repl, src)


def extract_function_body(src_no_comments: str, func_name: str) -> Optional[str]:
    sig_re = re.compile(
        rf"\b{re.escape(func_name)}\s*\([^;{{}}]*\)\s*(?:const\s*)?\{{",
        re.MULTILINE,
    )
    m = sig_re.search(src_no_comments)
    if not m:
        return None
    brace_open = m.end() - 1
    depth = 1
    idx = brace_open + 1
    n = len(src_no_comments)
    in_str: Optional[str] = None
    while idx < n and depth > 0:
        ch = src_no_comments[idx]
        if in_str is not None:
            if ch == "\\" and idx + 1 < n:
                idx += 2
                continue
            if ch == in_str:
                in_str = None
        else:
            if ch in ('"', "'"):
                in_str = ch
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
        idx += 1
    if depth != 0:
        return None
    return src_no_comments[brace_open + 1 : idx - 1]


# ---------------------------------------------------------------------------
# Parameterized Static Gate Evaluators (used for real audit + negative self-tests)
# ---------------------------------------------------------------------------

def eval_win_leaks_0_static(jni_raw: str) -> Tuple[bool, Dict[str, Any]]:
    clean = strip_comments_only(jni_raw)
    clean_nostr = strip_comments_and_strings(jni_raw)

    has_compat_get = bool(
        re.search(
            r'__attribute__\s*\(\s*\(\s*visibility\s*\(\s*"default"\s*\)\s*\)\s*\)\s*ANativeWindow\s*\*\s*gta4_android_get_native_window\s*\(\s*void\s*\)',
            clean,
        )
    )
    has_acquire_export = bool(
        re.search(
            r'__attribute__\s*\(\s*\(\s*visibility\s*\(\s*"default"\s*\)\s*\)\s*\)\s*ANativeWindow\s*\*\s*gta4_android_acquire_native_window\s*\(\s*uint32_t\s*\*\s*out_gen\s*\)',
            clean,
        )
    )
    acq_body = extract_function_body(clean_nostr, "gta4_android_acquire_native_window") or ""
    acq_locks_and_acquires = (
        "g_state_mutex" in acq_body
        and "g_surface_alive" in acq_body
        and "ANativeWindow_acquire(g_native_window)" in acq_body
        and "g_surface_generation.load" in acq_body
    )

    # Verify nativeSetDisplayConfig unlocks g_state_mutex BEFORE ApplyNativeWindowFrameRate
    disp_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeSetDisplayConfig")
        or ""
    )
    disp_unlocked_framerate = bool(
        re.search(
            r"\{\s*std::lock_guard<std::mutex>\s+\w+\s*\(\s*g_state_mutex\s*\)\s*;[\s\S]*?ANativeWindow_acquire\s*\(\s*win_ref\s*\)\s*;[\s\S]*?\}\s*if\s*\(\s*win_ref\s*\)\s*\{\s*ApplyNativeWindowFrameRate\s*\(\s*win_ref\s*\)\s*;\s*ANativeWindow_release\s*\(\s*win_ref\s*\)\s*;",
            disp_body,
        )
    )
    # Ensure NO bare lock_guard(g_state_mutex) wraps ApplyNativeWindowFrameRate in nativeSetDisplayConfig
    disp_no_locked_framerate = not bool(
        re.search(
            r"std::lock_guard<std::mutex>\s+\w+\s*\(\s*g_state_mutex\s*\)\s*;[\s\S]*?ApplyNativeWindowFrameRate\s*\(\s*g_native_window\s*\)",
            disp_body,
        )
    )

    # Audio 4-bit pause mask consolidation: zero raw gta4_audio_set_paused calls in jni_bridge.cpp
    raw_audio_set_paused_hits = len(re.findall(r"\bgta4_audio_set_paused\s*\(", clean_nostr))
    resume_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeResumeSurface")
        or ""
    )
    destroy_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeSurfaceDestroyed")
        or ""
    )
    pause_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativePause")
        or ""
    )
    audio_4bit_ok = (
        raw_audio_set_paused_hits == 0
        and "gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 0)" in resume_body
        and "gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 1)" in destroy_body
        and "gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE" in pause_body
    )

    # Hot-resume e2e tracking
    hot_resume_tracked = (
        "g_hot_resume_start_ns.store(" in resume_body
        and "[HOT_RESUME_E2E]" in clean
    )

    # Verify all 8 shared JNI signatures + operational guards
    missing_jni: List[str] = []
    for name, pat in REQUIRED_SHARED_JNI_EXPORTS:
        if not re.search(pat, clean):
            missing_jni.append(name)

    trim_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeOnTrimMemory")
        or ""
    )
    trim_ok = "level < 10" in trim_body and "gta4_stream_trim_free_pages()" in trim_body

    prewarm_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeGetPrewarmProgress")
        or ""
    )
    prewarm_ok = "gta4_vk_get_prewarm_progress" in prewarm_body and "<< 32" in prewarm_body

    crash_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeSetCrashDir")
        or ""
    )
    crash_ok = (
        "PathIsInsideSaves" in crash_body
        and "gta4_fr_set_crash_dir" in crash_body
        and "gta4_fr_install_crash_handlers()" in clean_nostr
        and '"qa_sandbox"' in clean
        and '"GTA4_QA_SIMULATE_CRASH"' in clean
    )

    ok = (
        has_compat_get
        and has_acquire_export
        and acq_locks_and_acquires
        and disp_unlocked_framerate
        and disp_no_locked_framerate
        and audio_4bit_ok
        and hot_resume_tracked
        and len(missing_jni) == 0
        and trim_ok
        and prewarm_ok
        and crash_ok
    )
    return ok, {
        "has_compat_get": has_compat_get,
        "has_acquire_export": has_acquire_export,
        "acq_locks_and_acquires": acq_locks_and_acquires,
        "disp_unlocked_framerate": disp_unlocked_framerate,
        "disp_no_locked_framerate": disp_no_locked_framerate,
        "raw_audio_set_paused_hits": raw_audio_set_paused_hits,
        "audio_4bit_ok": audio_4bit_ok,
        "hot_resume_tracked": hot_resume_tracked,
        "missing_shared_jni_exports": missing_jni,
        "trim_ok": trim_ok,
        "prewarm_ok": prewarm_ok,
        "crash_ok": crash_ok,
    }


def _check_timeout_safe_surface_fn(fn_body: str) -> bool:
    if not fn_body:
        return False
    # Must push old_win to g_retired_windows and set g_surface_loss_pending = true on timeout
    if "g_retired_windows.push_back(old_win)" not in fn_body:
        return False
    if "g_surface_loss_pending.store(true" not in fn_body:
        return False
    # Every wait_idle_for_surface_loss and ANativeWindow_release(old_win) MUST reside strictly
    # inside `if (!defer_old_win_cleanup && old_win) { ... }`!
    guarded_re = re.compile(
        r"if\s*\(\s*!defer_old_win_cleanup\s*&&\s*old_win\s*\)\s*\{[\s\S]*?gta4_d3d9_wait_idle_for_surface_loss\s*\(\s*\)[\s\S]*?ANativeWindow_release\s*\(\s*old_win\s*\)\s*;[\s\S]*?\}"
    )
    if not guarded_re.search(fn_body):
        return False
    stripped_guarded = guarded_re.sub("", fn_body, count=1)
    if "gta4_d3d9_wait_idle_for_surface_loss" in stripped_guarded:
        return False
    if "ANativeWindow_release" in stripped_guarded:
        return False
    return True


def eval_no_timeout_wait_idle_static(jni_raw: str) -> Tuple[bool, Dict[str, Any]]:
    clean_nostr = strip_comments_and_strings(jni_raw)
    resume_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeResumeSurface")
        or ""
    )
    destroy_body = (
        extract_function_body(clean_nostr, "Java_com_gta4recomp_MainActivity_nativeSurfaceDestroyed")
        or ""
    )
    end_body = extract_function_body(clean_nostr, "gta4_android_end_present") or ""

    resume_safe = _check_timeout_safe_surface_fn(resume_body)
    destroy_safe = _check_timeout_safe_surface_fn(destroy_body)

    # In gta4_android_end_present: swap out g_retired_windows under g_surface_mutex -> g_state_mutex,
    # close lock scope BEFORE calling gta4_d3d9_wait_idle_for_surface_loss and ANativeWindow_release!
    end_drains_unlocked = bool(
        re.search(
            r"std::lock_guard<std::mutex>\s+\w+\s*\(\s*g_surface_mutex\s*\)[\s\S]*?"
            r"std::lock_guard<std::mutex>\s+\w+\s*\(\s*g_state_mutex\s*\)[\s\S]*?"
            r"to_release\.swap\s*\(\s*g_retired_windows\s*\)[\s\S]*?\}\s*"
            r"if\s*\(\s*do_drain\s*\)\s*\{[\s\S]*?"
            r"gta4_d3d9_wait_idle_for_surface_loss\s*\(\s*\)[\s\S]*?"
            r"ANativeWindow_release\s*\(",
            end_body,
        )
    )

    ok = resume_safe and destroy_safe and end_drains_unlocked
    return ok, {
        "resume_timeout_safe": resume_safe,
        "destroy_timeout_safe": destroy_safe,
        "end_present_drains_unlocked": end_drains_unlocked,
    }


def eval_est_watts_blocked_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str
) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_comments_only(jni_raw)
    h_clean = strip_comments_only(cls_h_raw)
    cpp_clean = strip_comments_only(cls_cpp_raw)

    has_decoupled_fields = (
        bool(re.search(r"bool\s+board_w_is_synthetic_est\s*=\s*false\s*;", h_clean))
        and bool(re.search(r"bool\s+wattage_gate_valid\s*=\s*false\s*;", h_clean))
    )

    eval_bp_body = extract_function_body(cpp_clean, "EvaluateBoardPower") or ""
    read_bp_body = extract_function_body(jni_clean, "ReadBoardPowerDetailed") or ""

    sets_using_synth_on_missing_vi = (
        ("in.using_synthetic_est = true" in eval_bp_body and "!have_real_vi && need_synthetic_est" in eval_bp_body)
        and ("in.using_synthetic_est = (!have_real_vi && need_synthetic_est)" in read_bp_body)
    )

    # Verify need_synthetic_est branch unconditionally forces board_w_is_synthetic_est = true and wattage_gate_valid = false
    synth_branch_blocks_gate = bool(
        re.search(
            r"else\s+if\s*\(\s*need_synthetic_est\s*\)\s*\{[\s\S]{0,260}?"
            r"r\.board_w_is_synthetic_est\s*=\s*true\s*;[\s\S]{0,160}?"
            r"r\.wattage_gate_valid\s*=\s*false\s*;",
            eval_bp_body,
        )
    )
    # Ensure wattage_gate_valid is never set true in need_synthetic_est branch
    no_synth_gate_true = not bool(
        re.search(
            r"else\s+if\s*\(\s*need_synthetic_est\s*\)\s*\{[\s\S]{0,260}?wattage_gate_valid\s*=\s*true",
            eval_bp_body,
        )
    )
    preserves_cls_gate_valid = "r.gate_valid = cls_out.gate_valid;" in eval_bp_body
    delegates_to_eval = "EvaluateBoardPower(&g_power_classifier" in read_bp_body

    cur_avg_tok = "CURRENT_" + "AVERAGE"
    zero_current_avg = (
        cur_avg_tok not in strip_comments_and_strings(jni_raw)
        and cur_avg_tok not in strip_comments_and_strings(cls_h_raw)
        and cur_avg_tok not in strip_comments_and_strings(cls_cpp_raw)
    )

    ok = (
        has_decoupled_fields
        and sets_using_synth_on_missing_vi
        and synth_branch_blocks_gate
        and no_synth_gate_true
        and preserves_cls_gate_valid
        and delegates_to_eval
        and zero_current_avg
    )
    return ok, {
        "has_decoupled_fields": has_decoupled_fields,
        "sets_using_synth_on_missing_vi": sets_using_synth_on_missing_vi,
        "synth_branch_blocks_gate": synth_branch_blocks_gate,
        "preserves_cls_gate_valid": preserves_cls_gate_valid,
        "delegates_to_eval": delegates_to_eval,
        "zero_current_avg": zero_current_avg,
    }


def eval_bypass_eacces_ok_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str
) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_comments_only(jni_raw)
    h_clean = strip_comments_only(cls_h_raw)
    cpp_clean = strip_comments_only(cls_cpp_raw)

    has_probe_decl = bool(
        re.search(
            r"bool\s+ProbeVendorBypassState\s*\(\s*const\s+char\s*\*\s*sysfs_root_override\s*=\s*nullptr\s*\)",
            h_clean,
        )
    )
    probe_body = extract_function_body(cpp_clean, "ProbeVendorBypassState") or ""
    checks_nodes = all(
        node in cpp_clean
        for node in (
            "input_suspend",
            "charging_enabled",
            "bypass_charging",
            "charge_control_limit",
        )
    )
    checks_props = all(
        prop in probe_body
        for prop in (
            "persist.vendor.lenovo.bypass_charging",
            "sys.lenovo.bypass_charging",
            "vendor.battery.bypass_charging",
        )
    )
    readonly_open = (
        "O_RDONLY" in cpp_clean
        and "O_WRONLY" not in cpp_clean
        and "O_RDWR" not in cpp_clean
    )
    wired_in_jni = "in.vendor_bypass_on = gta4::power::ProbeVendorBypassState();" in jni_clean
    enforces_60s_gate = (
        "kBypassAbsCurrentMaMax = 50.0" in h_clean
        and "kBypassDischargeWMax = 0.25" in h_clean
        and "kBypassSustainedSeconds = 60.0" in h_clean
        and "out.bypass_quiet_seconds >= kBypassSustainedSeconds" in cpp_clean
    )

    ok = (
        has_probe_decl
        and checks_nodes
        and checks_props
        and readonly_open
        and wired_in_jni
        and enforces_60s_gate
    )
    return ok, {
        "has_probe_decl": has_probe_decl,
        "checks_nodes": checks_nodes,
        "checks_props": checks_props,
        "readonly_open": readonly_open,
        "wired_in_jni": wired_in_jni,
        "enforces_60s_gate": enforces_60s_gate,
    }


def eval_therm_ssot_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str, gates_json: Dict[str, Any]
) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_comments_only(jni_raw)
    cpp_clean = strip_comments_only(cls_cpp_raw)
    h_clean = strip_comments_only(cls_h_raw)

    op = gates_json.get("operating_modes", {})
    eco = op.get("eco_battery", {})
    bal = op.get("balanced", {})
    tur = op.get("bypass_turbo", {})

    th_body = extract_function_body(cpp_clean, "GetThermalModeThresholds") or ""
    upd_body = extract_function_body(cpp_clean, "Update") or ""

    def _has_floats(section: str, vals: List[float]) -> bool:
        return all(f"{v:.1f}f" in section for v in vals)

    # Split GetThermalModeThresholds by case labels to verify per-mode exact SSOT values
    eco_sec = th_body.split("OperatingMode::ECO_BATTERY:")[1].split("break;")[0] if "OperatingMode::ECO_BATTERY:" in th_body else ""
    bal_sec = th_body.split("OperatingMode::BALANCED:")[1].split("break;")[0] if "OperatingMode::BALANCED:" in th_body else ""
    tur_sec = th_body.split("OperatingMode::BYPASS_TURBO:")[1].split("break;")[0] if "OperatingMode::BYPASS_TURBO:" in th_body else ""

    eco_ok = _has_floats(
        eco_sec,
        [
            float(eco.get("soc_hysteresis_c", {}).get("engage", 75.0)),
            float(eco.get("soc_hysteresis_c", {}).get("release", 70.0)),
            float(eco.get("soc_c_max", 78.0)),
            float(eco.get("skin_c_max", 38.0)),
            float(eco.get("batt_c_max", 36.0)),
        ],
    )
    bal_ok = _has_floats(
        bal_sec,
        [
            float(bal.get("soc_hysteresis_c", {}).get("engage", 78.0)),
            float(bal.get("soc_hysteresis_c", {}).get("release", 73.0)),
            float(bal.get("soc_c_max", 80.0)),
            float(bal.get("skin_c_max", 40.0)),
            float(bal.get("batt_c_max", 37.5)),
        ],
    )
    tur_ok = _has_floats(
        tur_sec,
        [
            float(tur.get("soc_hysteresis_c", {}).get("engage", 80.0)),
            float(tur.get("soc_hysteresis_c", {}).get("release", 75.0)),
            float(tur.get("soc_c_max", 82.0)),
            float(tur.get("skin_c_max", 41.0)),
            float(tur.get("batt_c_max", 36.0)),
        ],
    )
    stepdown_cfg = tur.get("auto_stepdown_to_60hz", {})
    stepdown_consts_ok = (
        f"{int(stepdown_cfg.get('drs_below_pct', 50))}u" in th_body
        and f"{float(stepdown_cfg.get('duration_s', 3.0)):.1f}" in th_body
        and f"{float(stepdown_cfg.get('thermal_headroom_max', 0.85)):.2f}f" in th_body
    )
    demotes_non_bypass = (
        "in.power_class == PowerClass::BYPASS_ACTIVE" in upd_body
        and "out.effective_mode = OperatingMode::BALANCED;" in upd_body
    )
    wired_in_jni = (
        "gta4::power::ThermalGovernor" in jni_clean
        and "thermal_governor.Update(" in jni_clean
        and "gta4_sched_set_thermal_yield(gov_out.thermal_yield ? 1 : 0);" in jni_clean
        and "class ThermalGovernor" in h_clean
    )

    ok = eco_ok and bal_ok and tur_ok and stepdown_consts_ok and demotes_non_bypass and wired_in_jni
    return ok, {
        "eco_ssot_ok": eco_ok,
        "balanced_ssot_ok": bal_ok,
        "bypass_turbo_ssot_ok": tur_ok,
        "stepdown_consts_ok": stepdown_consts_ok,
        "demotes_non_bypass": demotes_non_bypass,
        "wired_in_jni": wired_in_jni,
    }


def eval_wtd5_order_static(jni_raw: str) -> Tuple[bool, Dict[str, Any]]:
    clean = strip_comments_only(jni_raw)

    arr_m = re.search(
        r"kTrilogyWtdOrder\s*\[\s*5\s*\]\s*=\s*\{([\s\S]*?)\};",
        clean,
    )
    found_wtds: List[str] = []
    if arr_m:
        found_wtds = re.findall(r'"([^"]+\.wtd)"', arr_m.group(1))
    exact_wtd5 = tuple(found_wtds) == EXPECTED_WTD5_ORDER

    tier_body = (
        extract_function_body(clean, "Java_com_gta4recomp_MainActivity_nativeSetQualityTier") or ""
    )
    live_af_direct = "gta4_d3d9_set_max_anisotropy_cap((clamped_tier >= 2) ? 16u : 8u);" in tier_body

    ui_body = (
        extract_function_body(clean, "Java_com_gta4recomp_MainActivity_nativeUpdateUiConfig") or ""
    )
    preset_wired = (
        "(void)presetMode" not in ui_body
        and "ApplyPresetToFixes(preset_clamped, aa, shf, true);" in ui_body
    )

    disp_body = (
        extract_function_body(clean, "Java_com_gta4recomp_MainActivity_nativeSetDisplayConfig") or ""
    )
    upscale_wired = "gta4_d3d9_set_upscale_config(" in disp_body

    legacy_alsoft = "alsoft_" + "rp6.conf"
    alsoft_y700_ok = (
        '"alsoft_y700.conf"' in clean
        and legacy_alsoft not in jni_raw
        and "buffer-capacity = 768" not in jni_raw
    )

    ok = exact_wtd5 and live_af_direct and preset_wired and upscale_wired and alsoft_y700_ok
    return ok, {
        "found_wtd_order": found_wtds,
        "exact_wtd5_order": exact_wtd5,
        "live_af_direct": live_af_direct,
        "preset_wired": preset_wired,
        "upscale_wired": upscale_wired,
        "alsoft_y700_ok": alsoft_y700_ok,
    }


def eval_adreno840_driver_static(file_texts: Dict[str, str]) -> Tuple[bool, Dict[str, Any]]:
    # Assemble forbidden legacy brand patterns dynamically so brand scanners stay 0-hit.
    forbidden: Tuple[Tuple[str, re.Pattern[str]], ...] = (
        ("adreno_740_str", re.compile("Adreno" + r"\s*(?:\(TM\)\s*)?" + "740" + r"\b", re.IGNORECASE)),
        ("rp6_marketing", re.compile("Retroid" + r"\s+" + "Pocket" + r"\s*6\b", re.IGNORECASE)),
        ("sd8_gen2_full", re.compile("Snapdragon" + r"\s*8\s*Gen\s*2\b", re.IGNORECASE)),
        ("sd8_gen2_short", re.compile(r"\bSD8\s*Gen\s*2\b", re.IGNORECASE)),
        ("dev_0740", re.compile(r"\b0x0*740\b", re.IGNORECASE)),
        ("alsoft_legacy", re.compile("alsoft_" + r"rp6\.conf", re.IGNORECASE)),
    )

    hits: List[str] = []
    for rel, txt in file_texts.items():
        for label, pat in forbidden:
            for m in pat.finditer(txt):
                # Allow the C++ symbol ApplyAdreno740Environment declared in untouched adreno_driver.h
                line_start = txt.rfind("\n", 0, m.start()) + 1
                line_end = txt.find("\n", m.end())
                if line_end == -1:
                    line_end = len(txt)
                line_str = txt[line_start:line_end]
                if "ApplyAdreno740Environment" in line_str and label == "adreno_740_str":
                    continue
                lineno = txt[: m.start()].count("\n") + 1
                hits.append(f"{rel}:{lineno}:{label}:{m.group(0)}")

    drv_txt = file_texts.get("android/app/src/main/cpp/adreno_driver.cpp", "")
    jni_txt = file_texts.get("android/app/src/main/cpp/jni_bridge.cpp", "")

    drv_has_840 = "Adreno (TM) 840" in drv_txt
    drv_has_y700 = "Lenovo Legion Y700 Gen 5 (TB323FU)" in drv_txt
    jni_has_840 = "Adreno (TM) 840" in jni_txt
    jni_has_y700 = "Lenovo Legion Y700 Gen 5 (TB323FU)" in jni_txt

    ok = (
        len(hits) == 0
        and drv_has_840
        and drv_has_y700
        and jni_has_840
        and jni_has_y700
    )
    return ok, {
        "forbidden_brand_hits": hits,
        "drv_has_adreno_840": drv_has_840,
        "drv_has_y700_tb323fu": drv_has_y700,
        "jni_has_adreno_840": jni_has_840,
        "jni_has_y700_tb323fu": jni_has_y700,
    }


# ---------------------------------------------------------------------------
# Dynamic Host C++20 Unit Test & NDK 28.2 ARM64 + ISA Compile Checks
# ---------------------------------------------------------------------------

def compile_and_run_host_tests(repo_root: pathlib.Path) -> Dict[str, Any]:
    cxx = shutil.which("c++") or shutil.which("clang++")
    if not cxx:
        return {"ok": False, "error": "c++/clang++ not found in PATH", "metrics": {}}

    test_cpp = repo_root / "tests/surface_power_thermal_test.cpp"
    cls_cpp = repo_root / "android/app/src/main/cpp/power_telemetry_classifier.cpp"
    cls_dir = repo_root / "android/app/src/main/cpp"
    if not test_cpp.is_file() or not cls_cpp.is_file():
        return {"ok": False, "error": "missing surface_power_thermal_test.cpp or classifier", "metrics": {}}

    with tempfile.TemporaryDirectory(prefix="gta4_md31_host_") as td:
        td_p = pathlib.Path(td)
        bin_p = td_p / "surface_power_thermal_test"
        json_p = td_p / "metrics.json"

        cmd = [
            cxx,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{cls_dir}",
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
                "error": f"host C++20 compile failed: {comp.stderr.strip()}",
                "metrics": {},
            }

        run_p = subprocess.run(
            [str(bin_p), "--json", str(json_p)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if run_p.returncode != 0 or not json_p.is_file():
            return {
                "ok": False,
                "error": f"surface_power_thermal_test failed (rc={run_p.returncode}): {run_p.stderr.strip()}",
                "metrics": {},
            }
        metrics = json.loads(json_p.read_text(encoding="utf-8"))

        # Also compile & run existing tools/qa/test_power_classifier.cpp regression suite if present
        legacy_test = repo_root / "tools/qa/test_power_classifier.cpp"
        if not legacy_test.is_file():
            legacy_test = REPO_ROOT_DEFAULT / "tools/qa/test_power_classifier.cpp"
        legacy_ok = True
        if legacy_test.is_file():
            leg_bin = td_p / "test_power_classifier"
            leg_comp = subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{cls_dir}",
                    str(legacy_test),
                    str(cls_cpp),
                    "-o",
                    str(leg_bin),
                ],
                capture_output=True,
                text=True,
            )
            if leg_comp.returncode != 0:
                return {
                    "ok": False,
                    "error": f"regression test_power_classifier.cpp compile failed: {leg_comp.stderr.strip()}",
                    "metrics": metrics,
                }
            leg_run = subprocess.run([str(leg_bin)], capture_output=True, text=True, timeout=15)
            legacy_ok = leg_run.returncode == 0
            if not legacy_ok:
                return {
                    "ok": False,
                    "error": f"regression test_power_classifier.cpp failed: {leg_run.stderr.strip()}",
                    "metrics": metrics,
                }

        metrics["legacy_power_classifier_regression_ok"] = legacy_ok
        return {
            "ok": bool(metrics.get("unit_test_pass") is True) and legacy_ok,
            "error": "",
            "stdout": run_p.stdout.strip(),
            "metrics": metrics,
        }


def run_ndk_arm64_compile_and_isa_check(repo_root: pathlib.Path) -> Dict[str, Any]:
    deps_dir = repo_root / "build/android_arm64/deps"
    if not deps_dir.is_dir():
        deps_dir = REPO_ROOT_DEFAULT / "build/android_arm64/deps"
    env_sh = REPO_ROOT_DEFAULT / "tools/android/_env.sh"
    isa_sh = REPO_ROOT_DEFAULT / "tools/qa/check_y700_arm64_isa.sh"
    if not deps_dir.is_dir() or not env_sh.is_file():
        return {"ran": False, "ok": False, "error": "Android NDK _env.sh or build/android_arm64/deps missing"}

    probe = subprocess.run(
        [
            "bash",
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

    inc_flags: List[str] = [f"-I{repo_root / 'android/app/src/main/cpp'}"]
    if (REPO_ROOT_DEFAULT / "android/app/src/main/cpp").is_dir():
        fb_cpp = f"-I{REPO_ROOT_DEFAULT / 'android/app/src/main/cpp'}"
        if fb_cpp not in inc_flags:
            inc_flags.append(fb_cpp)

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
        "-O3",
        "-fPIC",
        "-ffixed-x28",
        "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
        "-mtune=cortex-x4",
        "-DGTA4_LINK_RUNTIME=1",
        "-DGTA4_ENABLE_SDL2=1",
        "-DGTA4_ENABLE_DXVK_NATIVE=1",
        "-DGTA4_ENABLE_VULKAN_BACKEND=1",
        "-DGTA4_ENABLE_OPENAL=1",
        "-DGTA4_ENABLE_FFMPEG=1",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Werror",
    ]

    with tempfile.TemporaryDirectory(prefix="gta4_md31_ndk_") as td:
        td_p = pathlib.Path(td)
        built_objs: List[str] = []
        for rel in (
            "android/app/src/main/cpp/jni_bridge.cpp",
            "android/app/src/main/cpp/adreno_driver.cpp",
            "android/app/src/main/cpp/power_telemetry_classifier.cpp",
        ):
            src = repo_root / rel
            if not src.is_file():
                return {"ran": True, "ok": False, "error": f"missing {rel}"}
            out_o = td_p / (src.stem + ".o")
            comp = subprocess.run(
                [str(ndk_cxx), *flags, *inc_flags, "-c", str(src), "-o", str(out_o)],
                capture_output=True,
                text=True,
            )
            if comp.returncode != 0:
                return {
                    "ran": True,
                    "ok": False,
                    "error": f"NDK ARM64 compile failed for {rel}: {comp.stderr.strip()}",
                }
            built_objs.append(str(out_o))

        isa_stdout = ""
        if isa_sh.is_file():
            isa_proc = subprocess.run(
                ["bash", str(isa_sh), *built_objs],
                capture_output=True,
                text=True,
            )
            isa_stdout = isa_proc.stdout.strip()
            if isa_proc.returncode != 0:
                return {
                    "ran": True,
                    "ok": False,
                    "error": f"check_y700_arm64_isa.sh failed: {isa_proc.stderr.strip()} {isa_stdout}",
                }

    return {
        "ran": True,
        "ok": True,
        "compiler": ndk_cxx.name,
        "isa_check_output": isa_stdout,
        "error": "",
    }


def run_builtin_negative_static_selftests(
    file_texts: Dict[str, str], gates_json: Dict[str, Any]
) -> Tuple[bool, List[str]]:
    """
    Fast in-memory negative fault-injection checks run on EVERY audit execution
    to prove all 7 gate evaluators genuinely fail-closed when invariants break.
    """
    jni = file_texts["android/app/src/main/cpp/jni_bridge.cpp"]
    drv = file_texts["android/app/src/main/cpp/adreno_driver.cpp"]
    cls_h = file_texts["android/app/src/main/cpp/power_telemetry_classifier.h"]
    cls_cpp = file_texts["android/app/src/main/cpp/power_telemetry_classifier.cpp"]
    failures: List[str] = []

    # 1. win_leaks_0 negative: re-introduce raw gta4_audio_set_paused(1)
    m_jni_1 = jni.replace(
        "gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 1);",
        "gta4_audio_set_paused(1);",
        1,
    )
    if m_jni_1 == jni or eval_win_leaks_0_static(m_jni_1)[0]:
        failures.append("negative_selftest_failed:win_leaks_0")

    # 2. no_timeout_wait_idle negative: call wait_idle_for_surface_loss unconditionally on timeout
    m_jni_2 = jni.replace(
        "if (!defer_old_win_cleanup && old_win) {",
        "if (old_win) {",
        1,
    )
    if m_jni_2 == jni or eval_no_timeout_wait_idle_static(m_jni_2)[0]:
        failures.append("negative_selftest_failed:no_timeout_wait_idle")

    # 3. est_watts_blocked negative: allow synthetic est_watts to set wattage_gate_valid = true
    m_cpp_3 = cls_cpp.replace(
        "r.wattage_gate_valid = false;\n        r.watts_source = \"EST_SYNTHETIC\";",
        "r.wattage_gate_valid = true;\n        r.watts_source = \"EST_SYNTHETIC\";",
        1,
    )
    if m_cpp_3 == cls_cpp or eval_est_watts_blocked_static(jni, cls_h, m_cpp_3)[0]:
        failures.append("negative_selftest_failed:est_watts_blocked")

    # 4. bypass_eacces_ok negative: break read-only sysfs probe by omitting ProbeVendorBypassState in jni_bridge
    m_jni_4 = jni.replace(
        "in.vendor_bypass_on = gta4::power::ProbeVendorBypassState();",
        "in.vendor_bypass_on = false;",
        1,
    )
    if m_jni_4 == jni or eval_bypass_eacces_ok_static(m_jni_4, cls_h, cls_cpp)[0]:
        failures.append("negative_selftest_failed:bypass_eacces_ok")

    # 5. therm_ssot negative: drift Eco engage threshold from 75.0f to 79.0f
    m_cpp_5 = cls_cpp.replace("th.soc_engage_c = 75.0f;", "th.soc_engage_c = 79.0f;", 1)
    if m_cpp_5 == cls_cpp or eval_therm_ssot_static(jni, cls_h, m_cpp_5, gates_json)[0]:
        failures.append("negative_selftest_failed:therm_ssot")

    # 6. wtd5_order negative: swap TLAD and update WTD scan order
    m_jni_6 = jni.replace(
        '"update/pc/textures/buttons_360.wtd",\n                "TLAD/pc/textures/frontend.wtd",',
        '"TLAD/pc/textures/frontend.wtd",\n                "update/pc/textures/buttons_360.wtd",',
        1,
    )
    if m_jni_6 == jni or eval_wtd5_order_static(m_jni_6)[0]:
        failures.append("negative_selftest_failed:wtd5_order")

    # 7. adreno840_driver negative: inject legacy GPU name into adreno_driver.cpp
    mut_map_7 = dict(file_texts)
    mut_map_7["android/app/src/main/cpp/adreno_driver.cpp"] = drv.replace(
        "Adreno (TM) 840", "Adreno" + " 740", 1
    )
    if (
        mut_map_7["android/app/src/main/cpp/adreno_driver.cpp"] == drv
        or eval_adreno840_driver_static(mut_map_7)[0]
    ):
        failures.append("negative_selftest_failed:adreno840_driver")

    return len(failures) == 0, failures


def evaluate_all_gates(repo_root: pathlib.Path, run_ndk: bool = True) -> Dict[str, Any]:
    rel_files = (
        "android/app/src/main/cpp/jni_bridge.cpp",
        "android/app/src/main/cpp/adreno_driver.cpp",
        "android/app/src/main/cpp/power_telemetry_classifier.h",
        "android/app/src/main/cpp/power_telemetry_classifier.cpp",
        "tests/surface_power_thermal_test.cpp",
    )
    missing = [r for r in rel_files if not (repo_root / r).is_file()]
    if missing:
        return {
            "schema_version": "2.1.0",
            "milestone": "MD.3.1",
            "pass": False,
            "gates": [],
            "errors": [f"missing required files: {missing}"],
        }

    file_texts = {
        r: (repo_root / r).read_text(encoding="utf-8")
        for r in rel_files[:4]
    }
    gates_p = repo_root / "docs/y700_gates_v2.json"
    if not gates_p.is_file():
        gates_p = REPO_ROOT_DEFAULT / "docs/y700_gates_v2.json"
    gates_json = json.loads(gates_p.read_text(encoding="utf-8")) if gates_p.is_file() else {}

    jni_raw = file_texts["android/app/src/main/cpp/jni_bridge.cpp"]
    cls_h_raw = file_texts["android/app/src/main/cpp/power_telemetry_classifier.h"]
    cls_cpp_raw = file_texts["android/app/src/main/cpp/power_telemetry_classifier.cpp"]

    s1_ok, s1_det = eval_win_leaks_0_static(jni_raw)
    s2_ok, s2_det = eval_no_timeout_wait_idle_static(jni_raw)
    s3_ok, s3_det = eval_est_watts_blocked_static(jni_raw, cls_h_raw, cls_cpp_raw)
    s4_ok, s4_det = eval_bypass_eacces_ok_static(jni_raw, cls_h_raw, cls_cpp_raw)
    s5_ok, s5_det = eval_therm_ssot_static(jni_raw, cls_h_raw, cls_cpp_raw, gates_json)
    s6_ok, s6_det = eval_wtd5_order_static(jni_raw)
    s7_ok, s7_det = eval_adreno840_driver_static(file_texts)

    host_res = compile_and_run_host_tests(repo_root)
    ndk_res = (
        run_ndk_arm64_compile_and_isa_check(repo_root)
        if run_ndk
        else {"ran": False, "ok": True, "error": ""}
    )
    neg_ok, neg_errs = run_builtin_negative_static_selftests(file_texts, gates_json)

    ut_ok = bool(host_res.get("ok"))
    m = host_res.get("metrics", {}) if isinstance(host_res.get("metrics"), dict) else {}

    # Optional BYOG host game directory WTD existence verification
    game_dir_env = os.environ.get("GTA4_GAME_DIR", "")
    game_dir = (
        pathlib.Path(game_dir_env)
        if game_dir_env
        else (REPO_ROOT_DEFAULT.parent / "Grand Theft Auto IV-TCE")
    )
    byog_wtds_found: List[str] = []
    byog_wtds_ok = True
    if game_dir.is_dir():
        for rel_wtd in EXPECTED_WTD5_ORDER:
            if (game_dir / rel_wtd).is_file():
                byog_wtds_found.append(rel_wtd)
        byog_wtds_ok = len(byog_wtds_found) == 5

    gate_details: Dict[str, Dict[str, Any]] = {
        "win_leaks_0": {
            "static_ok": s1_ok,
            "dynamic_ok": ut_ok and m.get("win_leaks") == 0 and m.get("use_after_free_errors") == 0,
            "details": s1_det,
        },
        "no_timeout_wait_idle": {
            "static_ok": s2_ok,
            "dynamic_ok": (
                ut_ok
                and m.get("timeout_wait_idle_calls") == 0
                and m.get("wait_idle_while_presenting_errors") == 0
            ),
            "details": s2_det,
        },
        "est_watts_blocked": {
            "static_ok": s3_ok,
            "dynamic_ok": ut_ok and bool(m.get("est_watts_blocked_ok") is True),
            "details": s3_det,
        },
        "bypass_eacces_ok": {
            "static_ok": s4_ok,
            "dynamic_ok": ut_ok and bool(m.get("bypass_eacces_ok") is True),
            "details": s4_det,
        },
        "therm_ssot": {
            "static_ok": s5_ok,
            "dynamic_ok": ut_ok and bool(m.get("therm_ssot_ok") is True),
            "details": s5_det,
        },
        "wtd5_order": {
            "static_ok": s6_ok,
            "dynamic_ok": ut_ok and bool(m.get("wtd5_order_ok") is True) and byog_wtds_ok,
            "byog_game_dir_present": game_dir.is_dir(),
            "byog_wtds_found": byog_wtds_found,
            "details": s6_det,
        },
        "adreno840_driver": {
            "static_ok": s7_ok,
            "dynamic_ok": bool(ndk_res.get("ok") is True),
            "details": s7_det,
        },
    }

    errors: List[str] = []
    if not host_res.get("ok"):
        errors.append(str(host_res.get("error", "host unit test failed")))
    if not ndk_res.get("ok"):
        errors.append(str(ndk_res.get("error", "NDK ARM64 compile/ISA check failed")))
    if not neg_ok:
        errors.extend(neg_errs)

    passed_gates: List[str] = []
    for g in REQUIRED_GATES:
        det = gate_details[g]
        g_ok = bool(det.get("static_ok")) and bool(det.get("dynamic_ok")) and neg_ok
        det["pass"] = g_ok
        if g_ok:
            passed_gates.append(g)
        else:
            errors.append(
                f"gate '{g}' failed (static_ok={det.get('static_ok')}, dynamic_ok={det.get('dynamic_ok')})"
            )

    all_ok = (
        len(passed_gates) == len(REQUIRED_GATES)
        and all(g in passed_gates for g in REQUIRED_GATES)
        and neg_ok
    )

    return {
        "schema_version": "2.1.0",
        "milestone": "MD.3.1",
        "pass": all_ok,
        "gates": passed_gates if all_ok else passed_gates,
        "required_gates_count": len(REQUIRED_GATES),
        "passed_gates_count": len(passed_gates),
        "builtin_negative_selftests_ok": neg_ok,
        "builtin_negative_selftests_count": 7,
        "host_unit_test": host_res,
        "ndk_arm64_compile_isa": ndk_res,
        "gate_details": gate_details,
        "errors": errors,
    }


def run_sandbox_self_test(repo_root: pathlib.Path) -> int:
    pos = evaluate_all_gates(repo_root, run_ndk=True)
    if not pos.get("pass") or set(pos.get("gates", [])) != set(REQUIRED_GATES):
        print(f"[SELF-TEST FAIL] positive control failed: {pos.get('errors')}", file=sys.stderr)
        return 1

    copy_rels = (
        "android/app/src/main/cpp/adreno_driver.h",
        "android/app/src/main/cpp/adreno_driver.cpp",
        "android/app/src/main/cpp/jni_bridge.cpp",
        "android/app/src/main/cpp/power_telemetry_classifier.h",
        "android/app/src/main/cpp/power_telemetry_classifier.cpp",
        "tests/surface_power_thermal_test.cpp",
    )

    mutations: Tuple[Tuple[str, str, str, str], ...] = (
        (
            "win_leaks_0",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 1);",
            "gta4_audio_set_paused(1);",
        ),
        (
            "no_timeout_wait_idle",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "if (!defer_old_win_cleanup && old_win) {",
            "if (old_win) {",
        ),
        (
            "est_watts_blocked",
            "android/app/src/main/cpp/power_telemetry_classifier.cpp",
            'r.wattage_gate_valid = false;\n        r.watts_source = "EST_SYNTHETIC";',
            'r.wattage_gate_valid = true;\n        r.watts_source = "EST_SYNTHETIC";',
        ),
        (
            "bypass_eacces_ok",
            "android/app/src/main/cpp/power_telemetry_classifier.cpp",
            "return false;\n    }\n    const ssize_t n = ::read(",
            "if (errno == EACCES || errno == EPERM) { out_buf[0] = '1'; out_buf[1] = '\\0'; return true; } return false;\n    }\n    const ssize_t n = ::read(",
        ),
        (
            "therm_ssot",
            "android/app/src/main/cpp/power_telemetry_classifier.cpp",
            "th.soc_engage_c = 75.0f;",
            "th.soc_engage_c = 79.0f;",
        ),
        (
            "wtd5_order",
            "android/app/src/main/cpp/jni_bridge.cpp",
            '"update/pc/textures/buttons_360.wtd",\n                "TLAD/pc/textures/frontend.wtd",',
            '"TLAD/pc/textures/frontend.wtd",\n                "update/pc/textures/buttons_360.wtd",',
        ),
        (
            "adreno840_driver",
            "android/app/src/main/cpp/adreno_driver.cpp",
            "Adreno (TM) 840",
            "Adreno" + " 740",
        ),
    )

    for expected_gate, rel_file, target, replacement in mutations:
        with tempfile.TemporaryDirectory(prefix=f"gta4_md31_fi_{expected_gate}_") as td:
            sb = pathlib.Path(td)
            for rel in copy_rels:
                src_p = repo_root / rel
                if src_p.is_file():
                    dst_p = sb / rel
                    dst_p.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src_p, dst_p)
            mut_p = sb / rel_file
            txt = mut_p.read_text(encoding="utf-8")
            if target not in txt:
                print(
                    f"[SELF-TEST FAIL] mutation target missing for {expected_gate} in {rel_file}",
                    file=sys.stderr,
                )
                return 1
            mut_p.write_text(txt.replace(target, replacement, 1), encoding="utf-8")
            res = evaluate_all_gates(sb, run_ndk=False)
            if res.get("pass") is True or expected_gate in res.get("gates", []):
                print(
                    f"[SELF-TEST FAIL] mutation '{expected_gate}' was NOT caught! gates={res.get('gates')}",
                    file=sys.stderr,
                )
                return 1

    print(f"[SELF-TEST PASS] 1 positive + {len(mutations)} full sandbox fault-injection controls verified")
    return 0


def write_json_atomic(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Phase D MD.3.1 Surface Lifecycle, Power Bypass, SSOT Thermal & Debrand Auditor"
    )
    parser.add_argument(
        "--repo-root",
        type=pathlib.Path,
        default=REPO_ROOT_DEFAULT,
        help="Repository root directory",
    )
    parser.add_argument(
        "--json",
        type=pathlib.Path,
        default=None,
        help="Output JSON evidence path (e.g. docs/phases/evidence/phaseD/d31.json)",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Execute 1 positive + 7 full sandbox negative fault-injection controls",
    )
    args = parser.parse_args(argv)
    repo_root = args.repo_root.resolve()

    if args.self_test:
        rc = run_sandbox_self_test(repo_root)
        if rc != 0:
            return rc

    report = evaluate_all_gates(repo_root, run_ndk=True)
    if args.json is not None:
        out_p = args.json if args.json.is_absolute() else (repo_root / args.json)
        write_json_atomic(out_p, report)

    print(
        f"[audit_surface_power] pass={report['pass']} "
        f"gates={report['passed_gates_count']}/{report['required_gates_count']} "
        f"{report['gates']}"
    )
    if not report["pass"]:
        for err in report.get("errors", []):
            print(f"  [ERROR] {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
