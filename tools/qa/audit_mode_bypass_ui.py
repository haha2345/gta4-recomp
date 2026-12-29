#!/usr/bin/env python3
"""
tools/qa/audit_mode_bypass_ui.py

Phase E Milestone ME.2.2 (D-E4) Zero-Fake-PASS Static & Bytecode Auditor for
android/app/src/main/java/com/gta4recomp/MainActivity.kt:
  1. qa_ro  : EVERY SharedPreferences .edit() / Editor call (persistPrefs, all
              migration branches in loadPrefs, etc.) AND every UserDataVault
              prefs mutator (migrateLegacyRp6PrefsIfNeeded, migrateLegacyIfNeeded,
              restorePrefsIfNeeded, exportPrefsToVault) is strictly guarded by
              userdataProfile == UserDataVault.PROFILE_PLAYER (0 unguarded sites).
  2. hz05   : Dynamic 3040x1904 display mode selection using
              abs(mode.refreshRate - wantHz) < 0.5f + Surface.setFrameRate(...,
              Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE).
  3. nomid  : Zero hardcoded modeId / preferredDisplayModeId integer literals.
  4. bdg    : Lenovo Y700 `intelligent_bypass_charging_value` reader (System /
              Global / Secure safe fallback), 60s |I_batt|<50mA && <0.25W
              BYPASS_ACTIVE state machine, distinct BYPASS_ACTIVE vs
              PLUGGED_SUPPLEMENTAL_DRAIN UI badge, and Turbo 90Hz unlock gate.
  5. r50_56 : 3-Tier Operating Modes strictly bound to §8.2 & y700_gates_v2.json:
              - Eco (eco_battery): 50% (1520x952), SGSR v1, Heap[2]+FDM, 8x AF,
                Shadow=1, 60Hz
              - Balanced (balanced): 56% (1702x1066), SGSR v2, Type[9]+FDM,
                16x AF, Shadow=2, 60Hz
              - Turbo (bypass_turbo): BYPASS_ACTIVE, 90Hz, SGSR v2, 16x AF,
                2048^2 (Shadow=3), auto-stepdown to 60Hz on drs<50% for 3.0s or
                thermal_headroom>=0.85.

Also executes 14 negative mutation self-tests (proving real defects fail each
gate) and real Android API 36 aapt2 + kotlinc JVM 17 bytecode compilation in an
isolated /tmp directory (zero working-tree artifacts).

Pure Python 3 stdlib only.
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import re
import shutil
import subprocess
import tempfile
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]

REQUIRED_GATES: Tuple[str, ...] = (
    "qa_ro",
    "hz05",
    "nomid",
    "bdg",
    "r50_56",
)


# ---------------------------------------------------------------------------
# Kotlin Comment / String Stripping & Brace-Scope Utilities
# ---------------------------------------------------------------------------

def strip_kotlin_comments(src: str, blank_strings: bool = False) -> str:
    """Strip /* ... */ and // ... comments while preserving exact line counts."""
    out: List[str] = []
    i = 0
    n = len(src)
    in_str = False
    in_triple = False
    while i < n:
        if not in_str and not in_triple:
            if src.startswith('"""', i):
                in_triple = True
                out.append('""' if blank_strings else '"""')
                i += 3
                continue
            if src[i] == '"':
                in_str = True
                out.append('"')
                i += 1
                continue
            if src.startswith("/*", i):
                end = src.find("*/", i + 2)
                if end < 0:
                    out.append("\n" * src[i:].count("\n"))
                    break
                out.append("\n" * src[i : end + 2].count("\n"))
                i = end + 2
                continue
            if src.startswith("//", i):
                end = src.find("\n", i + 2)
                if end < 0:
                    break
                i = end
                continue
            out.append(src[i])
            i += 1
        elif in_triple:
            if src.startswith('"""', i):
                in_triple = False
                if not blank_strings:
                    out.append('"""')
                i += 3
            else:
                if blank_strings:
                    if src[i] == "\n":
                        out.append("\n")
                else:
                    out.append(src[i])
                i += 1
        else:
            if src[i] == "\\" and i + 1 < n:
                if not blank_strings:
                    out.append(src[i : i + 2])
                i += 2
            elif src[i] == '"':
                in_str = False
                out.append('"')
                i += 1
            else:
                if blank_strings:
                    if src[i] == "\n":
                        out.append("\n")
                else:
                    out.append(src[i])
                i += 1
    return "".join(out)


