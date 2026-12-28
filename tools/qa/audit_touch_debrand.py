#!/usr/bin/env python3
"""
tools/qa/audit_touch_debrand.py

Phase D (MD.2.1 / D-D5, D-D6, D-D7, D-D8) Touch Ergonomics, Direct 3x4 Phone Keypad,
Weapon & 23-Station Radio Wheels, 6 Minigame Overlays, Top-of-onCreate Prefs Migration,
Isolated `:switch` Episode Switcher, and Vault `.tmp.<digits>`/`.bak*` Hygiene Auditor.

Pure Python 3 stdlib only (zero third-party dependencies).

Audits all 7 required gates:
  1. inset_ge_28px
  2. keypad_3x4
  3. wheels_23radio
  4. minigames_6
  5. prefs_top_migrate
  6. switch_proc
  7. ignore_tmp_bak

Only appends a gate to `"gates"` when its check genuinely passes; sets `"pass": true`
iff all 7 required gates (plus Kotlin compile check & negative self-tests) pass.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]

REQUIRED_GATES: Tuple[str, ...] = (
    "inset_ge_28px",
    "keypad_3x4",
    "wheels_23radio",
    "minigames_6",
    "prefs_top_migrate",
    "switch_proc",
    "ignore_tmp_bak",
)

CANONICAL_23_RADIO_STATIONS: Tuple[str, ...] = (
    "The Beat 102.7",
    "The Classics 104.1",
    "Electro-Choc",
    "Fusion FM",
    "IF99 - International Funk",
    "JNR - Jazz Nation Radio 108.5",
    "The Journey",
    "K109 The Studio",
    "L.C.H.C. - Liberty City Hardcore",
    "Liberty Rock Radio 97.8",
    "Massive B Soundsystem 96.9",
    "PLR - Public Liberty Radio",
    "Radio Broker",
    "San Juan Sounds",
    "Tuff Gong Radio",
    "The Vibe 98.8",
    "Vladivostok FM",
    "WKTT - We Know The Truth",
    "Integrity 2.0",
    "Independence FM",
    "Self-Actualization FM",
    "Vice City FM",
    "RamJam FM",
)

EXPECTED_KEYPAD_KEYS: List[str] = [
    "1", "2", "3",
    "4", "5", "6",
    "7", "8", "9",
    "*", "0", "#",
]

EXPECTED_MINIGAMES: Dict[str, int] = {
    "MINIGAME_NONE": 0,
    "MINIGAME_BOWLING": 1,
    "MINIGAME_POOL": 2,
    "MINIGAME_DARTS": 3,
    "MINIGAME_GOLF": 4,
    "MINIGAME_ARM_WRESTLING": 5,
    "MINIGAME_CLUB_DANCE": 6,
}

ANDROID_NS = "{http://schemas.android.com/apk/res/android}"


def strip_kotlin_comments(src: str) -> str:
    """Strip /* ... */ and // ... comments while preserving string literals."""
    out: List[str] = []
    i = 0
    n = len(src)
    in_str = False
    in_triple = False
    while i < n:
        if not in_str and not in_triple:
            if src.startswith('"""', i):
                in_triple = True
                out.append('"""')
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
                    break
                # Preserve line count with newlines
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
                out.append('"""')
                i += 3
            else:
                out.append(src[i])
                i += 1
        else:
            if src[i] == "\\" and i + 1 < n:
                out.append(src[i : i + 2])
                i += 2
            elif src[i] == '"':
                in_str = False
                out.append('"')
                i += 1
            else:
                out.append(src[i])
                i += 1
    return "".join(out)


