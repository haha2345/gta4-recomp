#!/usr/bin/env python3
"""
tools/qa/audit_power_sop.py

Phase E Milestone ME.3.1 (D-E2, D-E4, D-E5) Zero-Fake-PASS Auditor for:
  1. ln2k   : PowerSopRingRecorder kLineMax 768u -> 2048u, kCap = 4096u (8 MiB > 68m @ 1Hz),
              strict `n > 0 && static_cast<size_t>(n) < ...` truncation rejection, JNI
              BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER + sysfs charge_counter fallback
              (preserving Int.MIN_VALUE sentinel), VK_GOOGLE_display_timing fields (dt_p99_ms,
              dt_p99_9_ms, dt_max_ms, dt_jank_25ms_per_min, dt_jank_18ms_per_min,
              dt_consecutive_missed_vsyncs, display_target_fps, exact_sort 0 @ 1Hz / 1 @ DONE,
              reset on entering steady CAPTURE outside cfg_mtx_).
  2. ma65   : Unified kMaHeuristicMax = 6500 across power_telemetry_classifier.{h,cpp},
              jni_bridge.cpp, and y700_power_sop_capture.sh (zero 25000 remnants, zero
              CURRENT_AVERAGE fallback, zero synthetic est_watts for gates).
  3. coul2  : Dual coulomb counter verification (app-domain charge_uah + pre-unplug/post-replug
              sysfs charge_counter, rejecting delta_charge_uah <= 0, Int.MIN_VALUE, >= 10%
              error, and 6.8W Eco without spike1_contingency_root_cause).
  4. arm2   : PowerSopRingRecorder::Arm(..., bool expect_plugged_bypass = false) supporting
              ARMED_WAITING_UNPLUG (plugged==0 3s settle) & ARMED_PLUGGED_BYPASS
              (plugged!=0 && BYPASS_ACTIVE + unplugged_during_bypass & bypass_lost_during_capture)
              plus env/tag arming without changing JNI signatures.
  5. nowifi : Retired wireless `--mode eco` in y700_power_sop_capture.sh; rejects wireless ADB
              transports and requires physical dual USB-C unplug for Eco/Balanced SOP capture.
  6. skn    : Retires hardcoded 45.2C ceiling; derives per-tier skin thresholds (38/40/41C via
              skin_max - 1.5C / - 0.6C), binds §8.2 3-tier specs (50% 1520x952 / 56% 1702x1066 /
              90Hz 2048^2) + allow-lists GTA4_OPERATING_MODE & GTA4_MAX_AF, and overlays
              post-ThermalGovernor::Update() cutscene 60Hz clamp without latching stepdown_to_60hz.
  7. wdg    : Routine runs clamp GTA4_MAX_RUN_SECS to [15, 600]; ONLY GTA4_FORMAL_L3_SOP=1 +
              armed PowerSopRingRecorder allows up to 2220s AND triggers clean auto-exit on DONE.
  8. sch    : validate_telemetry_schema.py accepts ARMED_PLUGGED_BYPASS, validates Phase E fields,
              and preserves 100% backward compatibility with Phase 0..D validations.

Also cross-compiles jni_bridge.cpp & power_telemetry_classifier.cpp with NDK
aarch64-linux-android35-clang++ -ffixed-x28 +nosve -Werror, runs check_y700_arm64_isa.sh
(SVE=0, MOPS=0, CSSC=0), and verifies zero regressions on audit_surface_power.py,
audit_display_timing.py, and run_l0_ci.sh --phase E.

Pure Python 3 stdlib only. Zero hardcoded PASS.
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
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import audit_display_timing as adt  # noqa: E402
import audit_surface_power as asp  # noqa: E402
import validate_telemetry_schema as vts  # noqa: E402
import validate_y700_power_sop as vps  # noqa: E402

REQUIRED_GATES: Tuple[str, ...] = (
    "ln2k",
    "ma65",
    "coul2",
    "arm2",
    "nowifi",
    "skn",
    "wdg",
    "sch",
)


def strip_cpp_comments(src: str) -> str:
    return asp.strip_comments_only(src)


def strip_cpp_comments_and_strings(src: str) -> str:
    return adt.strip_comments_and_strings(src)


# ---------------------------------------------------------------------------
# Parameterized Static Gate Evaluators (used for real audit + negative self-tests)
# ---------------------------------------------------------------------------

def eval_ln2k_static(jni_raw: str, cls_h_raw: str, cls_cpp_raw: str) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_cpp_comments(jni_raw)
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)

    cap_4096 = bool(re.search(r"kPowerSopRingCap\s*=\s*4096u", h_clean)) and (
        "kCap = gta4::power::kPowerSopRingCap" in jni_clean or bool(re.search(r"kCap\s*=\s*4096u", jni_clean))
    )
    line_2048 = bool(re.search(r"kPowerSopLineMax\s*=\s*2048u", h_clean)) and (
        "kLineMax = gta4::power::kPowerSopLineMax" in jni_clean or bool(re.search(r"kLineMax\s*=\s*2048u", jni_clean))
    )
    no_old_768 = (
        not bool(re.search(r"kLineMax\s*=\s*768u", jni_clean))
        and not bool(re.search(r"kPowerSopLineMax\s*=\s*768u", h_clean))
    )
    strict_snprintf_guard = (
        bool(re.search(r"n\s*>\s*0\s*&&\s*static_cast<size_t>\s*\(\s*n\s*\)\s*<\s*out_cap", cpp_clean))
        and bool(re.search(r"n\s*>\s*0\s*&&\s*static_cast<size_t>\s*\(\s*n\s*\)\s*<\s*kLineMax", jni_clean))
        and "std::min<size_t>(static_cast<size_t>(n), kLineMax - 1u)" not in jni_clean
    )
    has_jni_charge_counter = (
        '"BATTERY_PROPERTY_CHARGE_COUNTER"' in jni_clean
        and '"getIntProperty"' in jni_clean
        and '"/sys/class/power_supply/battery/charge_counter"' in jni_clean
        and "kChargeCounterInvalidSentinel = -2147483648LL" in h_clean
    )
    has_dt_fields_and_reset = (
        "gta4_vk_adreno_reset_display_timing_stats" in jni_clean
        and "gta4_vk_adreno_get_display_timing_snapshot" in jni_clean
        and "step.entered_done ? 1 : 0" in jni_clean
        and all(
            tok in cpp_clean
            for tok in (
                '\\"charge_uah\\":%lld',
                '\\"dt_p99_ms\\":%.3f',
                '\\"dt_p99_9_ms\\":%.3f',
                '\\"dt_max_ms\\":%.3f',
                '\\"dt_jank_25ms_per_min\\":%.3f',
                '\\"dt_jank_18ms_per_min\\":%.3f',
                '\\"dt_consecutive_missed_vsyncs\\":%llu',
                '\\"display_target_fps\\":%u',
                '\\"unplugged_during_bypass\\":%u',
                '\\"bypass_lost_during_capture\\":%u',
            )
        )
    )

    ok = (
        cap_4096
        and line_2048
        and no_old_768
        and strict_snprintf_guard
        and has_jni_charge_counter
        and has_dt_fields_and_reset
    )
    return ok, {
        "cap_4096_8mib": cap_4096,
        "line_max_2048": line_2048,
        "no_legacy_768_line_max": no_old_768,
        "strict_snprintf_overflow_guard": strict_snprintf_guard,
        "has_jni_and_sysfs_charge_counter_with_sentinel": has_jni_charge_counter,
        "has_display_timing_fields_exact_sort_and_reset": has_dt_fields_and_reset,
    }


def eval_ma65_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str, capture_sh_raw: str
) -> Tuple[bool, Dict[str, Any]]:
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)
    jni_clean = strip_cpp_comments(jni_raw)

    h_6500 = bool(re.search(r"kMaHeuristicMax\s*=\s*6500\b", h_clean))
    cpp_uses_6500 = "kMaHeuristicMax" in cpp_clean and "25000" not in cpp_clean
    jni_no_25000 = "25000" not in strip_cpp_comments_and_strings(jni_raw) and (
        "kMaHeuristicMax" in jni_clean
    )
    sh_6500 = (
        "MA_HEURISTIC_MAX=6500" in capture_sh_raw
        and "25000" not in capture_sh_raw
    )
    cur_avg_tok = "CURRENT_" + "AVERAGE"
    zero_cur_avg = (
        cur_avg_tok not in strip_cpp_comments_and_strings(jni_raw)
        and cur_avg_tok not in strip_cpp_comments_and_strings(cls_h_raw)
        and cur_avg_tok not in strip_cpp_comments_and_strings(cls_cpp_raw)
        and cur_avg_tok not in "\n".join(
            ln for ln in capture_sh_raw.splitlines() if not ln.lstrip().startswith("#")
        )
    )

    ok = h_6500 and cpp_uses_6500 and jni_no_25000 and sh_6500 and zero_cur_avg
    return ok, {
        "classifier_h_6500": h_6500,
        "classifier_cpp_uses_kMaHeuristicMax": cpp_uses_6500,
        "jni_uses_kMaHeuristicMax_no_25000": jni_no_25000,
        "capture_sh_6500_no_25000": sh_6500,
        "zero_current_average": zero_cur_avg,
    }


def eval_coul2_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str, capture_sh_raw: str, val_sop_raw: str
) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_cpp_comments(jni_raw)
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)

    cpp_coulomb_ok = (
        "EvaluateCoulombDischargeWindow" in h_clean
        and "0.0036" in cpp_clean
        and "kCoulombDeltaPctMax = 10.0" in h_clean
        and "ReadBatteryChargeCounterUah()" in jni_clean
    )
    sh_dual_sample_ok = (
        "/sys/class/power_supply/battery/charge_counter" in capture_sh_raw
        and "CHARGE_BEFORE_UAH" in capture_sh_raw
        and "CHARGE_AFTER_UAH" in capture_sh_raw
        and "sysfs_charge_before_uah" in capture_sh_raw
        and "sysfs_charge_after_uah" in capture_sh_raw
    )
    validator_coulomb_ok = (
        "COULOMB_DELTA_PCT_MAX = 10.0" in val_sop_raw
        and "INT32_MIN_SENTINEL = -2147483648" in val_sop_raw
        and "spike1_contingency_root_cause" in val_sop_raw
        and "eco_wattage_gate_pass" in val_sop_raw
    )
    ok = cpp_coulomb_ok and sh_dual_sample_ok and validator_coulomb_ok
    return ok, {
        "cpp_coulomb_helper_and_jni_wired": cpp_coulomb_ok,
        "capture_sh_samples_before_unplug_and_after_replug": sh_dual_sample_ok,
        "validator_enforces_dual_coulomb_and_contingency": validator_coulomb_ok,
    }


def eval_arm2_static(jni_raw: str, cls_h_raw: str, cls_cpp_raw: str) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_cpp_comments(jni_raw)
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)

    has_arm_overload = bool(
        re.search(r"bool\s+expect_plugged_bypass\s*=\s*false", jni_clean)
    ) and bool(re.search(r"bool\s+expect_plugged_bypass\s*=\s*false", h_clean))
    has_armed_plugged_state = (
        "ARMED_PLUGGED_BYPASS" in h_clean
        and 'case SopPhase::ARMED_PLUGGED_BYPASS: return "ARMED_PLUGGED_BYPASS";' in cpp_clean
        and "plugged != 0 && power_class == PowerClass::BYPASS_ACTIVE" in cpp_clean
    )
    tracks_bypass_drops = (
        "unplugged_during_bypass_" in cpp_clean
        and "bypass_lost_during_capture_" in cpp_clean
        and '"unplugged_during_bypass"' in cpp_clean
        and '"bypass_lost_during_capture"' in cpp_clean
    )
    preserves_jni_sig = bool(
        re.search(
            r"Java_com_gta4recomp_MainActivity_nativeConfigurePowerSop\s*\(\s*JNIEnv\s*\*\s*\w+\s*,\s*jobject\s+\w+\s*,\s*jstring\s+\w+\s*,\s*jint\s+\w+\s*,\s*jint\s+\w+\s*,\s*jstring\s+\w+\s*\)",
            jni_clean,
        )
    )
    has_env_arm_support = (
        '"GTA4_POWER_SOP_EXPECT_BYPASS"' in jni_clean
        and "ResolveExpectPluggedBypassForSop" in jni_clean
        and "SyncConfigFromEnvIfWaiting" in jni_clean
    )

    ok = (
        has_arm_overload
        and has_armed_plugged_state
        and tracks_bypass_drops
        and preserves_jni_sig
        and has_env_arm_support
    )
    return ok, {
        "has_arm_expect_plugged_bypass_param": has_arm_overload,
        "has_armed_plugged_bypass_state": has_armed_plugged_state,
        "tracks_unplugged_and_bypass_lost": tracks_bypass_drops,
        "preserves_nativeConfigurePowerSop_jni_signature": preserves_jni_sig,
        "supports_env_and_mode_arming": has_env_arm_support,
    }


def eval_nowifi_static(capture_sh_raw: str) -> Tuple[bool, Dict[str, Any]]:
    non_comment_lines = [
        ln for ln in capture_sh_raw.splitlines() if not ln.lstrip().startswith("#")
    ]
    active_sh = "\n".join(non_comment_lines)

    no_legacy_wifi_eco_loop = (
        "via Wi-Fi ADB shell domain" not in capture_sh_raw
        and 'devs = ["plugged_during_" + phase.lower()]' not in active_sh
    )
    rejects_mode_eco = bool(
        re.search(r'\$MODE"\s*==\s*"eco"', active_sh)
    ) and "exit 2" in active_sh
    rejects_wireless_serial = "*:*)" in active_sh and "*_adb-tls*)" in active_sh
    uses_env_adb_only = (
        'source "$ENV_SH"' in active_sh
        and not bool(re.search(r"(?<![A-Za-z0-9_$\"/])adb\s+", active_sh))
        and "dumpsys battery unplug" not in active_sh
    )

    ok = no_legacy_wifi_eco_loop and rejects_mode_eco and rejects_wireless_serial and uses_env_adb_only
    return ok, {
        "legacy_wifi_eco_loop_removed": no_legacy_wifi_eco_loop,
        "rejects_mode_eco_cli": rejects_mode_eco,
        "rejects_wireless_adb_serial": rejects_wireless_serial,
        "uses_env_adb_and_no_dumpsys_unplug": uses_env_adb_only,
    }


def eval_skn_static(
    jni_raw: str, cls_h_raw: str, cls_cpp_raw: str, gates_json: Dict[str, Any]
) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_cpp_comments(jni_raw)
    jni_nostr = strip_cpp_comments_and_strings(jni_raw)
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)

    no_45_2 = (
        "45.2" not in jni_nostr
        and "45.2" not in strip_cpp_comments_and_strings(cls_h_raw)
        and "45.2" not in strip_cpp_comments_and_strings(cls_cpp_raw)
    )

    op = gates_json["operating_modes"]
    ceil_fn = asp.extract_function_body(cpp_clean, "GetSkinThermalCeiling") or ""
    per_tier_skin_math_ok = (
        f"{float(op['eco_battery']['skin_c_max']):.1f}f" in ceil_fn
        and f"{float(op['balanced']['skin_c_max']):.1f}f" in ceil_fn
        and f"{float(op['bypass_turbo']['skin_c_max']):.1f}f" in ceil_fn
        and "skin_max_c - 1.5f" in ceil_fn
        and "skin_max_c - 0.6f" in ceil_fn
        and "skin_ceiling_guard.Update(gov_out.effective_mode, skin_c);" in jni_clean
    )

    # D-E2 BUG-E3: post-ThermalGovernor::Update() cutscene overlay without latching stepdown_to_60hz
    upd_idx = jni_nostr.find("thermal_governor.Update(")
    cut_idx = jni_nostr.find("gta4_fixes_is_cutscene_active()", upd_idx if upd_idx >= 0 else 0)
    post_gov_cutscene_ok = (
        upd_idx >= 0
        and cut_idx > upd_idx
        and bool(
            re.search(
                r"is_load\s*\?\s*30u\s*:\s*\(\s*is_cutscene\s*\?\s*std::min\s*\(\s*\w+\s*,\s*60u\s*\)\s*:\s*\w+\s*\)",
                jni_nostr[upd_idx : upd_idx + 2500],
            )
        )
        and "gov_out.stepdown_to_60hz =" not in jni_nostr
    )

    # §8.2 3-tier binding & allow-list in jni_bridge.cpp
    allowlist_fn = asp.extract_function_body(jni_clean, "ApplyAllowListedDxvkEnvLocked") or ""
    allowlist_ok = (
        '"GTA4_OPERATING_MODE"' in allowlist_fn
        and '"GTA4_MAX_AF"' in allowlist_fn
        and '"GTA4_FORMAL_L3_SOP"' in allowlist_fn
        and '"GTA4_POWER_SOP_EXPECT_BYPASS"' in allowlist_fn
    )
    tier_spec_fn = asp.extract_function_body(cpp_clean, "GetTierOperatingSpec") or ""
    start_fn = asp.extract_function_body(jni_clean, "Java_com_gta4recomp_MainActivity_nativeStartGame") or ""
    tier_binding_ok = (
        "1520u" in tier_spec_fn
        and "952u" in tier_spec_fn
        and "1702u" in tier_spec_fn
        and "1066u" in tier_spec_fn
        and "2048u" in tier_spec_fn
        and '"Heap[2]+FDM"' in tier_spec_fn
        and '"Type[9]+FDM"' in tier_spec_fn
        and "1702u" in start_fn
        and "1066u" in start_fn
        and "1920u" not in start_fn
        and "1200u" not in start_fn
    )

    ok = (
        no_45_2
        and per_tier_skin_math_ok
        and post_gov_cutscene_ok
        and allowlist_ok
        and tier_binding_ok
        and "struct SkinCeilingGuardState" in h_clean
    )
    return ok, {
        "retired_hardcoded_45_2c": no_45_2,
        "per_tier_38_40_41_minus_1p5_0p6_wired": per_tier_skin_math_ok,
        "post_governor_cutscene_overlay_no_latch": post_gov_cutscene_ok,
        "allowlisted_operating_mode_and_max_af": allowlist_ok,
        "tier_8_2_binding_50_1520_56_1702_no_stale_1920": tier_binding_ok,
    }


def eval_wdg_static(jni_raw: str, cls_h_raw: str, cls_cpp_raw: str) -> Tuple[bool, Dict[str, Any]]:
    jni_clean = strip_cpp_comments(jni_raw)
    h_clean = strip_cpp_comments(cls_h_raw)
    cpp_clean = strip_cpp_comments(cls_cpp_raw)

    consts_ok = (
        bool(re.search(r"kWatchdogMinRunSecs\s*=\s*15\b", h_clean))
        and bool(re.search(r"kWatchdogRoutineMaxRunSecs\s*=\s*600\b", h_clean))
        and bool(re.search(r"kWatchdogFormalL3MaxRunSecs\s*=\s*2220\b", h_clean))
    )
    clamp_fn = asp.extract_function_body(cpp_clean, "ClampWatchdogMaxRunSecs") or ""
    requires_both_l3_and_armed = (
        "formal_l3_sop_env && power_sop_armed" in clamp_fn
        and "std::clamp(requested_secs, kWatchdogMinRunSecs, upper_cap)" in clamp_fn
    )
    wired_in_start = (
        'IsTruthyEnvFlag("GTA4_FORMAL_L3_SOP")' in jni_clean
        and "g_power_sop_recorder.IsArmedOrActive()" in jni_clean
        and "ClampWatchdogMaxRunSecs(" in jni_clean
    )
    auto_exits_on_done = (
        "ShouldTriggerFormalL3AutoExitOnDone(formal_l3_sop_env, sop_transitioned_to_done)" in jni_clean
        and 'FlushPgoProfileAtomic("power_sop_done")' in jni_clean
    )

    ok = consts_ok and requires_both_l3_and_armed and wired_in_start and auto_exits_on_done
    return ok, {
        "constants_15_600_2220": consts_ok,
        "requires_both_formal_l3_and_sop_armed": requires_both_l3_and_armed,
        "wired_in_nativeStartGame": wired_in_start,
        "auto_exits_cleanly_on_done": auto_exits_on_done,
    }


def eval_sch_static(schema_py_raw: str) -> Tuple[bool, Dict[str, Any]]:
    phases_m = re.search(r"ALLOWED_SOP_PHASES\s*=\s*\{([\s\S]*?)\}", schema_py_raw)
    phases_body = phases_m.group(1) if phases_m else ""
    req_e_m = re.search(r"PHASE_E_REQUIRED_FIELDS\s*=\s*\(([\s\S]*?)\)", schema_py_raw)
    req_e_body = req_e_m.group(1) if req_e_m else ""

    has_armed_plugged = '"ARMED_PLUGGED_BYPASS"' in phases_body
    has_phase_e_fields = all(
        f'"{fld}"' in req_e_body
        for fld in (
            "charge_uah",
            "dt_p99_ms",
            "dt_p99_9_ms",
            "dt_max_ms",
            "dt_jank_25ms_per_min",
            "dt_jank_18ms_per_min",
            "dt_consecutive_missed_vsyncs",
            "display_target_fps",
            "unplugged_during_bypass",
            "bypass_lost_during_capture",
        )
    )
    checks_int_min = "-2147483648" in schema_py_raw
    ok = has_armed_plugged and has_phase_e_fields and checks_int_min
    return ok, {
        "accepts_armed_plugged_bypass": has_armed_plugged,
        "validates_all_phase_e_fields": has_phase_e_fields,
        "rejects_int_min_charge_uah": checks_int_min,
    }


# ---------------------------------------------------------------------------
# Built-In Negative Static Self-Tests (all 8 gates fail-closed under mutation)
# ---------------------------------------------------------------------------

def run_builtin_negative_static_selftests(
    jni_raw: str,
    cls_h_raw: str,
    cls_cpp_raw: str,
    capture_sh_raw: str,
    val_sop_raw: str,
    schema_py_raw: str,
    gates_json: Dict[str, Any],
) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    # 1. ln2k fault: revert kPowerSopLineMax from 2048u -> 768u
    m_h1 = cls_h_raw.replace("kPowerSopLineMax = 2048u;", "kPowerSopLineMax = 768u;", 1)
    ok1, _ = eval_ln2k_static(jni_raw, m_h1, cls_cpp_raw)
    cases.append({"gate": "ln2k", "fault": "revert_line_max_768u", "caught": (m_h1 != cls_h_raw) and (not ok1)})

    # 2. ma65 fault: drift MA_HEURISTIC_MAX back to 25000 in capture script
    m_sh2 = capture_sh_raw.replace("MA_HEURISTIC_MAX=6500", "MA_HEURISTIC_MAX=25000", 1)
    ok2, _ = eval_ma65_static(jni_raw, cls_h_raw, cls_cpp_raw, m_sh2)
    cases.append({"gate": "ma65", "fault": "capture_sh_ma_heuristic_25000", "caught": (m_sh2 != capture_sh_raw) and (not ok2)})

    # 3. coul2 fault: drop spike1_contingency_root_cause check from validator
    m_vs3 = val_sop_raw.replace("spike1_contingency_root_cause", "ignored_contingency_field")
    ok3, _ = eval_coul2_static(jni_raw, cls_h_raw, cls_cpp_raw, capture_sh_raw, m_vs3)
    cases.append({"gate": "coul2", "fault": "missing_contingency_root_cause_gate", "caught": (m_vs3 != val_sop_raw) and (not ok3)})

    # 4. arm2 fault: break ARMED_PLUGGED_BYPASS BYPASS_ACTIVE requirement
    m_cpp4 = cls_cpp_raw.replace(
        "plugged != 0 && power_class == PowerClass::BYPASS_ACTIVE",
        "plugged != 0",
        1,
    )
    ok4, _ = eval_arm2_static(jni_raw, cls_h_raw, m_cpp4)
    cases.append({"gate": "arm2", "fault": "armed_plugged_without_bypass_active", "caught": (m_cpp4 != cls_cpp_raw) and (not ok4)})

    # 5. nowifi fault: allow --mode eco or dumpsys battery unplug in capture script
    m_sh5 = capture_sh_raw + "\nadb shell dumpsys battery unplug\n"
    ok5, _ = eval_nowifi_static(m_sh5)
    cases.append({"gate": "nowifi", "fault": "bare_adb_dumpsys_battery_unplug", "caught": not ok5})

    # 6. skn fault: re-introduce hardcoded 45.2f skin ceiling in jni_bridge.cpp
    m_jni6 = jni_raw.replace("skin_ceil.severe_stepdown_c", "45.2f", 1)
    ok6, _ = eval_skn_static(m_jni6, cls_h_raw, cls_cpp_raw, gates_json)
    cases.append({"gate": "skn", "fault": "reintroduce_hardcoded_45_2c", "caught": (m_jni6 != jni_raw) and (not ok6)})

    # 7. wdg fault: allow 2220s without requiring power_sop_armed
    m_cpp7 = cls_cpp_raw.replace(
        "formal_l3_sop_env && power_sop_armed",
        "formal_l3_sop_env || power_sop_armed",
        1,
    )
    ok7, _ = eval_wdg_static(jni_raw, cls_h_raw, m_cpp7)
    cases.append({"gate": "wdg", "fault": "allow_2220s_without_both_l3_and_armed", "caught": (m_cpp7 != cls_cpp_raw) and (not ok7)})

    # 8. sch fault: drop ARMED_PLUGGED_BYPASS from schema validator
    m_sch8 = schema_py_raw.replace('"ARMED_PLUGGED_BYPASS",', "", 1)
    ok8, _ = eval_sch_static(m_sch8)
    cases.append({"gate": "sch", "fault": "missing_armed_plugged_bypass_schema", "caught": (m_sch8 != schema_py_raw) and (not ok8)})

    return all(c["caught"] for c in cases), cases


# ---------------------------------------------------------------------------
# Dynamic Host C++17 Unit Tests, Validator Fault Injections & CLI Checks
# ---------------------------------------------------------------------------

def compile_and_run_host_power_sop_test(repo_root: pathlib.Path) -> Dict[str, Any]:
    cxx = shutil.which("clang++") or shutil.which("c++")
    if not cxx:
        return {"ok": False, "error": "clang++/c++ not found in PATH", "metrics": {}}

    test_cpp = repo_root / "tests" / "power_sop_test.cpp"
    cls_cpp = repo_root / "android" / "app" / "src" / "main" / "cpp" / "power_telemetry_classifier.cpp"
    if not test_cpp.is_file() or not cls_cpp.is_file():
        return {"ok": False, "error": "missing tests/power_sop_test.cpp or power_telemetry_classifier.cpp", "metrics": {}}

    inc_dirs = [
        f"-I{repo_root / 'android' / 'app' / 'src' / 'main' / 'cpp'}",
        f"-I{repo_root / 'runtime' / 'd3d9_bridge'}",
        f"-I{REPO_ROOT_DEFAULT / 'runtime' / 'd3d9_bridge'}",
    ]
    with tempfile.TemporaryDirectory(prefix="gta4_me31_host_") as td:
        td_p = pathlib.Path(td)
        bin_p = td_p / "power_sop_test"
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
            "-o",
            str(bin_p),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            return {
                "ok": False,
                "error": f"power_sop_test.cpp C++17 compile failed: {comp.stderr.strip()}",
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
                "error": f"power_sop_test failed (rc={run_p.returncode}): {(run_p.stderr or run_p.stdout).strip()}",
                "metrics": {},
            }
        metrics = json.loads(json_p.read_text(encoding="utf-8"))
        return {
            "ok": bool(metrics.get("unit_test_pass") is True),
            "compiler": f"{pathlib.Path(cxx).name} -std=c++17",
            "stdout": run_p.stdout.strip(),
            "metrics": metrics,
            "error": "",
        }


def run_dynamic_validator_and_capture_checks(
    repo_root: pathlib.Path, gates_json: Dict[str, Any]
) -> Dict[str, Any]:
    capture_sh = repo_root / "tools" / "android" / "y700_power_sop_capture.sh"
    gates_p = repo_root / "docs" / "y700_gates_v2.json"
    if not gates_p.is_file():
        gates_p = REPO_ROOT_DEFAULT / "docs" / "y700_gates_v2.json"

    # 1. Run validate_y700_power_sop.py built-in positive + negative fault-injection suite
    sop_st_ok, sop_st_det = vps.run_self_test(gates_json)

    # 2. Run validate_telemetry_schema.py --self-test into an isolated temp JSON (never touch sealed phase0 evidence!)
    with tempfile.TemporaryDirectory(prefix="gta4_me31_schema_") as td:
        td_p = pathlib.Path(td)
        st_out = td_p / "schema_selftest.json"
        schema_rc = vts.run_self_test(gates_json, st_out)
        schema_st_ok = (schema_rc == 0) and st_out.is_file() and bool(
            json.loads(st_out.read_text(encoding="utf-8")).get("pass") is True
        )

        # Also test validate_telemetry_schema.py on Phase E bypass_turbo & bypass_prearm_check JSONL files
        tur_rows = vps._make_synthetic_turbo_capture(12)
        tur_p = td_p / "turbo.jsonl"
        tur_p.write_text("".join(json.dumps(r) + "\n" for r in tur_rows), encoding="utf-8")
        tur_sch_ok, _ = vts.validate_jsonl_file(tur_p, "bypass_turbo", gates_json, require_phase_e_fields=True)

        prearm_bp_row = dict(tur_rows[0], sop_phase="ARMED_PLUGGED_BYPASS")
        prearm_p = td_p / "prearm_bp.jsonl"
        prearm_p.write_text(json.dumps(prearm_bp_row) + "\n", encoding="utf-8")
        prearm_sch_ok, _ = vts.validate_jsonl_file(prearm_p, "bypass_prearm_check", gates_json, require_phase_e_fields=True)

        # 3. Test y700_power_sop_capture.sh CLI positive (--dry-run) and negative (--mode eco & wireless ANDROID_SERIAL)
        dry_p = subprocess.run(
            ["/bin/bash", str(capture_sh), "--dry-run", "--gates", str(gates_p)],
            capture_output=True,
            text=True,
        )
        dry_ok = (dry_p.returncode == 0) and ("ma_heuristic_max=6500" in dry_p.stdout)

        wifi_mode_p = subprocess.run(
            ["/bin/bash", str(capture_sh), "--mode", "eco", "--out", str(td_p / "wifi.jsonl"), "--gates", str(gates_p)],
            capture_output=True,
            text=True,
        )
        wifi_mode_rejected = wifi_mode_p.returncode != 0

        wifi_env = dict(os.environ, ANDROID_SERIAL="192.168.50.12:5555")
        wifi_serial_p = subprocess.run(
            [
                "/bin/bash",
                str(capture_sh),
                "--mode",
                "unplug_sop",
                "--out",
                str(td_p / "wifi_serial.jsonl"),
                "--gates",
                str(gates_p),
            ],
            capture_output=True,
            text=True,
            env=wifi_env,
        )
        wifi_serial_rejected = wifi_serial_p.returncode != 0

    all_ok = (
        sop_st_ok
        and schema_st_ok
        and tur_sch_ok
        and prearm_sch_ok
        and dry_ok
        and wifi_mode_rejected
        and wifi_serial_rejected
    )
    return {
        "ok": all_ok,
        "validate_y700_power_sop_selftest": sop_st_det,
        "validate_telemetry_schema_selftest_ok": schema_st_ok,
        "schema_bypass_turbo_ok": tur_sch_ok,
        "schema_armed_plugged_bypass_ok": prearm_sch_ok,
        "capture_dry_run_ma6500_ok": dry_ok,
        "capture_wireless_mode_eco_rejected": wifi_mode_rejected,
        "capture_wireless_adb_serial_rejected": wifi_serial_rejected,
    }


def run_regression_guards(repo_root: pathlib.Path) -> Dict[str, Any]:
    """
    Verify zero regressions on:
      1. MD.3.1 tools/qa/audit_surface_power.py (includes NDK ARM64 -ffixed-x28 +nosve -Werror
         compile + check_y700_arm64_isa.sh on jni_bridge.cpp & power_telemetry_classifier.cpp!)
      2. ME.1.2 tools/qa/audit_display_timing.py (includes leaf_lk lock-order check on jni_bridge.cpp!)
      3. L0-Mac bash tools/qa/run_l0_ci.sh --phase E (verifies 0 Bash 4+, 0 Linux-ism, 0 hardcoded PASS!)
    """
    md31_rep = asp.evaluate_all_gates(repo_root, run_ndk=True)
    md31_ok = bool(md31_rep.get("pass") is True)
    ndk_rep = md31_rep.get("ndk_arm64_compile_isa", {})

    me12_rep = adt.run_audit(repo_root, run_ndk_check=False)
    me12_ok = bool(me12_rep.get("pass") is True)

    l0_sh = repo_root / "tools" / "qa" / "run_l0_ci.sh"
    l0_ok = True
    l0_stdout = ""
    if l0_sh.is_file():
        with tempfile.TemporaryDirectory(prefix="gta4_me31_l0_") as td:
            l0_json = pathlib.Path(td) / "l0.json"
            l0_p = subprocess.run(
                ["/bin/bash", str(l0_sh), "--repo-root", str(repo_root), "--phase", "E", "--json", str(l0_json)],
                capture_output=True,
                text=True,
            )
            l0_stdout = (l0_p.stdout or l0_p.stderr).strip()
            l0_ok = (l0_p.returncode == 0) and l0_json.is_file() and bool(
                json.loads(l0_json.read_text(encoding="utf-8")).get("pass") is True
            )

    return {
        "ok": md31_ok and me12_ok and l0_ok and bool(ndk_rep.get("ok") is True),
        "md31_surface_power_pass": md31_ok,
        "md31_gates": md31_rep.get("gates", []),
        "ndk_arm64_compile_isa": ndk_rep,
        "me12_display_timing_leaf_lock_pass": me12_ok,
        "me12_gates": me12_rep.get("gates", []),
        "l0_ci_phase_e_pass": l0_ok,
        "l0_ci_output": l0_stdout,
        "md31_errors": md31_rep.get("errors", []),
    }


def evaluate_all_gates(repo_root: pathlib.Path, run_regressions: bool = True) -> Dict[str, Any]:
    req_files = (
        "android/app/src/main/cpp/jni_bridge.cpp",
        "android/app/src/main/cpp/power_telemetry_classifier.h",
        "android/app/src/main/cpp/power_telemetry_classifier.cpp",
        "tools/android/y700_power_sop_capture.sh",
        "tools/qa/validate_y700_power_sop.py",
        "tools/qa/validate_telemetry_schema.py",
        "tests/power_sop_test.cpp",
    )
    missing = [r for r in req_files if not (repo_root / r).is_file()]
    if missing:
        return {
            "schema_version": "2.1.0",
            "milestone": "ME.3.1",
            "decisions": ["D-E2", "D-E4", "D-E5"],
            "pass": False,
            "gates": [],
            "errors": [f"missing required files: {missing}"],
        }

    jni_raw = (repo_root / "android/app/src/main/cpp/jni_bridge.cpp").read_text(encoding="utf-8")
    cls_h_raw = (repo_root / "android/app/src/main/cpp/power_telemetry_classifier.h").read_text(encoding="utf-8")
    cls_cpp_raw = (repo_root / "android/app/src/main/cpp/power_telemetry_classifier.cpp").read_text(encoding="utf-8")
    capture_sh_raw = (repo_root / "tools/android/y700_power_sop_capture.sh").read_text(encoding="utf-8")
    val_sop_raw = (repo_root / "tools/qa/validate_y700_power_sop.py").read_text(encoding="utf-8")
    schema_py_raw = (repo_root / "tools/qa/validate_telemetry_schema.py").read_text(encoding="utf-8")

    gates_p = repo_root / "docs/y700_gates_v2.json"
    if not gates_p.is_file():
        gates_p = REPO_ROOT_DEFAULT / "docs/y700_gates_v2.json"
    gates_json = vts.load_gates(gates_p)

    s_ln2k, d_ln2k = eval_ln2k_static(jni_raw, cls_h_raw, cls_cpp_raw)
    s_ma65, d_ma65 = eval_ma65_static(jni_raw, cls_h_raw, cls_cpp_raw, capture_sh_raw)
    s_coul2, d_coul2 = eval_coul2_static(jni_raw, cls_h_raw, cls_cpp_raw, capture_sh_raw, val_sop_raw)
    s_arm2, d_arm2 = eval_arm2_static(jni_raw, cls_h_raw, cls_cpp_raw)
    s_nowifi, d_nowifi = eval_nowifi_static(capture_sh_raw)
    s_skn, d_skn = eval_skn_static(jni_raw, cls_h_raw, cls_cpp_raw, gates_json)
    s_wdg, d_wdg = eval_wdg_static(jni_raw, cls_h_raw, cls_cpp_raw)
    s_sch, d_sch = eval_sch_static(schema_py_raw)

    neg_ok, neg_cases = run_builtin_negative_static_selftests(
        jni_raw, cls_h_raw, cls_cpp_raw, capture_sh_raw, val_sop_raw, schema_py_raw, gates_json
    )
    host_ut = compile_and_run_host_power_sop_test(repo_root)
    ut_m = host_ut.get("metrics", {}) if isinstance(host_ut.get("metrics"), dict) else {}
    dyn_val = run_dynamic_validator_and_capture_checks(repo_root, gates_json)
    reg_res = (
        run_regression_guards(repo_root)
        if run_regressions
        else {"ok": True, "ndk_arm64_compile_isa": {"ok": True}}
    )

    ut_ok = bool(host_ut.get("ok") is True)
    val_ok = bool(dyn_val.get("ok") is True)
    reg_ok = bool(reg_res.get("ok") is True)

    gate_details: Dict[str, Dict[str, Any]] = {
        "ln2k": {
            "static_ok": s_ln2k,
            "dynamic_ok": ut_ok and bool(ut_m.get("ln2k_ok") is True) and val_ok,
            "details": d_ln2k,
        },
        "ma65": {
            "static_ok": s_ma65,
            "dynamic_ok": (
                ut_ok
                and bool(ut_m.get("ma65_ok") is True)
                and bool(dyn_val.get("capture_dry_run_ma6500_ok") is True)
                and val_ok
            ),
            "details": d_ma65,
        },
        "coul2": {
            "static_ok": s_coul2,
            "dynamic_ok": ut_ok and bool(ut_m.get("coul2_ok") is True) and val_ok,
            "details": d_coul2,
        },
        "arm2": {
            "static_ok": s_arm2,
            "dynamic_ok": (
                ut_ok
                and bool(ut_m.get("arm2_ok") is True)
                and bool(dyn_val.get("schema_armed_plugged_bypass_ok") is True)
                and val_ok
            ),
            "details": d_arm2,
        },
        "nowifi": {
            "static_ok": s_nowifi,
            "dynamic_ok": (
                bool(dyn_val.get("capture_wireless_mode_eco_rejected") is True)
                and bool(dyn_val.get("capture_wireless_adb_serial_rejected") is True)
                and val_ok
            ),
            "details": d_nowifi,
        },
        "skn": {
            "static_ok": s_skn,
            "dynamic_ok": ut_ok and bool(ut_m.get("skn_ok") is True) and val_ok,
            "details": d_skn,
        },
        "wdg": {
            "static_ok": s_wdg,
            "dynamic_ok": ut_ok and bool(ut_m.get("wdg_ok") is True),
            "details": d_wdg,
        },
        "sch": {
            "static_ok": s_sch,
            "dynamic_ok": (
                bool(dyn_val.get("validate_telemetry_schema_selftest_ok") is True)
                and bool(dyn_val.get("schema_bypass_turbo_ok") is True)
                and bool(dyn_val.get("schema_armed_plugged_bypass_ok") is True)
            ),
            "details": d_sch,
        },
    }

    errors: List[str] = []
    if not ut_ok:
        errors.append(str(host_ut.get("error", "host power_sop_test failed")))
    if not val_ok:
        errors.append("dynamic validator / capture CLI fault-injection check failed")
    if not neg_ok:
        errors.append("built-in static negative self-test failed")
    if not reg_ok:
        errors.append(f"regression / NDK ISA check failed: {reg_res.get('md31_errors')}")

    passed_gates: List[str] = []
    for g in REQUIRED_GATES:
        det = gate_details[g]
        g_ok = bool(det["static_ok"]) and bool(det["dynamic_ok"]) and neg_ok and reg_ok
        det["pass"] = g_ok
        if g_ok:
            passed_gates.append(g)
        else:
            errors.append(
                f"gate '{g}' failed (static_ok={det['static_ok']}, dynamic_ok={det['dynamic_ok']}, "
                f"neg_ok={neg_ok}, reg_ok={reg_ok})"
            )

    all_ok = (
        len(passed_gates) == len(REQUIRED_GATES)
        and all(g in passed_gates for g in REQUIRED_GATES)
        and neg_ok
        and ut_ok
        and val_ok
        and reg_ok
    )

    return {
        "schema_version": "2.1.0",
        "milestone": "ME.3.1",
        "decisions": ["D-E2", "D-E4", "D-E5"],
        "pass": all_ok,
        "gates": passed_gates,
        "required_gates_count": len(REQUIRED_GATES),
        "passed_gates_count": len(passed_gates),
        "host_unit_test": host_ut,
        "dynamic_validator_checks": dyn_val,
        "static_negative_selftests": {
            "pass": neg_ok,
            "total": len(neg_cases),
            "cases": neg_cases,
        },
        "regressions_and_ndk_isa": reg_res,
        "gate_details": gate_details,
        "errors": errors,
    }


def write_json_atomic(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Phase E ME.3.1 Power SOP, Coulomb Counter, Skin Ceilings & Watchdog Auditor"
    )
    ap.add_argument(
        "--repo-root",
        type=pathlib.Path,
        default=REPO_ROOT_DEFAULT,
        help="Repository root directory",
    )
    ap.add_argument(
        "--json",
        type=pathlib.Path,
        default=None,
        help="Output JSON evidence path (e.g. docs/phases/evidence/phaseE/e31.json)",
    )
    args = ap.parse_args(argv)
    repo_root = args.repo_root.resolve()

    report = evaluate_all_gates(repo_root, run_regressions=True)
    if args.json is not None:
        out_p = args.json if args.json.is_absolute() else (repo_root / args.json)
        write_json_atomic(out_p, report)

    print(
        f"[ME.3.1 audit_power_sop] pass={report['pass']} "
        f"gates={report['passed_gates_count']}/{report['required_gates_count']} "
        f"{report['gates']}"
    )
    if not report["pass"]:
        for err in report.get("errors", []):
            print(f"  [ERROR] {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