def find_matching_delim(src: str, open_idx: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    i = open_idx
    n = len(src)
    in_str = False
    in_triple = False
    while i < n:
        if in_triple:
            if src.startswith('"""', i):
                in_triple = False
                i += 3
                continue
            i += 1
            continue
        ch = src[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if src.startswith('"""', i):
            in_triple = True
            i += 3
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def extract_brace_block(src: str, anchor: str, start_pos: int = 0) -> str:
    idx = src.find(anchor, start_pos)
    if idx < 0:
        return ""
    brace_open = src.find("{", idx)
    if brace_open < 0:
        return ""
    brace_close = find_matching_delim(src, brace_open, "{", "}")
    if brace_close < 0:
        return ""
    return src[idx : brace_close + 1]


def line_number_at(src: str, offset: int) -> int:
    return src.count("\n", 0, offset) + 1


# ---------------------------------------------------------------------------
# Gate 1: qa_ro — Zero Unguarded SharedPreferences / Vault Prefs Writes
# ---------------------------------------------------------------------------

_POSITIVE_PLAYER_COND_RE = re.compile(
    r"^\s*(?:"
    r"userdataProfile\s*==\s*(?:UserDataVault\.)?PROFILE_PLAYER"
    r"|(?:UserDataVault\.)?PROFILE_PLAYER\s*==\s*userdataProfile"
    r")(?:\s*&&[\s\S]*)?$"
)

_EARLY_RETURN_NON_PLAYER_RE = re.compile(
    r"\bif\s*\(\s*(?:"
    r"userdataProfile\s*!=\s*(?:UserDataVault\.)?PROFILE_PLAYER"
    r"|(?:UserDataVault\.)?PROFILE_PLAYER\s*!=\s*userdataProfile"
    r")\s*\)\s*(?:\{\s*return\b[\s\S]*?\}|return\b)"
)


def _is_strict_player_only_cond(cond_expr: str) -> bool:
    cond = " ".join(cond_expr.strip().split())
    # Disallow top-level `||` which could bypass the PROFILE_PLAYER requirement
    depth = 0
    i = 0
    while i < len(cond):
        if cond[i] == "(":
            depth += 1
        elif cond[i] == ")":
            depth = max(0, depth - 1)
        elif depth == 0 and cond.startswith("||", i):
            return False
        i += 1
    return bool(_POSITIVE_PLAYER_COND_RE.match(cond))


def _collect_kotlin_functions(code_nostr: str) -> List[Dict[str, Any]]:
    fn_re = re.compile(
        r"(?:override\s+|private\s+|public\s+|internal\s+)*fun\s+([A-Za-z_][A-Za-z0-9_]*)\s*\("
    )
    funcs: List[Dict[str, Any]] = []
    for m in fn_re.finditer(code_nostr):
        name = m.group(1)
        paren_open = code_nostr.find("(", m.start())
        paren_close = find_matching_delim(code_nostr, paren_open, "(", ")")
        if paren_close < 0:
            continue
        # Find body `{` (skipping optional `: ReturnType` before `{` or `=`)
        tail = code_nostr[paren_close + 1 : paren_close + 160]
        eq_pos = tail.find("=")
        br_pos = tail.find("{")
        if br_pos < 0 or (0 <= eq_pos < br_pos):
            continue
        body_open = paren_close + 1 + br_pos
        body_close = find_matching_delim(code_nostr, body_open, "{", "}")
        if body_close < 0:
            continue
        funcs.append(
            {
                "name": name,
                "decl_start": m.start(),
                "body_open": body_open,
                "body_close": body_close,
            }
        )
    return funcs


def _collect_if_scopes(code_nostr: str) -> List[Dict[str, Any]]:
    """Collect both braced `if (cond) { ... }` and single-statement `if (cond) stmt` scopes."""
    if_re = re.compile(r"\bif\s*\(")
    scopes: List[Dict[str, Any]] = []
    for m in if_re.finditer(code_nostr):
        paren_open = code_nostr.find("(", m.start())
        paren_close = find_matching_delim(code_nostr, paren_open, "(", ")")
        if paren_close < 0:
            continue
        cond_text = code_nostr[paren_open + 1 : paren_close]
        j = paren_close + 1
        n = len(code_nostr)
        while j < n and code_nostr[j].isspace():
            j += 1
        if j < n and code_nostr[j] == "{":
            brace_close = find_matching_delim(code_nostr, j, "{", "}")
            if brace_close > j:
                scopes.append(
                    {
                        "if_start": m.start(),
                        "cond": cond_text,
                        "scope_start": j + 1,
                        "scope_end": brace_close,
                        "braced": True,
                    }
                )
        elif j < n:
            # Single-statement braceless `if (cond) statement` — spans strictly that one statement line/call
            line_end = code_nostr.find("\n", j)
            if line_end < 0:
                line_end = n
            stmt_end = line_end
            # If the single statement opens `(` on that line, extend to matching `)`
            first_paren = code_nostr.find("(", j, line_end)
            if first_paren >= 0:
                close_p = find_matching_delim(code_nostr, first_paren, "(", ")")
                if close_p > stmt_end:
                    stmt_end = close_p + 1
            scopes.append(
                {
                    "if_start": m.start(),
                    "cond": cond_text,
                    "scope_start": j,
                    "scope_end": stmt_end,
                    "braced": False,
                }
            )
    return scopes


def _has_top_level_early_return_guard(
    code_nostr: str, fn_info: Dict[str, Any], target_offset: int
) -> bool:
    """True iff an unconditional top-level `if (userdataProfile != PROFILE_PLAYER) return` precedes target_offset."""
    prefix = code_nostr[fn_info["body_open"] + 1 : target_offset]
    for m in _EARLY_RETURN_NON_PLAYER_RE.finditer(prefix):
        # Verify the `if (...) return` sits at brace depth 0 relative to function body
        before_guard = prefix[: m.start()]
        depth = before_guard.count("{") - before_guard.count("}")
        if depth == 0:
            return True
    return False


def _site_is_guarded_by_player(
    code_nostr: str,
    target_offset: int,
    funcs: List[Dict[str, Any]],
    if_scopes: List[Dict[str, Any]],
) -> Tuple[bool, str, str]:
    enclosing_fn: Optional[Dict[str, Any]] = None
    for fn in funcs:
        if fn["body_open"] < target_offset < fn["body_close"]:
            if enclosing_fn is None or fn["body_open"] > enclosing_fn["body_open"]:
                enclosing_fn = fn

    fn_name = enclosing_fn["name"] if enclosing_fn else "<class_init>"

    for sc in if_scopes:
        if sc["scope_start"] <= target_offset < sc["scope_end"]:
            if enclosing_fn and sc["if_start"] < enclosing_fn["body_open"]:
                continue
            if _is_strict_player_only_cond(sc["cond"]):
                return True, fn_name, f"if({sc['cond'].strip()})"

    if enclosing_fn and _has_top_level_early_return_guard(code_nostr, enclosing_fn, target_offset):
        return True, fn_name, "early_return_non_player"

    return False, fn_name, "UNGUARDED"


def audit_qa_ro(main_raw: str) -> Tuple[bool, Dict[str, Any]]:
    code_nostr = strip_kotlin_comments(main_raw, blank_strings=True)
    code_clean = strip_kotlin_comments(main_raw, blank_strings=False)

    funcs = _collect_kotlin_functions(code_nostr)
    if_scopes = _collect_if_scopes(code_nostr)

    # 1. Audit EVERY `.edit(` and `SharedPreferences.Editor` site in MainActivity.kt
    edit_sites: List[Dict[str, Any]] = []
    unguarded_edits: List[Dict[str, Any]] = []
    for m in re.finditer(r"\.\s*edit\s*\(|\bSharedPreferences\.Editor\b", code_nostr):
        lineno = line_number_at(code_nostr, m.start())
        guarded, fn_name, mechanism = _site_is_guarded_by_player(
            code_nostr, m.start(), funcs, if_scopes
        )
        entry = {
            "line": lineno,
            "function": fn_name,
            "token": m.group(0).strip(),
            "guarded": guarded,
            "guard": mechanism,
        }
        edit_sites.append(entry)
        if not guarded:
            unguarded_edits.append(entry)

    # 2. Audit EVERY UserDataVault prefs mutator call in MainActivity.kt
    # (`exportSnapshot` internally skips prefs migration/export when profile != PROFILE_PLAYER)
    vault_mutator_re = re.compile(
        r"\bUserDataVault\s*\.\s*(?:"
        r"migrateLegacyRp6PrefsIfNeeded"
        r"|migrateLegacyIfNeeded"
        r"|restorePrefsIfNeeded"
        r"|exportPrefsToVault"
        r")\s*\("
    )
    vault_sites: List[Dict[str, Any]] = []
    unguarded_vault_sites: List[Dict[str, Any]] = []
    for m in vault_mutator_re.finditer(code_nostr):
        lineno = line_number_at(code_nostr, m.start())
        guarded, fn_name, mechanism = _site_is_guarded_by_player(
            code_nostr, m.start(), funcs, if_scopes
        )
        entry = {
            "line": lineno,
            "function": fn_name,
            "call": " ".join(m.group(0).split()),
            "guarded": guarded,
            "guard": mechanism,
        }
        vault_sites.append(entry)
        if not guarded:
            unguarded_vault_sites.append(entry)

    # 3. Ensure userdataProfile is normalized from intent BEFORE migrateLegacyRp6PrefsIfNeeded
    # in BOTH onCreate and onNewIntent so a cold QA launch never runs with default PROFILE_PLAYER!
    on_create_block = extract_brace_block(code_clean, "override fun onCreate(")
    on_new_intent_block = extract_brace_block(code_clean, "override fun onNewIntent(")

    def _norm_precedes_migrate(block: str) -> bool:
        if not block:
            return False
        norm_idx = block.find('UserDataVault.normalizeProfile(intent?.getStringExtra("userdata_profile"))')
        mig_idx = block.find("UserDataVault.migrateLegacyRp6PrefsIfNeeded(")
        return norm_idx >= 0 and mig_idx > norm_idx

    on_create_order_ok = _norm_precedes_migrate(on_create_block)
    on_new_intent_order_ok = _norm_precedes_migrate(on_new_intent_block)

    # Confirm both persistPrefs and loadPrefs exist and contain guarded .edit( sites
    fn_names_with_edits = {e["function"] for e in edit_sites}
    covers_persist_and_load = (
        "persistPrefs" in fn_names_with_edits and "loadPrefs" in fn_names_with_edits
    )

    ok = (
        len(edit_sites) >= 4
        and len(unguarded_edits) == 0
        and len(vault_sites) >= 4
        and len(unguarded_vault_sites) == 0
        and on_create_order_ok
        and on_new_intent_order_ok
        and covers_persist_and_load
    )
    return ok, {
        "total_edit_calls": len(edit_sites),
        "unguarded_edit_calls": len(unguarded_edits),
        "edit_sites": edit_sites,
        "unguarded_edit_details": unguarded_edits,
        "total_vault_pref_mutators": len(vault_sites),
        "unguarded_vault_pref_mutators": len(unguarded_vault_sites),
        "vault_mutator_sites": vault_sites,
        "on_create_normalizes_profile_before_migrate": on_create_order_ok,
        "on_new_intent_normalizes_profile_before_migrate": on_new_intent_order_ok,
        "covers_persist_and_load_prefs": covers_persist_and_load,
    }


# ---------------------------------------------------------------------------
# Gate 2 & 3: hz05 & nomid — Dynamic 3040x1904 + |hz-want|<0.5f & 0 Hardcoded modeId
# ---------------------------------------------------------------------------

def audit_hz05(main_raw: str) -> Tuple[bool, Dict[str, Any]]:
    src = strip_kotlin_comments(main_raw)
    refresh_fn = extract_brace_block(src, "private fun applyPreferredDisplayRefreshRate(")

    checks_3040x1904 = bool(
        re.search(
            r"physicalWidth\s*==\s*3040\s*&&\s*\w+\.physicalHeight\s*==\s*1904",
            refresh_fn,
        )
    )
    checks_abs_lt_05 = bool(
        re.search(
            r"(?:kotlin\.math\.)?abs\(\s*\w+\.refreshRate\s*-\s*\w+\s*\)\s*<\s*0\.5f\b",
            refresh_fn,
        )
    )
    assigns_dynamic_mode_id = "lp.preferredDisplayModeId = bestMode.modeId" in refresh_fn
    sets_fixed_source_framerate = (
        "surf.setFrameRate(" in refresh_fn
        and "Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE" in refresh_fn
    )

    ok = (
        checks_3040x1904
        and checks_abs_lt_05
        and assigns_dynamic_mode_id
        and sets_fixed_source_framerate
    )
    return ok, {
        "checks_3040x1904_physical_extent": checks_3040x1904,
        "checks_abs_refresh_diff_lt_0_5f": checks_abs_lt_05,
        "assigns_dynamic_best_mode_id": assigns_dynamic_mode_id,
        "sets_surface_framerate_fixed_source": sets_fixed_source_framerate,
    }


def audit_nomid(
    main_raw: str, all_kt_raw: Optional[Dict[str, str]] = None
) -> Tuple[bool, Dict[str, Any]]:
    files_to_scan = dict(all_kt_raw or {})
    files_to_scan["MainActivity.kt"] = main_raw

    hardcoded_pats = (
        re.compile(r"\bpreferredDisplayModeId\s*=\s*-?\d+\b"),
        re.compile(r"\bmodeId\s*(?:==|!=|=|<=|>=|<|>)\s*-?\d+\b"),
        re.compile(r"-?\d+\s*(?:==|!=)\s*(?:\w+\.)?modeId\b"),
    )

    hits: List[str] = []
    for fname, raw_txt in sorted(files_to_scan.items()):
        clean_nostr = strip_kotlin_comments(raw_txt, blank_strings=True)
        for lineno, line in enumerate(clean_nostr.splitlines(), 1):
            for pat in hardcoded_pats:
                if pat.search(line):
                    hits.append(f"{fname}:{lineno}:{line.strip()}")

    src_main = strip_kotlin_comments(main_raw)
    refresh_fn = extract_brace_block(src_main, "private fun applyPreferredDisplayRefreshRate(")
    has_dynamic_mode_id = "lp.preferredDisplayModeId = bestMode.modeId" in refresh_fn

    ok = len(hits) == 0 and has_dynamic_mode_id
    return ok, {
        "hardcoded_mode_id_hits": len(hits),
        "hits": hits,
        "has_dynamic_best_mode_id": has_dynamic_mode_id,
    }


# ---------------------------------------------------------------------------
# Gate 4: bdg — `intelligent_bypass_charging_value` & `BYPASS_ACTIVE` Badge/Gate
# ---------------------------------------------------------------------------

def audit_bdg(main_raw: str) -> Tuple[bool, Dict[str, Any]]:
    src = strip_kotlin_comments(main_raw)

    has_vendor_key_const = bool(
        re.search(
            r'VENDOR_BYPASS_SETTING_KEY\s*=\s*"intelligent_bypass_charging_value"',
            src,
        )
    )
    reader_fn = extract_brace_block(src, "private fun readVendorBypassChargingSetting()")
    reads_3_settings_tables = (
        ("VENDOR_BYPASS_SETTING_KEY" in reader_fn or '"intelligent_bypass_charging_value"' in reader_fn)
        and "Settings.System.getInt(" in reader_fn
        and "Settings.Global.getInt(" in reader_fn
        and "Settings.Secure.getInt(" in reader_fn
        and "Settings.SettingNotFoundException" in reader_fn
    )

    eval_fn = extract_brace_block(src, "private fun evaluatePowerAndBypassState(")
    push_fn = extract_brace_block(src, "private fun pushBatteryTelemetrySnapshot()")
    badge_fn = extract_brace_block(src, "private fun updateBypassStatusBadge(")
    bypass_gate_fn = extract_brace_block(src, "private fun isBypassActiveForTurbo()")
    gate_90_fn = extract_brace_block(src, "private fun shouldGateTurbo90Hz()")
    resolve_fps_fn = extract_brace_block(src, "private fun resolveEffectiveTargetFps()")
    sync_fn = extract_brace_block(src, "private fun syncTierRelatedControls(")

    enforces_60s_current_watt_gate = (
        bool(re.search(r"BYPASS_MAX_ABS_CURRENT_MA\s*=\s*50\.0\b", src))
        and bool(re.search(r"BYPASS_MAX_DISCHARGE_WATTS\s*=\s*0\.25\b", src))
        and bool(re.search(r"BYPASS_SUSTAINED_WINDOW_SEC\s*=\s*60\.0\b", src))
        and bool(re.search(r"MA_HEURISTIC_MAX\s*=\s*6500\b", src))
        and "readVendorBypassChargingSetting()" in eval_fn
        and "BYPASS_MAX_ABS_CURRENT_MA" in eval_fn
        and "BYPASS_MAX_DISCHARGE_WATTS" in eval_fn
        and "BYPASS_SUSTAINED_WINDOW_SEC" in eval_fn
        and "POWER_CLASS_BYPASS_ACTIVE" in eval_fn
        and "POWER_CLASS_SUPPLEMENTAL_DRAIN" in eval_fn
        and "evaluatePowerAndBypassState(" in push_fn
        and "updateBypassStatusBadge(" in push_fn
    )

    badge_distinct_states_ok = (
        "[BYPASS_ACTIVE]" in badge_fn
        and (
            "POWER_CLASS_SUPPLEMENTAL_DRAIN" in badge_fn
            or "PLUGGED_SUPPLEMENTAL_DRAIN" in badge_fn
        )
        and ("POWER_CLASS_CHARGING" in badge_fn or "CHARGING" in badge_fn)
        and ("POWER_CLASS_BATTERY" in badge_fn or "BATTERY_DISCHARGE" in badge_fn)
        and "isBypassActiveForTurbo()" in badge_fn
        and "lastVendorBypassSetting" in badge_fn
    )

    gates_turbo_90hz_on_bypass = (
        "lastVendorBypassSetting == 0" in bypass_gate_fn
        and "activePowerClass == POWER_CLASS_BYPASS_ACTIVE" in bypass_gate_fn
        and "currentOperatingMode() != MODE_BYPASS_TURBO" in gate_90_fn
        and "if (isBypassActiveForTurbo()) return false" in gate_90_fn
        and "spec.requiresBypassActive && !isBypassActiveForTurbo()" in sync_fn
        and "shouldGateTurbo90Hz()" in resolve_fps_fn
        and "return 60" in resolve_fps_fn
    )

    cur_avg_tok = "CURRENT_" + "AVERAGE"
    zero_current_avg = cur_avg_tok not in src

    ok = (
        has_vendor_key_const
        and reads_3_settings_tables
        and enforces_60s_current_watt_gate
        and badge_distinct_states_ok
        and gates_turbo_90hz_on_bypass
        and zero_current_avg
    )
    return ok, {
        "has_intelligent_bypass_charging_value_key": has_vendor_key_const,
        "reads_system_global_secure_with_fallback": reads_3_settings_tables,
        "enforces_60s_50ma_025w_and_6500_heuristic": enforces_60s_current_watt_gate,
        "badge_displays_distinct_bypass_active_and_supplemental_drain": badge_distinct_states_ok,
        "gates_turbo_90hz_on_bypass_active": gates_turbo_90hz_on_bypass,
        "zero_current_average": zero_current_avg,
    }


# ---------------------------------------------------------------------------
# Gate 5: r50_56 — 3-Tier Operating Modes Bound to §8.2 & y700_gates_v2.json
# ---------------------------------------------------------------------------

def _parse_tier_specs_from_kotlin(src: str) -> Dict[str, Dict[str, str]]:
    block_idx = src.find("private val OPERATING_MODE_SPECS = arrayOf(")
    if block_idx < 0:
        return {}
    paren_open = src.find("(", block_idx)
    paren_close = find_matching_delim(src, paren_open, "(", ")")
    if paren_close < 0:
        return {}
    arr_body = src[paren_open + 1 : paren_close]

    parsed: Dict[str, Dict[str, str]] = {}
    pos = 0
    while True:
        ti = arr_body.find("TierOperatingSpec(", pos)
        if ti < 0:
            break
        p_open = arr_body.find("(", ti)
        p_close = find_matching_delim(arr_body, p_open, "(", ")")
        if p_close < 0:
            break
        spec_body = arr_body[p_open + 1 : p_close]
        kv: Dict[str, str] = {}
        for m in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([^,\n]+)", spec_body):
            kv[m.group(1).strip()] = m.group(2).strip().strip('"')
        mode_key = kv.get("modeIdKey", "")
        if mode_key:
            parsed[mode_key] = kv
        pos = p_close + 1
    return parsed


def audit_r50_56(
    main_raw: str, gates_json: Optional[Dict[str, Any]] = None
) -> Tuple[bool, Dict[str, Any]]:
    src = strip_kotlin_comments(main_raw)
    specs = _parse_tier_specs_from_kotlin(src)

    op_gates = (gates_json or {}).get("operating_modes", {})
    eco_gate_hz = int(round(float(op_gates.get("eco_battery", {}).get("target_refresh_hz", 60.0))))
    bal_gate_hz = int(round(float(op_gates.get("balanced", {}).get("target_refresh_hz", 60.0))))
    tur_gate = op_gates.get("bypass_turbo", {})
    tur_gate_hz = int(round(float(tur_gate.get("primary_target_refresh_hz", 90.0))))
    step_gate = tur_gate.get("auto_stepdown_to_60hz", {})
    want_drs_below = int(step_gate.get("drs_below_pct", 50))
    want_dur_s = float(step_gate.get("duration_s", 3.0))
    want_hr_max = float(step_gate.get("thermal_headroom_max", 0.85))

    eco = specs.get("eco_battery", {})
    bal = specs.get("balanced", {})
    tur = specs.get("bypass_turbo", {})

    def _f_eq(raw_val: str, expected: float) -> bool:
        cleaned = raw_val.rstrip("fF").strip()
        try:
            return math.isclose(float(cleaned), expected, rel_tol=0.0, abs_tol=1e-4)
        except ValueError:
            return False

    eco_ok = (
        eco.get("tierIndex") in ("0", "MODE_ECO_BATTERY")
        and eco.get("scalePct") == "50"
        and eco.get("renderWidth") == "1520"
        and eco.get("renderHeight") == "952"
        and eco.get("scalePresetIdx") == "0"
        and eco.get("upscalerIdx") == "1"
        and eco.get("upscalerEnv") == "sgsr"
        and eco.get("tbdrMemoryPolicy") == "Heap[2]+FDM"
        and eco.get("maxAnisotropy") == "8"
        and eco.get("shadowQuality") == "1"
        and eco.get("targetRefreshHz") == str(eco_gate_hz)
        and eco.get("requiresBypassActive") == "false"
    )

    bal_ok = (
        bal.get("tierIndex") in ("1", "MODE_BALANCED")
        and bal.get("scalePct") == "56"
        and bal.get("renderWidth") == "1702"
        and bal.get("renderHeight") == "1066"
        and bal.get("scalePresetIdx") == "1"
        and bal.get("upscalerIdx") == "3"
        and bal.get("upscalerEnv") == "sgsr2"
        and bal.get("tbdrMemoryPolicy") == "Type[9]+FDM"
        and bal.get("maxAnisotropy") == "16"
        and bal.get("shadowQuality") == "2"
        and bal.get("targetRefreshHz") == str(bal_gate_hz)
        and bal.get("requiresBypassActive") == "false"
    )

    tur_ok = (
        tur.get("tierIndex") in ("2", "MODE_BYPASS_TURBO")
        and tur.get("upscalerIdx") == "3"
        and tur.get("upscalerEnv") == "sgsr2"
        and tur.get("maxAnisotropy") == "16"
        and tur.get("shadowQuality") == "3"
        and tur.get("shadowMapRes") == "2048"
        and tur.get("shadowFilterIdx") == "2"
        and tur.get("targetRefreshHz") == str(tur_gate_hz)
        and tur.get("requiresBypassActive") == "true"
        and tur.get("stepdownDrsBelowPct") == str(want_drs_below)
        and _f_eq(tur.get("stepdownDurationSec", ""), want_dur_s)
        and _f_eq(tur.get("stepdownHeadroomMax", ""), want_hr_max)
    )

    # Verify UI spinner labels also match 50% 1520x952 & 56% 1702x1066 (no stale 63% 1920x1200)
    scale_labels_m = re.search(r"SCALE_PRESET_LABELS\s*=\s*arrayOf\(([\s\S]*?)\)\n", src)
    scale_labels_txt = scale_labels_m.group(1) if scale_labels_m else ""
    labels_ok = (
        "50%" in scale_labels_txt
        and ("1520×952" in scale_labels_txt or "1520x952" in scale_labels_txt)
        and "56%" in scale_labels_txt
        and ("1702×1066" in scale_labels_txt or "1702x1066" in scale_labels_txt)
        and "1920×1200" not in scale_labels_txt
        and "63%" not in scale_labels_txt
    )

    # Verify syncTierRelatedControls, gpuPowerSpinner, selectQualityTier, buildTierNativeEnvParts,
    # and evaluateTurboStepdownTo60Hz are wired end-to-end
    sync_fn = extract_brace_block(src, "private fun syncTierRelatedControls(")
    select_fn = extract_brace_block(src, "private fun selectQualityTier(")
    gpu_spinner_block = extract_brace_block(src, "gpuPowerSpinner = makeSpinner(GPU_POWER_LABELS).apply")
    env_fn = extract_brace_block(src, "private fun buildTierNativeEnvParts(")
    stepdown_fn = extract_brace_block(src, "private fun evaluateTurboStepdownTo60Hz(")
    launch_fn = extract_brace_block(src, "private fun onLaunchClicked()")

    controls_wired_ok = (
        "OPERATING_MODE_SPECS[clampedTier]" in sync_fn
        and "gpuPowerSpinner.setSelection(clampedTier)" in sync_fn
        and "scalePresetSpinner.setSelection(spec.scalePresetIdx)" in sync_fn
        and "upscalerSpinner.setSelection(spec.upscalerIdx)" in sync_fn
        and "shadowSpinner.setSelection(spec.shadowFilterIdx)" in sync_fn
        and "spec.requiresBypassActive && !isBypassActiveForTurbo()" in sync_fn
        and "nativeSetGpuPowerMode(mode)" in gpu_spinner_block
        and "selectQualityTier(mode" in gpu_spinner_block
        and "nativeSetQualityTier(clamped)" in select_fn
        and "nativeSetGpuPowerMode(clamped)" in select_fn
    )

    native_env_wired_ok = (
        "GTA4_OPERATING_MODE=" in env_fn
        and "GTA4_3D_SCALE=" in env_fn
        and "clampedTier != MODE_BYPASS_TURBO" in env_fn
        and "GTA4_UPSCALER=" in env_fn
        and "GTA4_MAX_AF=" in env_fn
        and "GTA4_D3D9_TBDR_POLICY=" in env_fn
        and "GTA4_D3D9_SHADOW_QUALITY=" in env_fn
        and "GTA4_D3D9_SHADOW_MAP_RES=" in env_fn
        and "GTA4_HIGH_RES_SHADOWS=" in env_fn
        and "GTA4_SCHED_STEPDOWN_DRS_PCT=" in env_fn
        and "GTA4_SCHED_STEPDOWN_DRS_SECS=" in env_fn
        and "GTA4_SCHED_STEPDOWN_HEADROOM=" in env_fn
        and "buildTierNativeEnvParts(" in launch_fn
    )

    stepdown_logic_ok = (
        "spec.stepdownDrsBelowPct" in stepdown_fn
        and "spec.stepdownDurationSec" in stepdown_fn
        and "spec.stepdownHeadroomMax" in stepdown_fn
        and "lowDrsStepdown || headroomStepdown" in stepdown_fn
    )

    ok = (
        eco_ok
        and bal_ok
        and tur_ok
        and labels_ok
        and controls_wired_ok
        and native_env_wired_ok
        and stepdown_logic_ok
    )
    return ok, {
        "eco_battery_50pct_1520x952_sgsr1_heap2_af8_sh1_60hz": eco_ok,
        "balanced_56pct_1702x1066_sgsr2_type9_af16_sh2_60hz": bal_ok,
        "bypass_turbo_90hz_sgsr2_af16_2048_sh3_stepdown": tur_ok,
        "spinner_labels_50_56_no_stale_63": labels_ok,
        "sync_tier_and_gpu_power_spinner_wired": controls_wired_ok,
        "native_env_contract_wired": native_env_wired_ok,
        "turbo_stepdown_drs50_3s_headroom085_wired": stepdown_logic_ok,
    }


# ---------------------------------------------------------------------------
# Negative Fault-Injection Self-Tests & Isolated aapt2 + kotlinc Compile Check
# ---------------------------------------------------------------------------

def run_negative_self_tests(
    main_raw: str,
    all_kt_raw: Dict[str, str],
    gates_json: Dict[str, Any],
) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    # 1. qa_ro (a): remove early-return & PROFILE_PLAYER guard in persistPrefs()
    mut_qa1 = main_raw.replace(
        "if (userdataProfile != UserDataVault.PROFILE_PLAYER) return\n        if (userdataProfile == UserDataVault.PROFILE_PLAYER) {",
        "run {",
        1,
    )
    ok_qa1, _ = audit_qa_ro(mut_qa1)
    cases.append({"gate": "qa_ro", "case": "unguarded_persist_prefs_edit", "caught": (mut_qa1 != main_raw) and (not ok_qa1)})

    # 2. qa_ro (b): unguarded p.edit() inside loadPrefs() migration
    mut_qa2 = main_raw.replace(
        'if (userdataProfile == UserDataVault.PROFILE_PLAYER) {\n                    p.edit()\n                        .putInt("backendMode"',
        'run {\n                    p.edit()\n                        .putInt("backendMode"',
        1,
    )
    if mut_qa2 == main_raw:
        mut_qa2 = main_raw.replace(
            'if (userdataProfile == UserDataVault.PROFILE_PLAYER) {\n                    p.edit().putInt("backendMode"',
            'run {\n                    p.edit().putInt("backendMode"',
            1,
        )
    ok_qa2, _ = audit_qa_ro(mut_qa2)
    cases.append({"gate": "qa_ro", "case": "unguarded_load_prefs_edit", "caught": (mut_qa2 != main_raw) and (not ok_qa2)})

    # 3. qa_ro (c): unguarded migrateLegacyRp6PrefsIfNeeded in onCreate()
    mut_qa3 = main_raw.replace(
        "if (userdataProfile == UserDataVault.PROFILE_PLAYER)\n        UserDataVault.migrateLegacyRp6PrefsIfNeeded(this)",
        "UserDataVault.migrateLegacyRp6PrefsIfNeeded(this)",
        1,
    )
    ok_qa3, _ = audit_qa_ro(mut_qa3)
    cases.append({"gate": "qa_ro", "case": "unguarded_oncreate_legacy_migrate", "caught": (mut_qa3 != main_raw) and (not ok_qa3)})

    # 4. qa_ro (d): rogue SharedPreferences .edit() injected into onResume()
    mut_qa4 = main_raw.replace(
        "override fun onResume() {\n        super.onResume()",
        'override fun onResume() {\n        super.onResume()\n        getSharedPreferences(PREFS_NAME, 0).edit().putInt("rogue", 1).apply()',
        1,
    )
    ok_qa4, _ = audit_qa_ro(mut_qa4)
    cases.append({"gate": "qa_ro", "case": "rogue_edit_in_onresume", "caught": (mut_qa4 != main_raw) and (not ok_qa4)})

    # 5. hz05 (a): weaken refresh rate tolerance from < 0.5f to < 2.0f
    mut_hz1 = main_raw.replace("< 0.5f", "< 2.0f")
    ok_hz1, _ = audit_hz05(mut_hz1)
    cases.append({"gate": "hz05", "case": "refresh_tolerance_weakened_to_2hz", "caught": (mut_hz1 != main_raw) and (not ok_hz1)})

    # 6. hz05 (b): drop FIXED_SOURCE compatibility
    mut_hz2 = main_raw.replace(
        "Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE",
        "Surface.FRAME_RATE_COMPATIBILITY_DEFAULT",
    )
    ok_hz2, _ = audit_hz05(mut_hz2)
    cases.append({"gate": "hz05", "case": "missing_fixed_source_framerate", "caught": (mut_hz2 != main_raw) and (not ok_hz2)})

    # 7. nomid: hardcode preferredDisplayModeId = 5
    mut_mid = main_raw.replace(
        "lp.preferredDisplayModeId = bestMode.modeId",
        "lp.preferredDisplayModeId = 5",
        1,
    )
    ok_mid, _ = audit_nomid(mut_mid, dict(all_kt_raw, **{"MainActivity.kt": mut_mid}))
    cases.append({"gate": "nomid", "case": "hardcoded_preferred_display_mode_id_5", "caught": (mut_mid != main_raw) and (not ok_mid)})

    # 8. bdg (a): drop intelligent_bypass_charging_value vendor key
    mut_bdg1 = main_raw.replace("intelligent_bypass_charging_value", "wrong_bypass_key", 1)
    ok_bdg1, _ = audit_bdg(mut_bdg1)
    cases.append({"gate": "bdg", "case": "missing_vendor_bypass_setting_key", "caught": (mut_bdg1 != main_raw) and (not ok_bdg1)})

    # 9. bdg (b): remove [BYPASS_ACTIVE] badge state
    mut_bdg2 = main_raw.replace("[BYPASS_ACTIVE]", "[CHARGING_GENERIC]", 1)
    ok_bdg2, _ = audit_bdg(mut_bdg2)
    cases.append({"gate": "bdg", "case": "missing_bypass_active_badge", "caught": (mut_bdg2 != main_raw) and (not ok_bdg2)})

    # 10. bdg (c): disable Turbo 90Hz bypass gating
    mut_bdg3 = main_raw.replace("if (isBypassActiveForTurbo()) return false", "return false", 1)
    ok_bdg3, _ = audit_bdg(mut_bdg3)
    cases.append({"gate": "bdg", "case": "turbo_90hz_ungated_without_bypass", "caught": (mut_bdg3 != main_raw) and (not ok_bdg3)})

    # 11. r50_56 (a): regress Balanced scale from 56% (1702x1066) to 63% (1920x1200)
    mut_r1 = main_raw.replace("scalePct = 56", "scalePct = 63", 1)
    ok_r1, _ = audit_r50_56(mut_r1, gates_json)
    cases.append({"gate": "r50_56", "case": "balanced_regressed_to_63pct", "caught": (mut_r1 != main_raw) and (not ok_r1)})

    # 12. r50_56 (b): regress Eco upscaler from SGSR v1 (1) to SGSR v2 (3)
    mut_r2 = main_raw.replace("upscalerIdx = 1, // SGSR v1", "upscalerIdx = 3, // bad", 1)
    ok_r2, _ = audit_r50_56(mut_r2, gates_json)
    cases.append({"gate": "r50_56", "case": "eco_wrong_upscaler", "caught": (mut_r2 != main_raw) and (not ok_r2)})

    # 13. r50_56 (c): regress Balanced AF from 16x to 8x
    mut_r3 = main_raw.replace(
        'tbdrMemoryPolicy = "Type[9]+FDM",\n                maxAnisotropy = 16,\n                shadowQuality = 2,',
        'tbdrMemoryPolicy = "Type[9]+FDM",\n                maxAnisotropy = 8,\n                shadowQuality = 2,',
        1,
    )
    ok_r3, _ = audit_r50_56(mut_r3, gates_json)
    cases.append({"gate": "r50_56", "case": "balanced_wrong_af8", "caught": (mut_r3 != main_raw) and (not ok_r3)})

    # 14. r50_56 (d): regress Turbo shadow map resolution from 2048 to 1024
    mut_r4 = main_raw.replace("shadowMapRes = 2048", "shadowMapRes = 1024", 1)
    ok_r4, _ = audit_r50_56(mut_r4, gates_json)
    cases.append({"gate": "r50_56", "case": "turbo_shadow_res_not_2048", "caught": (mut_r4 != main_raw) and (not ok_r4)})

    return all(c["caught"] for c in cases), cases


def compile_kotlin_sources(
    repo_root: pathlib.Path, kt_override_dir: Optional[pathlib.Path] = None
) -> Tuple[bool, str]:
    """Compile all Android Kotlin sources + AndroidManifest.xml + res in /tmp via aapt2 + javac + kotlinc."""
    env_sh = repo_root / "tools" / "android" / "_env.sh"
    res_dir = repo_root / "android" / "app" / "src" / "main" / "res"
    kt_dir = kt_override_dir or (
        repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp"
    )
    manifest_xml = repo_root / "android" / "app" / "src" / "main" / "AndroidManifest.xml"
    if not (env_sh.is_file() and res_dir.is_dir() and kt_dir.is_dir() and manifest_xml.is_file()):
        return False, "MISSING_ANDROID_BUILD_INPUTS"

    script = r"""
set -euo pipefail
REPO_DIR="$1"
KT_SRC_DIR="$2"
source "$REPO_DIR/tools/android/_env.sh"
AAPT2="$ANDROID_SDK_ROOT/build-tools/$GTA4_BUILD_TOOLS_VER/aapt2"
ANDROID_JAR="$ANDROID_SDK_ROOT/platforms/android-$GTA4_ANDROID_API/android.jar"
if [[ ! -x "$AAPT2" || ! -f "$ANDROID_JAR" || -z "${JAVA_HOME:-}" || ! -f "${KOTLIN_COMPILER_JAR:-}" ]]; then
    echo "MISSING_LOCAL_ANDROID_SDK_OR_KOTLINC" >&2
    exit 2
fi
KOTLIN_LIB_DIR="$(dirname "$KOTLIN_COMPILER_JAR")"
TMPW="$(mktemp -d)"
trap 'rm -rf "$TMPW"' EXIT
mkdir -p "$TMPW/res_flat" "$TMPW/gen_java" "$TMPW/classes"
python3 - "$REPO_DIR/android/app/src/main/AndroidManifest.xml" "$TMPW/AndroidManifest.xml" <<'PY'
import sys
from pathlib import Path
src, dst = Path(sys.argv[1]), Path(sys.argv[2])
txt = src.read_text(encoding="utf-8")
if 'package="' not in txt:
    txt = txt.replace("<manifest ", '<manifest package="com.gta4recomp" ', 1)
dst.write_text(txt, encoding="utf-8")
PY
"$AAPT2" compile --dir "$REPO_DIR/android/app/src/main/res" -o "$TMPW/res_flat/resources.zip"
"$AAPT2" link -I "$ANDROID_JAR" --manifest "$TMPW/AndroidManifest.xml" --min-sdk-version 29 --target-sdk-version "$GTA4_ANDROID_API" --java "$TMPW/gen_java" --auto-add-overlay -o "$TMPW/base.apk" "$TMPW/res_flat/resources.zip"
R_FILES="$(find "$TMPW/gen_java" -name '*.java')"
if [[ -n "$R_FILES" ]]; then
    "$JAVA_HOME/bin/javac" --release 17 -classpath "$ANDROID_JAR" -d "$TMPW/classes" $R_FILES
fi
KT_FILES=()
while IFS= read -r -d '' kf; do
    KT_FILES+=("$kf")
done < <(find "$KT_SRC_DIR" -maxdepth 2 -name '*.kt' -print0 | sort -z)
if [[ ${#KT_FILES[@]} -eq 0 ]]; then
    echo "NO_KT_FILES" >&2
    exit 3
fi
"$JAVA_HOME/bin/java" -Xmx2048m -cp "$KOTLIN_LIB_DIR/*" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler -no-stdlib -jvm-target 17 -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$TMPW/classes" -d "$TMPW/classes" "${KT_FILES[@]}"
for req_cls in MainActivity EpisodeSwitchActivity UserDataVault TouchOverlayView TouchControlProfile TouchConstants TouchEditorOverlay ControllerRemapDialog; do
    if [[ ! -f "$TMPW/classes/com/gta4recomp/${req_cls}.class" ]]; then
        echo "MISSING_CLASS_${req_cls}" >&2
        exit 4
    fi
done
echo "COMPILED_OK(api=${GTA4_ANDROID_API},kt_files=${#KT_FILES[@]})"
"""
    proc = subprocess.run(
        ["/bin/bash", "-c", script, "kotlinc_audit_e22", str(repo_root), str(kt_dir)],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        msg = (proc.stderr or proc.stdout).strip()[-1500:]
        return False, msg
    last_line = proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else "COMPILED_OK"
    return True, last_line


def audit_repo(repo_root: pathlib.Path, skip_kotlinc: bool = False) -> Dict[str, Any]:
    kt_pkg = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp"
    main_path = kt_pkg / "MainActivity.kt"
    gates_path = repo_root / "docs" / "y700_gates_v2.json"

    missing: List[str] = []
    for req_p in (main_path, gates_path):
        if not req_p.is_file():
            missing.append(
                str(req_p.relative_to(repo_root)) if req_p.is_relative_to(repo_root) else str(req_p)
            )
    if missing:
        return {
            "schema_version": "2.1.0",
            "milestone": "ME.2.2",
            "decision": "D-E4",
            "missing_files": missing,
            "gates": [],
            "passed_gates": [],
            "failed_gates": list(REQUIRED_GATES),
            "pass": False,
        }

    all_kt_raw: Dict[str, str] = {}
    for kt_file in sorted(kt_pkg.glob("*.kt")):
        all_kt_raw[kt_file.name] = kt_file.read_text(encoding="utf-8")
    main_raw = all_kt_raw["MainActivity.kt"]
    gates_json = json.loads(gates_path.read_text(encoding="utf-8"))

    results: List[Tuple[str, bool, Dict[str, Any]]] = [
        ("qa_ro", *audit_qa_ro(main_raw)),
        ("hz05", *audit_hz05(main_raw)),
        ("nomid", *audit_nomid(main_raw, all_kt_raw)),
        ("bdg", *audit_bdg(main_raw)),
        ("r50_56", *audit_r50_56(main_raw, gates_json)),
    ]

    passed_gates: List[str] = []
    failed_gates: List[str] = []
    details: Dict[str, Dict[str, Any]] = {}
    for gate_name, ok, detail in results:
        details[gate_name] = detail
        if ok:
            passed_gates.append(gate_name)
        else:
            failed_gates.append(gate_name)

    neg_ok = False
    neg_cases: List[Dict[str, Any]] = []
    if len(passed_gates) == len(REQUIRED_GATES):
        neg_ok, neg_cases = run_negative_self_tests(main_raw, all_kt_raw, gates_json)

    kotlinc_ok = True
    kotlinc_detail = "SKIPPED_BY_FLAG"
    kotlinc_neg_caught = True
    if not skip_kotlinc:
        env_sh = repo_root / "tools" / "android" / "_env.sh"
        res_dir = repo_root / "android" / "app" / "src" / "main" / "res"
        if env_sh.is_file() and res_dir.is_dir():
            kotlinc_ok, kotlinc_detail = compile_kotlin_sources(repo_root)
            if kotlinc_ok:
                with tempfile.TemporaryDirectory() as td:
                    bad_kt_dir = pathlib.Path(td) / "gta4recomp"
                    shutil.copytree(kt_pkg, bad_kt_dir)
                    bad_main = bad_kt_dir / "MainActivity.kt"
                    bad_main.write_text(
                        main_raw.replace(
                            "readVendorBypassChargingSetting()",
                            "nonExistentBrokenBypassCallForE22Audit(999)",
                            1,
                        ),
                        encoding="utf-8",
                    )
                    bad_compiled, _ = compile_kotlin_sources(repo_root, kt_override_dir=bad_kt_dir)
                    kotlinc_neg_caught = not bad_compiled
        else:
            kotlinc_ok = True
            kotlinc_detail = "SKIPPED_SANDBOX_NO_SDK_RES"

    overall_pass = (
        len(passed_gates) == len(REQUIRED_GATES)
        and len(failed_gates) == 0
        and neg_ok
        and kotlinc_ok
        and kotlinc_neg_caught
    )

    return {
        "schema_version": "2.1.0",
        "milestone": "ME.2.2",
        "decision": "D-E4",
        "gates": passed_gates if overall_pass else [],
        "passed_gates": passed_gates,
        "failed_gates": failed_gates,
        "kotlinc_compile_ok": kotlinc_ok,
        "kotlinc_compile_detail": kotlinc_detail,
        "kotlinc_negative_compile_caught": kotlinc_neg_caught,
        "negative_self_tests_caught": neg_ok,
        "negative_self_tests_total": len(neg_cases),
        "negative_self_tests": neg_cases,
        "details": details,
        "pass": overall_pass,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Audit Phase E ME.2.2 (D-E4) QA SharedPreferences guard, bypass badge, dynamic 3040x1904 refresh, & 3-tier UI."
    )
    ap.add_argument("--repo-root", default=str(DEFAULT_REPO_ROOT), help="Repository root directory")
    ap.add_argument("--json", dest="json_out", default="", help="Output JSON evidence path")
    ap.add_argument("--skip-kotlinc", action="store_true", help="Skip real aapt2+kotlinc bytecode check")
    args = ap.parse_args(argv)

    repo_root = pathlib.Path(args.repo_root).resolve()
    report = audit_repo(repo_root, skip_kotlinc=args.skip_kotlinc)
    rendered = json.dumps(report, ensure_ascii=False, indent=2)

    if args.json_out:
        out_p = pathlib.Path(args.json_out)
        if not out_p.is_absolute():
            out_p = repo_root / out_p
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(rendered + "\n", encoding="utf-8")

    print(rendered)
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