def extract_brace_block(src: str, anchor: str) -> str:
    idx = src.find(anchor)
    if idx < 0:
        return ""
    brace_open = src.find("{", idx)
    if brace_open < 0:
        return ""
    depth = 0
    in_str = False
    i = brace_open
    n = len(src)
    while i < n:
        ch = src[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_str = False
        else:
            if ch == '"':
                in_str = True
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return src[idx : i + 1]
        i += 1
    return ""


def _clamp_rect(
    left: float, top: float, right: float, bottom: float, w: float, h: float, ins: float
) -> Tuple[float, float, float, float]:
    rw = right - left
    rh = bottom - top
    if left < ins:
        left = ins
        right = min(ins + rw, w - ins)
    elif right > w - ins:
        right = w - ins
        left = max(w - ins - rw, ins)
    if top < ins:
        top = ins
        bottom = min(ins + rh, h - ins)
    elif bottom > h - ins:
        bottom = h - ins
        top = max(h - ins - rh, ins)
    return left, top, right, bottom


def _rect_clips_rounded_corner(
    left: float, top: float, right: float, bottom: float, w: float, h: float, radius: float
) -> bool:
    corners = (
        (radius, radius, left, top, -1, -1),
        (w - radius, radius, right, top, 1, -1),
        (radius, h - radius, left, bottom, -1, 1),
        (w - radius, h - radius, right, bottom, 1, 1),
    )
    for cx, cy, px, py, sx, sy in corners:
        dx = (px - cx) * sx
        dy = (py - cy) * sy
        if dx > 0.0 and dy > 0.0 and math.hypot(dx, dy) > radius - 1e-4:
            return True
    return False


def audit_inset_ge_28px(cfg_raw: str, ov_raw: str) -> Tuple[bool, Dict[str, Any]]:
    cfg = strip_kotlin_comments(cfg_raw)
    ov = strip_kotlin_comments(ov_raw)

    m_const = re.search(r"const\s+val\s+MIN_SAFE_CORNER_INSET_PX\s*=\s*(\d+)", cfg)
    min_inset_val = int(m_const.group(1)) if m_const else -1

    setter_body = extract_brace_block(ov, "fun setSafeCornerInsetPx")
    has_setter_clamp = bool(
        setter_body
        and re.search(
            r"coerceAtLeast\(\s*(?:TouchConstants\.MIN_SAFE_CORNER_INSET_PX|2[89]|[3-9]\d)\s*\)",
            setter_body,
        )
    )

    m_default_field = re.search(
        r"var\s+safeCornerInsetPx\s*(?::\s*Int)?\s*=\s*(TouchConstants\.MIN_SAFE_CORNER_INSET_PX|\d+)",
        ov,
    )
    default_field_ok = False
    if m_default_field:
        tok = m_default_field.group(1)
        default_field_ok = (
            tok == "TouchConstants.MIN_SAFE_CORNER_INSET_PX" and min_inset_val >= 28
        ) or (tok.isdigit() and int(tok) >= 28)

    clamp_fn = extract_brace_block(ov, "private fun clampRectToSafeCorners")
    has_4edge_clamp = bool(
        clamp_fn
        and "r.left < ins" in clamp_fn
        and "r.right > w - ins" in clamp_fn
        and "r.top < ins" in clamp_fn
        and "r.bottom > h - ins" in clamp_fn
    )

    btn_rect_fn = extract_brace_block(ov, "private fun computeButtonRect")
    static_rect_fn = extract_brace_block(ov, "private fun updateStaticRects")
    has_btn_clamp = "clampRectToSafeCorners(out, w, h)" in btn_rect_fn
    static_clamp_calls = static_rect_fn.count("clampRectToSafeCorners(")
    has_stick_safe_inset = "r + effectiveSafeInset(w, h)" in ov

    # Geometric simulation at Y700 3040x1904 (r=22px) across parsed TouchButtonSpec entries
    w, h = 3040.0, 1904.0
    ins = float(max(min_inset_val, 0))
    spec_matches = re.findall(
        r'TouchButtonSpec\(\s*"([^"]+)"\s*,\s*"[^"]*"\s*,\s*([^,]+)\s*,\s*([0-9.]+)f\s*,\s*([0-9.]+)f.*?TouchShape\.([A-Z]+)',
        cfg,
        flags=re.DOTALL,
    )
    corner_clips = 0
    min_observed_inset = 9999.0
    for _btn_id, nx_expr, ny_s, scale_s, shape in spec_matches:
        m_num = re.search(r"([0-9.]+)f", nx_expr)
        nx_base = float(m_num.group(1)) if m_num else 0.5
        ny = float(ny_s)
        scale = float(scale_s)
        for mirrored in (False, True):
            nx = min(max(1.0 - nx_base, 0.05), 0.95) if mirrored else nx_base
            base = 26.0 * 2.125 * scale
            cx, cy = nx * w, ny * h
            if shape == "PILL":
                hw, hh = base * 1.32, base * 0.72
            elif shape == "PEDAL":
                hw, hh = base * 0.90, base * 1.65
            elif shape == "SLIDER":
                hw, hh = base * 0.65, base * 2.00
            else:
                hw, hh = base, base
            l, t, r, b = cx - hw, cy - hh, cx + hw, cy + hh
            if has_4edge_clamp and has_btn_clamp and ins > 0:
                l, t, r, b = _clamp_rect(l, t, r, b, w, h, ins)
            edge_dist = min(l, t, w - r, h - b)
            min_observed_inset = min(min_observed_inset, edge_dist)
            if edge_dist < 28.0 - 1e-4 or _rect_clips_rounded_corner(l, t, r, b, w, h, 22.0):
                corner_clips += 1

    ok = (
        min_inset_val >= 28
        and default_field_ok
        and has_setter_clamp
        and has_4edge_clamp
        and has_btn_clamp
        and static_clamp_calls >= 10
        and has_stick_safe_inset
        and len(spec_matches) >= 30
        and corner_clips == 0
        and min_observed_inset >= 28.0
    )
    return ok, {
        "min_safe_corner_inset_px": min_inset_val,
        "default_field_ok": default_field_ok,
        "has_setter_clamp": has_setter_clamp,
        "has_4edge_clamp": has_4edge_clamp,
        "has_btn_clamp": has_btn_clamp,
        "static_clamp_calls": static_clamp_calls,
        "has_stick_safe_inset": has_stick_safe_inset,
        "simulated_buttons": len(spec_matches),
        "corner_22px_clips": corner_clips,
        "min_observed_inset_px": round(min_observed_inset, 2),
    }


def audit_keypad_3x4(cfg_raw: str, ov_raw: str) -> Tuple[bool, Dict[str, Any]]:
    cfg = strip_kotlin_comments(cfg_raw)
    ov = strip_kotlin_comments(ov_raw)

    m_rows = re.search(r"const\s+val\s+PHONE_KEYPAD_ROWS\s*=\s*(\d+)", cfg)
    m_cols = re.search(r"const\s+val\s+PHONE_KEYPAD_COLS\s*=\s*(\d+)", cfg)
    rows = int(m_rows.group(1)) if m_rows else 0
    cols = int(m_cols.group(1)) if m_cols else 0

    m_keys = re.search(r"PHONE_KEYPAD_KEYS\s*(?::[^=]+)?=\s*listOf\(([^)]+)\)", cfg, re.DOTALL)
    keys = re.findall(r'"([^"]+)"', m_keys.group(1)) if m_keys else []

    macro_fn = extract_brace_block(cfg, "fun buildPhoneKeypadMacroSteps")
    macro_steps_ok = bool(
        macro_fn
        and "XINPUT_DPAD_DOWN" in macro_fn
        and "XINPUT_DPAD_UP" in macro_fn
        and "XINPUT_DPAD_RIGHT" in macro_fn
        and "XINPUT_DPAD_LEFT" in macro_fn
        and "XINPUT_A" in macro_fn
    )

    touch_guard_ok = False
    for m in re.finditer(
        r"if\s*\(\s*ctx\.state\s*==\s*TouchConstants\.CTX_PHONE_OR_CAMERA\s*&&\s*!ctx\.isPhoneCamera\s*\)",
        ov,
    ):
        blk = extract_brace_block(ov[m.start() :], "if")
        if "handlePhoneKeypadTap(" in blk and "phoneKeypadPanelRect.contains(" in blk:
            touch_guard_ok = True
            break

    draw_guard_ok = bool(
        re.search(
            r"if\s*\(\s*ctx\.state\s*==\s*TouchConstants\.CTX_PHONE_OR_CAMERA\s*&&\s*!ctx\.isPhoneCamera\s*\)\s*\{\s*"
            r"drawPhoneKeypad3x4\(",
            ov,
            re.DOTALL,
        )
    )
    state5_guard_ok = touch_guard_ok and draw_guard_ok
    tap_fn = extract_brace_block(ov, "private fun handlePhoneKeypadTap")
    draw_fn = extract_brace_block(ov, "private fun drawPhoneKeypad3x4")
    seq_queue_fn = extract_brace_block(ov, "private fun stepMacroQueue")

    tap_wires_cursor_and_actions = bool(
        tap_fn
        and "buildPhoneKeypadMacroSteps(" in tap_fn
        and "phoneKeypadCursorRow" in tap_fn
        and "phoneKeypadCursorCol" in tap_fn
        and "enqueueMacroButtonStep(" in tap_fn
        and "TouchConstants.XINPUT_X" in tap_fn
        and "TouchConstants.XINPUT_B" in tap_fn
        and "TouchConstants.XINPUT_A" in tap_fn
    )
    seq_gap_ok = bool(
        seq_queue_fn
        and "macroStepActiveUntilMs" in seq_queue_fn
        and "macroStepGapUntilMs" in seq_queue_fn
    )
    draw_ok = bool(draw_fn and "PHONE_KEYPAD_KEYS" in draw_fn and "phoneKeypadCellRects" in draw_fn)

    ok = (
        rows == 4
        and cols == 3
        and keys == EXPECTED_KEYPAD_KEYS
        and macro_steps_ok
        and state5_guard_ok
        and tap_wires_cursor_and_actions
        and seq_gap_ok
        and draw_ok
    )
    return ok, {
        "grid_shape": f"{cols}x{rows}",
        "keys": keys,
        "macro_steps_ok": macro_steps_ok,
        "state5_non_camera_guard_ok": state5_guard_ok,
        "tap_wires_cursor_and_actions": tap_wires_cursor_and_actions,
        "sequential_gap_queue_ok": seq_gap_ok,
        "draw_ok": draw_ok,
    }


def audit_wheels_23radio(cfg_raw: str, ov_raw: str) -> Tuple[bool, Dict[str, Any]]:
    cfg = strip_kotlin_comments(cfg_raw)
    ov = strip_kotlin_comments(ov_raw)

    station_matches = re.findall(
        r'RadioStationSpec\(\s*(\d+)\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\)',
        cfg,
    )
    parsed_indices = [int(m[0]) for m in station_matches]
    parsed_names = tuple(m[1] for m in station_matches)

    m_off = re.search(r"const\s+val\s+RADIO_OFF_INDEX\s*=\s*(\d+)", cfg)
    m_slots = re.search(r"const\s+val\s+RADIO_WHEEL_SLOT_COUNT\s*=\s*(\d+)", cfg)
    radio_off_idx = int(m_off.group(1)) if m_off else -1
    wheel_slot_count = int(m_slots.group(1)) if m_slots else -1

    wpn_matches = re.findall(
        r'WeaponWheelSlotSpec\(\s*(\d+)\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*([A-Z0-9_]+)\s*\)',
        cfg,
    )

    presets_have_wheels = (
        'TouchActionSpec.macro("WEAPON_WHEEL")' in cfg
        and 'TouchActionSpec.macro("RADIO_WHEEL")' in cfg
    )

    hit_fn = extract_brace_block(ov, "private fun hitTestRadialWheel")
    sel_radio_fn = extract_brace_block(ov, "private fun selectRadioWheelSlot")
    draw_wpn_fn = extract_brace_block(ov, "private fun drawWeaponWheel")
    draw_rad_fn = extract_brace_block(ov, "private fun drawRadioWheel23")

    radial_hit_ok = bool(hit_fn and "atan2(" in hit_fn and "360f / wedgeCount" in hit_fn)
    radio_switch_ok = bool(
        sel_radio_fn
        and "RADIO_OFF_INDEX" in sel_radio_fn
        and "XINPUT_DPAD_DOWN" in sel_radio_fn
        and "XINPUT_DPAD_RIGHT" in sel_radio_fn
        and "XINPUT_DPAD_LEFT" in sel_radio_fn
        and "enqueueMacroButtonStep(" in sel_radio_fn
    )
    hold_dispatch_ok = (
        '"WEAPON_WHEEL"' in ov
        and '"RADIO_WHEEL"' in ov
        and "openWeaponWheel(" in ov
        and "openRadioWheel(" in ov
        and bool(draw_wpn_fn)
        and bool(draw_rad_fn)
    )

    ok = (
        len(station_matches) == 23
        and parsed_indices == list(range(23))
        and parsed_names == CANONICAL_23_RADIO_STATIONS
        and radio_off_idx == 23
        and wheel_slot_count == 24
        and len(wpn_matches) == 9
        and presets_have_wheels
        and radial_hit_ok
        and radio_switch_ok
        and hold_dispatch_ok
    )
    return ok, {
        "radio_stations_count": len(station_matches),
        "canonical_23_exact_match": parsed_names == CANONICAL_23_RADIO_STATIONS,
        "radio_off_index": radio_off_idx,
        "radio_wheel_total_wedges": wheel_slot_count,
        "weapon_wheel_categories": len(wpn_matches),
        "presets_have_wheels": presets_have_wheels,
        "radial_hit_ok": radial_hit_ok,
        "radio_switch_ok": radio_switch_ok,
        "hold_dispatch_ok": hold_dispatch_ok,
    }


def audit_minigames_6(cfg_raw: str, ov_raw: str) -> Tuple[bool, Dict[str, Any]]:
    cfg = strip_kotlin_comments(cfg_raw)
    ov = strip_kotlin_comments(ov_raw)

    constants_ok = True
    found_consts: Dict[str, int] = {}
    for name, expected_val in EXPECTED_MINIGAMES.items():
        m = re.search(rf"const\s+val\s+{name}\s*=\s*(\d+)", cfg)
        if not m or int(m.group(1)) != expected_val:
            constants_ok = False
        elif m:
            found_consts[name] = int(m.group(1))

    update_fn = extract_brace_block(cfg, "fun updateFromWord")
    bits_48_51_ok = bool(
        re.search(
            r"minigameId\s*=\s*\(\(\s*w\s+ushr\s+48\s*\)\s+and\s+0xFL\s*\)\.toInt\(\)",
            update_fn,
        )
    )
    # Verify low 48 bits (0..47) were not corrupted or shifted
    low48_preserved = all(
        pat in update_fn
        for pat in (
            "state = (w and 0xFL).toInt()",
            "episode = ((w ushr 4) and 0x3L).toInt()",
            "isPhoneCamera = ((w ushr 11) and 1L) != 0L",
            "weaponSlot = ((w ushr 20) and 0xFL).toInt()",
            "weaponId = ((w ushr 24) and 0xFFL).toInt()",
            "ownedSlotsMask = ((w ushr 32) and 0xFFFFL).toInt()",
        )
    )

    has_val_or_var_prop = bool(re.search(r"\b(?:val|var)\s+minigameId\s*:\s*Int\b", cfg))

    active_fn = extract_brace_block(ov, "private fun isMinigameOverlayActive")
    static_fn = extract_brace_block(ov, "private fun updateStaticRects")
    down_fn = extract_brace_block(ov, "private fun handleMinigameTouchDown")
    move_fn = extract_brace_block(ov, "private fun handleMinigameTouchMove")
    draw_fn = extract_brace_block(ov, "private fun drawMinigameOverlay")

    active_range_ok = (
        "ctx.minigameId in TouchConstants.MINIGAME_BOWLING..TouchConstants.MINIGAME_CLUB_DANCE"
        in active_fn
    )
    six_names = (
        "MINIGAME_BOWLING",
        "MINIGAME_POOL",
        "MINIGAME_DARTS",
        "MINIGAME_GOLF",
        "MINIGAME_ARM_WRESTLING",
        "MINIGAME_CLUB_DANCE",
    )
    static_all_6 = all(n in static_fn for n in six_names)
    down_all_6 = all(n in down_fn for n in six_names)
    draw_all_6 = all(n in draw_fn for n in six_names)
    move_gestures_ok = all(
        n in move_fn
        for n in (
            "MINIGAME_BOWLING",
            "MINIGAME_POOL",
            "MINIGAME_DARTS",
            "MINIGAME_GOLF",
            "MINIGAME_ARM_WRESTLING",
        )
    )
    lane_b_wired = "isMinigameOverlayActive()" in extract_brace_block(ov, "private fun emitLaneBState")

    ok = (
        constants_ok
        and bits_48_51_ok
        and low48_preserved
        and has_val_or_var_prop
        and active_range_ok
        and static_all_6
        and down_all_6
        and draw_all_6
        and move_gestures_ok
        and lane_b_wired
    )
    return ok, {
        "constants": found_consts,
        "bits_48_51_ok": bits_48_51_ok,
        "low48_preserved": low48_preserved,
        "has_minigame_id_property": has_val_or_var_prop,
        "active_range_1_to_6_ok": active_range_ok,
        "static_rects_all_6": static_all_6,
        "touch_down_all_6": down_all_6,
        "draw_all_6": draw_all_6,
        "move_gestures_ok": move_gestures_ok,
        "lane_b_wired": lane_b_wired,
    }


def audit_prefs_top_migrate(vault_raw: str) -> Tuple[bool, Dict[str, Any]]:
    vault = strip_kotlin_comments(vault_raw)

    legacy_expected = "gta4_recomp_" + "rp6_prefs"
    stale_alsoft = "alsoft_" + "rp6.conf"

    m_legacy = re.search(r'const\s+val\s+LEGACY_PREFS_NAME\s*=\s*"([^"]+)"', vault)
    m_y700 = re.search(r'const\s+val\s+Y700_PREFS_NAME\s*=\s*"([^"]+)"', vault)
    m_alsoft = re.search(r'const\s+val\s+ALSOFT_CONF_FILE_NAME\s*=\s*"([^"]+)"', vault)

    consts_ok = (
        bool(m_legacy and m_legacy.group(1) == legacy_expected)
        and bool(m_y700 and m_y700.group(1) == "gta4_recomp_y700_prefs")
        and bool(m_alsoft and m_alsoft.group(1) == "alsoft_y700.conf")
        and (stale_alsoft not in vault)
    )

    alsoft_helpers_ok = (
        "fun resolveAlsoftConfFile(" in vault
        and "fun writeAlsoftConf(" in vault
        and "fun readAlsoftConf(" in vault
        and "isAlsoftConfFileName(" in vault
    )

    mig_fn = extract_brace_block(vault, "fun migrateLegacyRp6PrefsIfNeeded")
    sig_ok = bool(
        re.search(
            r"fun\s+migrateLegacyRp6PrefsIfNeeded\(\s*context\s*:\s*Context\s*\)\s*:\s*SharedPreferences",
            mig_fn,
        )
    )
    all_6_types_ok = all(
        call in mig_fn
        for call in (
            "editor.putString(",
            "editor.putInt(",
            "editor.putLong(",
            "editor.putFloat(",
            "editor.putBoolean(",
            "editor.putStringSet(",
        )
    )
    sync_commit_ok = (
        "editor.commit()" in mig_fn
        and "editor.apply()" not in mig_fn
        and "deleteSharedPreferences" not in mig_fn
        and "legacyPrefs.edit()" not in mig_fn
    )
    idempotent_ok = (
        "getBoolean(PREFS_MIGRATED_MARKER_KEY, false)" in mig_fn
        and "editor.putBoolean(PREFS_MIGRATED_MARKER_KEY, true)" in mig_fn
    )

    ok = consts_ok and alsoft_helpers_ok and sig_ok and all_6_types_ok and sync_commit_ok and idempotent_ok
    return ok, {
        "constants_ok": consts_ok,
        "alsoft_y700_helpers_ok": alsoft_helpers_ok,
        "zero_stale_alsoft_conf": stale_alsoft not in vault,
        "signature_ok": sig_ok,
        "all_6_pref_types_migrated": all_6_types_ok,
        "synchronous_commit_and_legacy_intact": sync_commit_ok,
        "idempotent_marker_ok": idempotent_ok,
    }


def audit_switch_proc(manifest_raw: str, switch_raw: str) -> Tuple[bool, Dict[str, Any]]:
    try:
        root = ET.fromstring(manifest_raw)
    except Exception as exc:
        return False, {"error": f"AndroidManifest XML parse error: {exc}"}

    app = root.find("application")
    if app is None:
        return False, {"error": "AndroidManifest missing <application>"}

    switch_elem = None
    for act in app.findall("activity"):
        name = act.attrib.get(f"{ANDROID_NS}name", "")
        if name in (".EpisodeSwitchActivity", "com.gta4recomp.EpisodeSwitchActivity"):
            switch_elem = act
            break

    if switch_elem is None:
        return False, {"error": "EpisodeSwitchActivity not registered in AndroidManifest.xml"}

    proc_attr = switch_elem.attrib.get(f"{ANDROID_NS}process", "")
    exported_attr = switch_elem.attrib.get(f"{ANDROID_NS}exported", "")
    orient_attr = switch_elem.attrib.get(f"{ANDROID_NS}screenOrientation", "")
    theme_attr = switch_elem.attrib.get(f"{ANDROID_NS}theme", "")

    manifest_ok = (
        proc_attr == ":switch"
        and exported_attr == "false"
        and orient_attr == "sensorLandscape"
        and theme_attr == "@android:style/Theme.Black.NoTitleBar.Fullscreen"
    )

    sw = strip_kotlin_comments(switch_raw)
    m_poll = re.search(r"const\s+val\s+POLL_INTERVAL_MS\s*=\s*(\d+)L", sw)
    m_timeout = re.search(r"const\s+val\s+WAIT_TIMEOUT_MS\s*=\s*(\d+)L", sw)
    poll_ms = int(m_poll.group(1)) if m_poll else -1
    timeout_ms = int(m_timeout.group(1)) if m_timeout else -1

    kill_guard_ok = bool(
        re.search(r"oldPid\s*>\s*0\s*&&\s*oldPid\s*!=\s*(?:myPid|Process\.myPid\(\))", sw)
        and "Process.killProcess(oldPid)" in sw
    )
    proc_poll_ok = bool(
        re.search(r'File\("/proc/\$oldPid"\)\.exists\(\)', sw)
        and "Thread(" in sw
        and "Thread.sleep(POLL_INTERVAL_MS)" in sw
        and 5 <= poll_ms <= 25
        and 1000 <= timeout_ms <= 2400
    )
    episodes_ok = all(tok in sw for tok in ('"iv"', '"tlad"', '"tbogt"', '"episode_idx"', '"target_episode"'))
    relaunch_ok = (
        "Intent.FLAG_ACTIVITY_NEW_TASK" in sw
        and "Intent.FLAG_ACTIVITY_CLEAR_TASK" in sw
        and "com.gta4recomp.MainActivity" in sw
        and '"from_episode_switch"' in sw
        and '"userdata_profile"' in sw
        and '"gameDir"' in sw
        and '"qa_extra_"' in sw
        and "finish()" in sw
    )

    ok = manifest_ok and kill_guard_ok and proc_poll_ok and episodes_ok and relaunch_ok
    return ok, {
        "manifest_process": proc_attr,
        "manifest_exported": exported_attr,
        "manifest_orientation": orient_attr,
        "manifest_theme": theme_attr,
        "poll_interval_ms": poll_ms,
        "wait_timeout_ms": timeout_ms,
        "kill_guard_ok": kill_guard_ok,
        "proc_poll_ok": proc_poll_ok,
        "episodes_ok": episodes_ok,
        "relaunch_ok": relaunch_ok,
    }


def _load_vault_manifest_module(py_path: pathlib.Path) -> Any:
    spec = importlib.util.spec_from_file_location("userdata_vault_manifest_audited", str(py_path))
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to load {py_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def audit_ignore_tmp_bak(vault_raw: str, manifest_py_path: pathlib.Path) -> Tuple[bool, Dict[str, Any]]:
    if not manifest_py_path.is_file():
        return False, {"error": f"missing {manifest_py_path}"}

    vault = strip_kotlin_comments(vault_raw)
    m_kt_re = re.search(
        r'TRANSIENT_VAULT_FILE_REGEX\s*=\s*Regex\(\s*"""([^"]+)"""\s*,\s*RegexOption\.IGNORE_CASE\s*\)',
        vault,
    )
    ig_fn = extract_brace_block(vault, "fun isIgnoredVaultFile")
    if not m_kt_re or "TRANSIENT_VAULT_FILE_REGEX.containsMatchIn(name)" not in ig_fn:
        return False, {"error": "UserDataVault.kt missing TRANSIENT_VAULT_FILE_REGEX in isIgnoredVaultFile"}

    kt_transient_re = re.compile(m_kt_re.group(1), re.IGNORECASE)
    kt_alsoft_re = re.compile(r"^alsoft.*\.conf$", re.IGNORECASE)
    has_kt_alsoft = "isAlsoftConfFileName(name)" in ig_fn

    def kt_ignores(rel_path: str) -> bool:
        norm = rel_path.replace("\\", "/")
        name = norm.rsplit("/", 1)[-1]
        if name in ("VAULT_MANIFEST.json", "VAULT_VERIFY_LAST.json"):
            return True
        if has_kt_alsoft and kt_alsoft_re.match(name):
            return True
        return bool(kt_transient_re.search(name))

    try:
        uvm = _load_vault_manifest_module(manifest_py_path)
    except Exception as exc:
        return False, {"error": f"import failure: {exc}"}

    must_ignore = [
        "VAULT_MANIFEST.json",
        "VAULT_VERIFY_LAST.json",
        "launcher_prefs.json.tmp",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.tmp",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.tmp.0",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.tmp.48291",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak.1",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak.2",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak.3",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak.4",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400.bak.5",
        "alsoft_y700.conf",
    ]
    must_keep = [
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA400",
        "gta4_docs/Rockstar Games/GTA IV/Profiles/F0000001/SGTA414",
        "launcher_prefs.json",
        "touch_profiles/active_config.json",
        "gta4_writable/LocalAppData/Rockstar Games/GTA IV/User Music/my.bakery.mp3",
        "rogue.bin",
        "SGTA400.tmp.notdigits",
    ]

    kt_ignore_ok = all(kt_ignores(p) for p in must_ignore) and all(not kt_ignores(p) for p in must_keep)
    py_ignore_ok = all(uvm.is_ignored_rel_path(p) for p in must_ignore) and all(
        not uvm.is_ignored_rel_path(p) for p in must_keep
    )

    # Real filesystem verify_vault & parse_actual_list test
    fs_roundtrip_ok = False
    rogue_caught_ok = False
    with tempfile.TemporaryDirectory() as td:
        vdir = pathlib.Path(td) / "saves"
        save_dir = vdir / "gta4_docs" / "Rockstar Games" / "GTA IV" / "Profiles" / "F0000001"
        music_dir = vdir / "gta4_writable" / "LocalAppData" / "Rockstar Games" / "GTA IV" / "User Music"
        save_dir.mkdir(parents=True)
        music_dir.mkdir(parents=True)
        (save_dir / "SGTA400").write_bytes(b"canonical-save-0")
        (music_dir / "my.bakery.mp3").write_bytes(b"id3-audio-payload")
        (vdir / "launcher_prefs.json").write_text('{"gameDir":"/sdcard/Download/GTAIV"}\n', encoding="utf-8")

        manifest = uvm.build_manifest(vdir, profile="player", cert_sha256="b" * 64)

        # Inject rolling .bak.1..5, .bak, and atomic .tmp.<digits> files after manifest snapshot
        (save_dir / "SGTA400.tmp.99123").write_bytes(b"in-flight-atomic")
        (save_dir / "SGTA400.bak").write_bytes(b"legacy-bak")
        for idx in range(1, 6):
            (save_dir / f"SGTA400.bak.{idx}").write_bytes(f"rolling-bak-{idx}".encode("utf-8"))

        rep_clean = uvm.verify_vault(vdir, manifest)
        fs_roundtrip_ok = (
            bool(rep_clean.get("pass"))
            and rep_clean.get("files_total") == 3
            and rep_clean.get("matched") == 3
            and rep_clean.get("extra") == 0
        )

        # Now drop an untracked non-transient file -> must FAIL verification
        (vdir / "rogue.bin").write_bytes(b"untracked")
        rep_rogue = uvm.verify_vault(vdir, manifest)
        rogue_caught_ok = (not bool(rep_rogue.get("pass"))) and rep_rogue.get("extra") == 1

    ok = kt_ignore_ok and py_ignore_ok and fs_roundtrip_ok and rogue_caught_ok
    return ok, {
        "kt_ignore_matrix_ok": kt_ignore_ok,
        "py_ignore_matrix_ok": py_ignore_ok,
        "fs_tmp_digits_and_bak5_ignored": fs_roundtrip_ok,
        "fs_untracked_rogue_caught": rogue_caught_ok,
    }


def run_negative_self_tests(
    cfg_raw: str,
    ov_raw: str,
    vault_raw: str,
    manifest_raw: str,
    switch_raw: str,
    manifest_py_path: pathlib.Path,
) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    # 1. inset_ge_28px mutation: lower MIN_SAFE_CORNER_INSET_PX to 16
    mut_cfg_1 = cfg_raw.replace("MIN_SAFE_CORNER_INSET_PX = 28", "MIN_SAFE_CORNER_INSET_PX = 16", 1)
    ok1, _ = audit_inset_ge_28px(mut_cfg_1, ov_raw)
    cases.append({"gate": "inset_ge_28px", "caught": not ok1})

    # 2. keypad_3x4 mutation: drop '#' from 3x4 keypad
    mut_cfg_2 = cfg_raw.replace('"*"', '"X"', 1)
    ok2, _ = audit_keypad_3x4(mut_cfg_2, ov_raw)
    cases.append({"gate": "keypad_3x4", "caught": not ok2})

    # 3. wheels_23radio mutation: corrupt 23rd station name
    mut_cfg_3 = cfg_raw.replace('"RamJam FM"', '"Missing Station"', 1)
    ok3, _ = audit_wheels_23radio(mut_cfg_3, ov_raw)
    cases.append({"gate": "wheels_23radio", "caught": not ok3})

    # 4. minigames_6 mutation: wrong bit shift 44 instead of 48
    mut_cfg_4 = cfg_raw.replace("w ushr 48", "w ushr 44", 1)
    ok4, _ = audit_minigames_6(mut_cfg_4, ov_raw)
    cases.append({"gate": "minigames_6", "caught": not ok4})

    # 5. prefs_top_migrate mutation: async apply() instead of synchronous commit()
    mut_vault_5 = vault_raw.replace("val committed = editor.commit()", "val committed = true; editor.apply()", 1)
    ok5, _ = audit_prefs_top_migrate(mut_vault_5)
    cases.append({"gate": "prefs_top_migrate", "caught": not ok5})

    # 6. switch_proc mutation: exported="true" on :switch activity
    mut_man_6 = manifest_raw.replace('android:exported="false"', 'android:exported="true"', 1)
    ok6, _ = audit_switch_proc(mut_man_6, switch_raw)
    cases.append({"gate": "switch_proc", "caught": not ok6})

    # 7. ignore_tmp_bak mutation: sandbox userdata_vault_manifest.py that only ignores .tmp
    with tempfile.TemporaryDirectory() as td:
        bad_py = pathlib.Path(td) / "userdata_vault_manifest.py"
        orig_py = manifest_py_path.read_text(encoding="utf-8")
        bad_py.write_text(
            orig_py.replace(
                "bool(TRANSIENT_SUFFIX_RE.search(name))",
                'name.endswith(".tmp")',
                1,
            ),
            encoding="utf-8",
        )
        ok7, _ = audit_ignore_tmp_bak(vault_raw, bad_py)
    cases.append({"gate": "ignore_tmp_bak", "caught": not ok7})

    return all(c["caught"] for c in cases), cases


def run_optional_kotlin_compile_check(repo_root: pathlib.Path) -> Tuple[bool, str]:
    env_sh = repo_root / "tools" / "android" / "_env.sh"
    res_dir = repo_root / "android" / "app" / "src" / "main" / "res"
    kt_dir = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp"
    manifest_xml = repo_root / "android" / "app" / "src" / "main" / "AndroidManifest.xml"
    if not (env_sh.is_file() and res_dir.is_dir() and kt_dir.is_dir() and manifest_xml.is_file()):
        return True, "SKIPPED_SANDBOX_NO_RES"

    script = r"""
set -euo pipefail
source "$1/tools/android/_env.sh"
AAPT2="$ANDROID_SDK_ROOT/build-tools/$GTA4_BUILD_TOOLS_VER/aapt2"
ANDROID_JAR="$ANDROID_SDK_ROOT/platforms/android-$GTA4_ANDROID_API/android.jar"
if [[ ! -x "$AAPT2" || ! -f "$ANDROID_JAR" || -z "${JAVA_HOME:-}" || ! -f "${KOTLIN_COMPILER_JAR:-}" ]]; then
    echo "SKIPPED_NO_LOCAL_SDK"
    exit 0
fi
KOTLIN_LIB_DIR="$(dirname "$KOTLIN_COMPILER_JAR")"
TMPW="$(mktemp -d)"
trap 'rm -rf "$TMPW"' EXIT
mkdir -p "$TMPW/res_flat" "$TMPW/gen_java" "$TMPW/classes"
python3 - "$1/android/app/src/main/AndroidManifest.xml" "$TMPW/AndroidManifest.xml" <<'PY'
import sys
from pathlib import Path
src, dst = Path(sys.argv[1]), Path(sys.argv[2])
txt = src.read_text(encoding="utf-8")
if 'package="' not in txt:
    txt = txt.replace("<manifest ", '<manifest package="com.gta4recomp" ', 1)
dst.write_text(txt, encoding="utf-8")
PY
"$AAPT2" compile --dir "$1/android/app/src/main/res" -o "$TMPW/res_flat/resources.zip"
"$AAPT2" link -I "$ANDROID_JAR" --manifest "$TMPW/AndroidManifest.xml" --min-sdk-version 29 --target-sdk-version "$GTA4_ANDROID_API" --java "$TMPW/gen_java" --auto-add-overlay -o "$TMPW/base.apk" "$TMPW/res_flat/resources.zip"
R_FILES="$(find "$TMPW/gen_java" -name '*.java')"
if [[ -n "$R_FILES" ]]; then
    "$JAVA_HOME/bin/javac" --release 17 -classpath "$ANDROID_JAR" -d "$TMPW/classes" $R_FILES
fi
KT_FILES=()
while IFS= read -r -d '' kf; do
    KT_FILES+=("$kf")
done < <(find "$1/android/app/src/main/java/com/gta4recomp" -maxdepth 2 -name '*.kt' -print0 | sort -z)
"$JAVA_HOME/bin/java" -Xmx2048m -cp "$KOTLIN_LIB_DIR/*" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler -no-stdlib -jvm-target 17 -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$TMPW/classes" -d "$TMPW/classes" "${KT_FILES[@]}"
echo "COMPILED_OK"
"""
    proc = subprocess.run(
        ["/bin/bash", "-c", script, "kotlinc_check", str(repo_root)],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        msg = (proc.stderr or proc.stdout).strip()[-1200:]
        return False, msg
    return True, proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else "COMPILED_OK"


def audit_repo(repo_root: pathlib.Path, skip_kotlinc: bool = False) -> Dict[str, Any]:
    kt_pkg = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp"
    cfg_path = kt_pkg / "TouchControlConfig.kt"
    ov_path = kt_pkg / "TouchOverlayView.kt"
    vault_path = kt_pkg / "UserDataVault.kt"
    switch_path = kt_pkg / "EpisodeSwitchActivity.kt"
    manifest_path = repo_root / "android" / "app" / "src" / "main" / "AndroidManifest.xml"
    manifest_py_path = repo_root / "tools" / "qa" / "userdata_vault_manifest.py"

    required_paths = (cfg_path, ov_path, vault_path, switch_path, manifest_path, manifest_py_path)
    missing = [str(p.relative_to(repo_root)) for p in required_paths if not p.is_file()]
    if missing:
        return {
            "schema_version": "2.1.0",
            "milestone": "MD.2.1",
            "decisions": ["D-D5", "D-D6", "D-D7", "D-D8"],
            "missing_files": missing,
            "gates": [],
            "failed_gates": list(REQUIRED_GATES),
            "pass": False,
        }

    cfg_raw = cfg_path.read_text(encoding="utf-8")
    ov_raw = ov_path.read_text(encoding="utf-8")
    vault_raw = vault_path.read_text(encoding="utf-8")
    switch_raw = switch_path.read_text(encoding="utf-8")
    manifest_raw = manifest_path.read_text(encoding="utf-8")

    results: List[Tuple[str, bool, Dict[str, Any]]] = [
        ("inset_ge_28px", *audit_inset_ge_28px(cfg_raw, ov_raw)),
        ("keypad_3x4", *audit_keypad_3x4(cfg_raw, ov_raw)),
        ("wheels_23radio", *audit_wheels_23radio(cfg_raw, ov_raw)),
        ("minigames_6", *audit_minigames_6(cfg_raw, ov_raw)),
        ("prefs_top_migrate", *audit_prefs_top_migrate(vault_raw)),
        ("switch_proc", *audit_switch_proc(manifest_raw, switch_raw)),
        ("ignore_tmp_bak", *audit_ignore_tmp_bak(vault_raw, manifest_py_path)),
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

    neg_ok = True
    neg_cases: List[Dict[str, Any]] = []
    if len(passed_gates) == len(REQUIRED_GATES):
        neg_ok, neg_cases = run_negative_self_tests(
            cfg_raw, ov_raw, vault_raw, manifest_raw, switch_raw, manifest_py_path
        )

    kotlinc_ok = True
    kotlinc_detail = "SKIPPED"
    if not skip_kotlinc and len(passed_gates) == len(REQUIRED_GATES):
        kotlinc_ok, kotlinc_detail = run_optional_kotlin_compile_check(repo_root)

    overall_pass = (
        len(passed_gates) == len(REQUIRED_GATES)
        and len(failed_gates) == 0
        and neg_ok
        and kotlinc_ok
    )

    return {
        "schema_version": "2.1.0",
        "milestone": "MD.2.1",
        "decisions": ["D-D5", "D-D6", "D-D7", "D-D8"],
        "gates": passed_gates if overall_pass else [],
        "passed_gates": passed_gates,
        "failed_gates": failed_gates,
        "kotlinc_compile_ok": kotlinc_ok,
        "kotlinc_compile_detail": kotlinc_detail,
        "negative_self_tests_caught": neg_ok,
        "negative_self_tests": neg_cases,
        "details": details,
        "pass": overall_pass,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Audit Phase D MD.2.1 touch ergonomics, :switch, and vault debrand gates.")
    ap.add_argument("--repo-root", default=str(DEFAULT_REPO_ROOT), help="Repository root directory")
    ap.add_argument("--json", dest="json_out", default="", help="Output JSON evidence path")
    ap.add_argument("--skip-kotlinc", action="store_true", help="Skip optional aapt2+kotlinc bytecode check")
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
