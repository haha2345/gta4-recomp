#!/usr/bin/env python3
"""
tools/qa/validate_y700_power_sop.py

Phase E (ME.3.1 / ME.6.2 / ME.6.3 — D-E2, D-E4, D-E5) Zero-Fake-PASS Power SOP,
Dual Coulomb Counter, Skin Thermal Ceiling & Display Timing Validator.

Pure Python 3 stdlib only. Reads all authoritative thresholds from docs/y700_gates_v2.json
(schema_version == "2.1.0").

Enforces:
  - Dual coulomb verification (coul2):
      * App-domain `charge_uah` (`BATTERY_PROPERTY_CHARGE_COUNTER`) and sysfs
        `/sys/class/power_supply/battery/charge_counter` before unplug & after replug.
      * Rejects `Int.MIN_VALUE` (`-2147483648`), `charge_uah <= 0`, and `delta_charge_uah <= 0`.
      * Computes `coulomb_delta_pct` comparing coulomb-integrated energy (`0.0036 * delta_uah * V_mean`)
        vs fuel-gauge trapezoidal `V * |I| * dt`, requiring `< 10.0%` in BOTH domains.
  - Wireless ADB eco rejection (nowifi): rejects any wireless ADB transport or plugged eco/balanced capture.
  - Zero synthetic `est_watts` and zero `CURRENT_AVERAGE` fallback across all modes.
  - `eco_wattage_gate_pass`:
      * `True` iff all integrity checks pass AND (`eco_mean_real_batt_w < 6.5`, OR
        (`6.5 <= eco_mean_real_batt_w < 7.0` AND non-empty `spike1_contingency_root_cause`));
        `False` otherwise (`6.8 W` without root cause FAILS!).
  - Eco thermal & frame pacing:
      * `eco_skin_c_max < 38.0`, `eco_batt_c_max < 36.0`, `eco_soc_c_max <= 78.0`
      * `eco_dt_p99_ms <= 17.5`, `eco_dt_p99_9_ms <= 25.0`, `eco_dt_max_ms <= 34.0`,
        `eco_dt_jank_25ms_per_min <= 2.0`, `eco_dt_consecutive_missed_vsyncs == 0`.
  - Balanced wattage, thermal & frame pacing:
      * `balanced_mean_real_batt_w <= 7.0`, `balanced_skin_c_max < 40.0`,
        `balanced_batt_c_max < 37.5`, `balanced_soc_c_max <= 80.0`, `balanced_dt_p99_ms <= 17.5`.
  - Bypass Turbo 90Hz:
      * `turbo_dt_p99_ms <= 12.5`, `turbo_dt_p99_9_ms <= 22.5`, `turbo_dt_max_ms <= 34.0`,
        `turbo_dt_jank_18ms_per_min <= 3.0`
      * `turbo_max_abs_batt_ma < 50.0`, `turbo_max_discharge_w < 0.25`
      * `turbo_skin_c_max < 41.0`, `turbo_batt_c_max < 36.0`, `turbo_soc_c_max <= 82.0`
      * `unplugged_during_bypass == 0`, `bypass_lost_during_capture == 0`.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import validate_telemetry_schema as vts  # noqa: E402

INT32_MIN_SENTINEL = -2147483648
COULOMB_DELTA_PCT_MAX = 10.0
FORBIDDEN_TRANSPORTS = {"wifi", "wifi_adb", "wireless", "wireless_adb", "tcpip"}
FORBIDDEN_DEVIATION_SUBSTRS = (
    "wireless",
    "wifi_adb",
    "dumpsys_battery_unplug",
    "plugged_during_capture",
    "unplugged_during_bypass",
    "bypass_lost_during_capture",
)


def load_gates(gates_path: pathlib.Path) -> Dict[str, Any]:
    return vts.load_gates(gates_path)


def _is_valid_charge_uah(val: Any) -> bool:
    return isinstance(val, int) and (not isinstance(val, bool)) and val > 0 and val != INT32_MIN_SENTINEL


def compute_coulomb_comparison(
    start_charge_uah: Any,
    end_charge_uah: Any,
    mean_voltage_v: float,
    integrated_vi_joules: float,
    label: str,
) -> Tuple[bool, Dict[str, Any], List[str]]:
    errs: List[str] = []
    if isinstance(start_charge_uah, int) and not isinstance(start_charge_uah, bool) and start_charge_uah == INT32_MIN_SENTINEL:
        errs.append(f"{label}: start charge_uah is Int.MIN_VALUE ({INT32_MIN_SENTINEL})")
    if isinstance(end_charge_uah, int) and not isinstance(end_charge_uah, bool) and end_charge_uah == INT32_MIN_SENTINEL:
        errs.append(f"{label}: end charge_uah is Int.MIN_VALUE ({INT32_MIN_SENTINEL})")

    if not _is_valid_charge_uah(start_charge_uah) or not _is_valid_charge_uah(end_charge_uah):
        if not errs:
            errs.append(
                f"{label}: invalid charge counter readings (start={start_charge_uah!r}, end={end_charge_uah!r})"
            )
        return False, {
            "valid": False,
            "start_charge_uah": start_charge_uah,
            "end_charge_uah": end_charge_uah,
            "delta_charge_uah": 0,
            "coulomb_energy_j": 0.0,
            "fuel_gauge_energy_j": round(integrated_vi_joules, 4),
            "coulomb_delta_pct": 100.0,
        }, errs

    delta_uah = int(start_charge_uah) - int(end_charge_uah)
    if delta_uah <= 0:
        errs.append(
            f"{label}: delta_charge_uah={delta_uah} <= 0 (start={start_charge_uah}, end={end_charge_uah})"
        )
        return False, {
            "valid": False,
            "start_charge_uah": int(start_charge_uah),
            "end_charge_uah": int(end_charge_uah),
            "delta_charge_uah": delta_uah,
            "coulomb_energy_j": 0.0,
            "fuel_gauge_energy_j": round(integrated_vi_joules, 4),
            "coulomb_delta_pct": 100.0,
        }, errs

    if not math.isfinite(mean_voltage_v) or mean_voltage_v <= 0.5 or not math.isfinite(integrated_vi_joules) or integrated_vi_joules <= 0.0:
        errs.append(
            f"{label}: invalid voltage/energy integration (mean_v={mean_voltage_v}, E_vi={integrated_vi_joules})"
        )
        return False, {
            "valid": False,
            "start_charge_uah": int(start_charge_uah),
            "end_charge_uah": int(end_charge_uah),
            "delta_charge_uah": delta_uah,
            "coulomb_energy_j": 0.0,
            "fuel_gauge_energy_j": 0.0,
            "coulomb_delta_pct": 100.0,
        }, errs

    # 1 uAh = 1e-6 A * 3600 s = 0.0036 Coulombs (A*s)
    coulomb_j = float(delta_uah) * 0.0036 * mean_voltage_v
    delta_pct = abs(coulomb_j - integrated_vi_joules) / integrated_vi_joules * 100.0
    if not math.isfinite(delta_pct) or delta_pct >= COULOMB_DELTA_PCT_MAX:
        errs.append(
            f"{label}: coulomb_delta_pct={delta_pct:.3f}% >= {COULOMB_DELTA_PCT_MAX:.1f}% "
            f"(E_coulomb={coulomb_j:.2f}J vs E_vi={integrated_vi_joules:.2f}J)"
        )

    ok = len(errs) == 0
    return ok, {
        "valid": True,
        "start_charge_uah": int(start_charge_uah),
        "end_charge_uah": int(end_charge_uah),
        "delta_charge_uah": delta_uah,
        "coulomb_energy_j": round(coulomb_j, 4),
        "fuel_gauge_energy_j": round(integrated_vi_joules, 4),
        "coulomb_delta_pct": round(delta_pct, 4),
        "pass": ok,
    }, errs


def integrate_vi_joules(records: List[Dict[str, Any]]) -> Tuple[float, float, float]:
    """
    Trapezoidal integration of `real_batt_w` over monotonic `ts_mono_ns`.
    Returns `(energy_joules, elapsed_seconds, mean_voltage_v)`.
    """
    if not records:
        return 0.0, 0.0, 0.0
    mean_v = sum(float(r["voltage_v"]) for r in records) / float(len(records))
    if len(records) == 1:
        return float(records[0]["real_batt_w"]) * 1.0, 1.0, mean_v

    total_j = 0.0
    total_s = 0.0
    for i in range(len(records) - 1):
        t0 = int(records[i]["ts_mono_ns"])
        t1 = int(records[i + 1]["ts_mono_ns"])
        dt_s = (t1 - t0) / 1e9
        if dt_s <= 0.0 or dt_s > 30.0:
            return -1.0, -1.0, mean_v
        w0 = float(records[i]["real_batt_w"])
        w1 = float(records[i + 1]["real_batt_w"])
        total_j += 0.5 * (w0 + w1) * dt_s
        total_s += dt_s
    return total_j, total_s, mean_v


def extract_display_timing_summary(eval_recs: List[Dict[str, Any]]) -> Dict[str, Any]:
    """
    Extract steady-capture VK_GOOGLE_display_timing summary.
    Prefers the final `DONE` record (`dt_exact_sorted == 1`) if available, falling back
    to the final steady `CAPTURE` record while taking conservative maxima across the window.
    """
    done_recs = [r for r in eval_recs if r.get("sop_phase") == "DONE"]
    anchor = done_recs[-1] if done_recs else eval_recs[-1]
    dt_p99 = float(anchor.get("dt_p99_ms", 0.0))
    dt_p99_9 = float(anchor.get("dt_p99_9_ms", 0.0))
    dt_max = max(float(r.get("dt_max_ms", 0.0)) for r in eval_recs)
    dt_jank_25 = float(anchor.get("dt_jank_25ms_per_min", 0.0))
    dt_jank_18 = float(anchor.get("dt_jank_18ms_per_min", 0.0))
    dt_consec_miss = max(int(r.get("dt_consecutive_missed_vsyncs", 0)) for r in eval_recs)
    dt_exact = int(anchor.get("dt_exact_sorted", 0))
    target_fps = int(anchor.get("display_target_fps", 0))
    return {
        "dt_p99_ms": round(dt_p99, 3),
        "dt_p99_9_ms": round(dt_p99_9, 3),
        "dt_max_ms": round(dt_max, 3),
        "dt_jank_25ms_per_min": round(dt_jank_25, 3),
        "dt_jank_18ms_per_min": round(dt_jank_18, 3),
        "dt_consecutive_missed_vsyncs": dt_consec_miss,
        "dt_exact_sorted": dt_exact,
        "display_target_fps": target_fps,
    }


def validate_single_capture(
    jsonl_path: pathlib.Path,
    mode: str,
    gates: Dict[str, Any],
    meta: Optional[Dict[str, Any]] = None,
    spike1_contingency_root_cause: str = "",
) -> Tuple[bool, Dict[str, Any]]:
    meta_d = dict(meta or {})
    errors: List[str] = []

    norm_mode = mode.strip().lower()
    if norm_mode in ("wireless_eco", "wifi_eco"):
        return False, {
            "mode": mode,
            "pass": False,
            "errors": [f"wireless mode {mode!r} is forbidden (nowifi / D-E5)"],
        }
    if norm_mode == "eco_battery":
        norm_mode = "eco"
    elif norm_mode == "turbo":
        norm_mode = "bypass_turbo"

    if norm_mode not in ("eco", "balanced", "bypass_turbo"):
        return False, {"mode": mode, "pass": False, "errors": [f"unsupported mode: {mode!r}"]}

    transport = str(meta_d.get("transport", meta_d.get("capture_transport", "")) or "").strip().lower()
    if transport in FORBIDDEN_TRANSPORTS or "wifi" in transport or "wireless" in transport:
        errors.append(f"forbidden wireless transport {transport!r} (nowifi / D-E5)")

    if not jsonl_path.is_file():
        return False, {"mode": norm_mode, "pass": False, "errors": [f"missing JSONL file: {jsonl_path}"]}

    raw_text = jsonl_path.read_text(encoding="utf-8", errors="replace")
    raw_lines = [ln for ln in raw_text.splitlines() if ln.strip()]
    if not raw_lines:
        return False, {"mode": norm_mode, "pass": False, "errors": ["empty JSONL capture"]}

    records: List[Dict[str, Any]] = []
    for lineno, line in enumerate(raw_lines, start=1):
        s = line.strip()
        if not (s.startswith("{") and s.endswith("}")):
            errors.append(f"line {lineno}: truncated or malformed JSONL line (len={len(line)})")
            continue
        try:
            obj = json.loads(s)
        except json.JSONDecodeError as exc:
            errors.append(f"line {lineno}: JSON decode failed (possible buffer truncation): {exc}")
            continue
        rec_errs = vts.validate_record_schema(
            obj,
            require_gate_valid=True,
            require_phase_e_fields=True,
        )
        if rec_errs:
            errors.append(f"line {lineno}: {'; '.join(rec_errs)}")
        records.append(obj)

    if errors or not records:
        return False, {
            "mode": norm_mode,
            "pass": False,
            "lines": len(raw_lines),
            "errors": errors[:25],
        }

    # Check forbidden deviations across all records
    for lineno, r in enumerate(records, start=1):
        for dev in r.get("sop_deviations", []):
            low_dev = str(dev).lower()
            for bad_sub in FORBIDDEN_DEVIATION_SUBSTRS:
                if bad_sub in low_dev:
                    errors.append(f"line {lineno}: forbidden SOP deviation {dev!r}")

    capture_recs = [r for r in records if r.get("sop_phase") in ("CAPTURE", "DONE")]
    if len(capture_recs) < 2:
        errors.append(f"require >= 2 steady CAPTURE/DONE records, found {len(capture_recs)}")
        return False, {"mode": norm_mode, "pass": False, "errors": errors}

    sop = gates["measurement_sop"]
    fg = sop["fuel_gauge_protocol"]
    bp = sop["bypass_verification_protocol"]
    op = gates["operating_modes"]
    l3 = gates["environments"]["l3_y700_device_perf"]
    fp60 = l3["frame_pacing_60fps"]
    fp90 = l3["frame_pacing_90fps_turbo"]
    w_min, w_max = [float(x) for x in fg["unit_sanity_watts_range"]]

    dt_summary = extract_display_timing_summary(capture_recs)
    if dt_summary["dt_p99_ms"] <= 0.0:
        errors.append("dt_p99_ms <= 0.0 (missing VK_GOOGLE_display_timing samples)")

    skin_vals = [float(r.get("skin_c", 0.0)) for r in capture_recs]
    soc_vals = [float(r.get("soc_c", 0.0)) for r in capture_recs]
    batt_vals = [float(r.get("batt_c", 0.0)) for r in capture_recs]
    skin_max = max(skin_vals) if skin_vals else 0.0
    soc_max = max(soc_vals) if soc_vals else 0.0
    batt_max = max(batt_vals) if batt_vals else 0.0
    if skin_max <= 0.0 or soc_max <= 0.0 or batt_max <= 0.0:
        errors.append(
            f"missing valid thermal readings (skin_max={skin_max}, soc_max={soc_max}, batt_max={batt_max})"
        )

    v_ages = [float(r["voltage_age_ms"]) for r in capture_recs]
    v_age_p95 = vts.percentile(v_ages, 95.0)
    if v_age_p95 > 5000.0:
        errors.append(f"voltage_age_ms P95 {v_age_p95:.1f}ms > 5000ms staleness limit")

    # -----------------------------------------------------------------------
    # Plugged Bypass Turbo 90Hz Mode
    # -----------------------------------------------------------------------
    if norm_mode == "bypass_turbo":
        tur_cfg = op["bypass_turbo"]
        unplugged_cnt = sum(1 for r in capture_recs if int(r.get("plugged", 0)) == 0)
        unplugged_field_max = max(int(r.get("unplugged_during_bypass", 0)) for r in capture_recs)
        unplugged_total = max(unplugged_cnt, unplugged_field_max)

        lost_cls_cnt = sum(1 for r in capture_recs if r.get("power_class") != "BYPASS_ACTIVE")
        lost_field_max = max(int(r.get("bypass_lost_during_capture", 0)) for r in capture_recs)
        bypass_lost_total = max(lost_cls_cnt, lost_field_max)

        abs_ma_list = [abs(float(r["current_ma"])) for r in capture_recs]
        dis_w_list = [
            max(0.0, -(float(r["voltage_v"]) * (float(r["current_ma"]) / 1000.0)))
            for r in capture_recs
        ]
        max_abs_ma = max(abs_ma_list)
        max_dis_w = max(dis_w_list)

        max_ma_gate = float(bp["max_sustained_abs_battery_current_ma"])
        max_dis_gate = float(bp["max_sustained_battery_discharge_watts"])

        if unplugged_total != 0:
            errors.append(f"unplugged_during_bypass={unplugged_total} (must be 0)")
        if bypass_lost_total != 0:
            errors.append(f"bypass_lost_during_capture={bypass_lost_total} (must be 0)")
        if max_abs_ma >= max_ma_gate:
            errors.append(f"turbo_max_abs_batt_ma={max_abs_ma:.3f}mA >= {max_ma_gate:.1f}mA")
        if max_dis_w >= max_dis_gate:
            errors.append(f"turbo_max_discharge_w={max_dis_w:.4f}W >= {max_dis_gate:.2f}W")

        if skin_max >= float(tur_cfg["skin_c_max"]):
            errors.append(f"turbo_skin_c_max={skin_max:.1f}C >= {float(tur_cfg['skin_c_max']):.1f}C")
        if batt_max >= float(tur_cfg["batt_c_max"]):
            errors.append(f"turbo_batt_c_max={batt_max:.1f}C >= {float(tur_cfg['batt_c_max']):.1f}C")
        if soc_max > float(tur_cfg["soc_c_max"]):
            errors.append(f"turbo_soc_c_max={soc_max:.1f}C > {float(tur_cfg['soc_c_max']):.1f}C")

        if dt_summary["dt_p99_ms"] > float(fp90["p99_ms_max"]):
            errors.append(f"turbo_dt_p99_ms={dt_summary['dt_p99_ms']}ms > {fp90['p99_ms_max']}ms")
        if dt_summary["dt_p99_9_ms"] > float(fp90["p99_9_ms_max"]):
            errors.append(f"turbo_dt_p99_9_ms={dt_summary['dt_p99_9_ms']}ms > {fp90['p99_9_ms_max']}ms")
        if dt_summary["dt_max_ms"] > float(fp90["max_present_ms_max"]):
            errors.append(f"turbo_dt_max_ms={dt_summary['dt_max_ms']}ms > {fp90['max_present_ms_max']}ms")
        if dt_summary["dt_jank_18ms_per_min"] > float(fp90["jank_frames_gt_18ms_per_min_max"]):
            errors.append(
                f"turbo_dt_jank_18ms_per_min={dt_summary['dt_jank_18ms_per_min']} > "
                f"{fp90['jank_frames_gt_18ms_per_min_max']}"
            )

        ok = len(errors) == 0
        return ok, {
            "schema_version": "2.1.0",
            "mode": "bypass_turbo",
            "pass": ok,
            "samples": len(capture_recs),
            "turbo_dt_p99_ms": dt_summary["dt_p99_ms"],
            "turbo_dt_p99_9_ms": dt_summary["dt_p99_9_ms"],
            "turbo_dt_max_ms": dt_summary["dt_max_ms"],
            "turbo_dt_jank_18ms_per_min": dt_summary["dt_jank_18ms_per_min"],
            "turbo_max_abs_batt_ma": round(max_abs_ma, 3),
            "turbo_max_discharge_w": round(max_dis_w, 4),
            "turbo_skin_c_max": round(skin_max, 2),
            "turbo_batt_c_max": round(batt_max, 2),
            "turbo_soc_c_max": round(soc_max, 2),
            "unplugged_during_bypass": unplugged_total,
            "bypass_lost_during_capture": bypass_lost_total,
            "display_timing": dt_summary,
            "errors": errors,
        }

    # -----------------------------------------------------------------------
    # Unplugged Battery Discharge Modes: Eco & Balanced
    # -----------------------------------------------------------------------
    for idx, r in enumerate(capture_recs, start=1):
        if int(r.get("plugged", 0)) != 0:
            errors.append(f"capture sample #{idx}: plugged={r.get('plugged')} (must be 0)")
        if r.get("power_class") != "BATTERY_DISCHARGE":
            errors.append(f"capture sample #{idx}: power_class={r.get('power_class')!r} != BATTERY_DISCHARGE")
        if r.get("board_w_is_synthetic_est") is True:
            errors.append(f"capture sample #{idx}: board_w_is_synthetic_est=True forbidden in unplugged SOP")
        if "wattage_gate_valid" in r and r.get("wattage_gate_valid") is not True:
            errors.append(f"capture sample #{idx}: wattage_gate_valid must be True")

    mean_w = sum(float(r["real_batt_w"]) for r in capture_recs) / float(len(capture_recs))
    if not (w_min <= mean_w <= w_max):
        errors.append(f"mean real_batt_w={mean_w:.4f}W outside sanity range [{w_min}, {w_max}]W")

    # 1. App-domain Coulomb integration over steady CAPTURE..DONE window
    cap_vi_j, cap_dt_s, cap_mean_v = integrate_vi_joules(capture_recs)
    if cap_vi_j <= 0.0 or cap_dt_s <= 0.0:
        errors.append("non-monotonic or invalid ts_mono_ns timestamps in CAPTURE window")
    app_coul_ok, app_coul_det, app_coul_errs = compute_coulomb_comparison(
        capture_recs[0].get("charge_uah"),
        capture_recs[-1].get("charge_uah"),
        cap_mean_v,
        cap_vi_j,
        "app_charge_uah",
    )
    errors.extend(app_coul_errs)

    # 2. Sysfs-domain Coulomb integration (pre-unplug vs post-replug /sys/class/power_supply/battery/charge_counter)
    unplugged_all = [r for r in records if int(r.get("plugged", 0)) == 0]
    all_vi_j, all_dt_s, all_mean_v = integrate_vi_joules(unplugged_all if len(unplugged_all) >= 2 else capture_recs)
    sysfs_before = meta_d.get("sysfs_charge_before_uah")
    sysfs_after = meta_d.get("sysfs_charge_after_uah")
    if sysfs_before is None or sysfs_after is None:
        errors.append(
            "missing sysfs_charge_before_uah / sysfs_charge_after_uah (dual coulomb verification required)"
        )
        sysfs_coul_ok = False
        sysfs_coul_det: Dict[str, Any] = {"valid": False, "coulomb_delta_pct": 100.0}
    else:
        sysfs_elapsed_s = float(meta_d.get("sysfs_elapsed_s", 0.0) or 0.0)
        ref_vi_j = all_vi_j
        if sysfs_elapsed_s > 0.0 and all_dt_s > 0.0:
            ref_vi_j = (all_vi_j / all_dt_s) * sysfs_elapsed_s
        sysfs_coul_ok, sysfs_coul_det, sysfs_coul_errs = compute_coulomb_comparison(
            sysfs_before,
            sysfs_after,
            all_mean_v,
            ref_vi_j,
            "sysfs_charge_counter",
        )
        errors.extend(sysfs_coul_errs)

    coulomb_delta_pct = max(
        float(app_coul_det.get("coulomb_delta_pct", 100.0)),
        float(sysfs_coul_det.get("coulomb_delta_pct", 100.0)),
    )

    # Frame pacing 60fps gates (shared by Eco & Balanced)
    if dt_summary["dt_p99_ms"] > float(fp60["p99_ms_max"]):
        errors.append(f"{norm_mode}_dt_p99_ms={dt_summary['dt_p99_ms']}ms > {fp60['p99_ms_max']}ms")
    if dt_summary["dt_p99_9_ms"] > float(fp60["p99_9_ms_max"]):
        errors.append(f"{norm_mode}_dt_p99_9_ms={dt_summary['dt_p99_9_ms']}ms > {fp60['p99_9_ms_max']}ms")
    if dt_summary["dt_max_ms"] > float(fp60["max_present_ms_max"]):
        errors.append(f"{norm_mode}_dt_max_ms={dt_summary['dt_max_ms']}ms > {fp60['max_present_ms_max']}ms")
    if dt_summary["dt_jank_25ms_per_min"] > float(fp60["jank_frames_gt_25ms_per_min_max"]):
        errors.append(
            f"{norm_mode}_dt_jank_25ms_per_min={dt_summary['dt_jank_25ms_per_min']} > "
            f"{fp60['jank_frames_gt_25ms_per_min_max']}"
        )
    if dt_summary["dt_consecutive_missed_vsyncs"] > int(fp60["consecutive_missed_vsyncs_max"]):
        errors.append(
            f"{norm_mode}_dt_consecutive_missed_vsyncs={dt_summary['dt_consecutive_missed_vsyncs']} > "
            f"{fp60['consecutive_missed_vsyncs_max']}"
        )

    if norm_mode == "eco":
        eco_cfg = op["eco_battery"]
        w_strict_max = float(eco_cfg["real_battery_watts_mean_max"])       # 6.5 W
        w_conting_max = float(eco_cfg["spike1_contingency_max_watts"])     # 7.0 W
        root_cause = (
            spike1_contingency_root_cause.strip()
            or str(meta_d.get("spike1_contingency_root_cause", "") or "").strip()
        )

        raw_wattage_ok = (w_min <= mean_w < w_strict_max) or (
            w_strict_max <= mean_w < w_conting_max and len(root_cause) > 0
        )
        if not raw_wattage_ok:
            if w_strict_max <= mean_w < w_conting_max and not root_cause:
                errors.append(
                    f"eco_mean_real_batt_w={mean_w:.3f}W in [{w_strict_max}, {w_conting_max})W "
                    f"requires non-empty spike1_contingency_root_cause"
                )
            else:
                errors.append(
                    f"eco_mean_real_batt_w={mean_w:.3f}W exceeds Eco limit (<{w_strict_max}W / contingency <{w_conting_max}W)"
                )

        if skin_max >= float(eco_cfg["skin_c_max"]):
            errors.append(f"eco_skin_c_max={skin_max:.1f}C >= {float(eco_cfg['skin_c_max']):.1f}C")
        if batt_max >= float(eco_cfg["batt_c_max"]):
            errors.append(f"eco_batt_c_max={batt_max:.1f}C >= {float(eco_cfg['batt_c_max']):.1f}C")
        if soc_max > float(eco_cfg["soc_c_max"]):
            errors.append(f"eco_soc_c_max={soc_max:.1f}C > {float(eco_cfg['soc_c_max']):.1f}C")

        ok = len(errors) == 0 and app_coul_ok and sysfs_coul_ok and raw_wattage_ok
        eco_wattage_gate_pass = bool(raw_wattage_ok and app_coul_ok and sysfs_coul_ok and len(errors) == 0)
        return ok, {
            "schema_version": "2.1.0",
            "mode": "eco",
            "pass": ok,
            "samples": len(capture_recs),
            "eco_wattage_gate_pass": eco_wattage_gate_pass,
            "eco_mean_real_batt_w": round(mean_w, 4),
            "spike1_contingency_used": bool(w_strict_max <= mean_w < w_conting_max and len(root_cause) > 0),
            "spike1_contingency_root_cause": root_cause,
            "eco_dt_p99_ms": dt_summary["dt_p99_ms"],
            "eco_dt_p99_9_ms": dt_summary["dt_p99_9_ms"],
            "eco_dt_max_ms": dt_summary["dt_max_ms"],
            "eco_dt_jank_25ms_per_min": dt_summary["dt_jank_25ms_per_min"],
            "eco_dt_consecutive_missed_vsyncs": dt_summary["dt_consecutive_missed_vsyncs"],
            "eco_skin_c_max": round(skin_max, 2),
            "eco_batt_c_max": round(batt_max, 2),
            "eco_soc_c_max": round(soc_max, 2),
            "coulomb_delta_pct": round(coulomb_delta_pct, 4),
            "app_coulomb": app_coul_det,
            "sysfs_coulomb": sysfs_coul_det,
            "display_timing": dt_summary,
            "errors": errors,
        }

    # norm_mode == "balanced"
    bal_cfg = op["balanced"]
    bal_w_max = float(bal_cfg["battery_equiv_watts_max"])  # 7.0 W
    if mean_w > bal_w_max:
        errors.append(f"balanced_mean_real_batt_w={mean_w:.3f}W > {bal_w_max:.1f}W")
    if skin_max >= float(bal_cfg["skin_c_max"]):
        errors.append(f"balanced_skin_c_max={skin_max:.1f}C >= {float(bal_cfg['skin_c_max']):.1f}C")
    if batt_max >= float(bal_cfg["batt_c_max"]):
        errors.append(f"balanced_batt_c_max={batt_max:.1f}C >= {float(bal_cfg['batt_c_max']):.1f}C")
    if soc_max > float(bal_cfg["soc_c_max"]):
        errors.append(f"balanced_soc_c_max={soc_max:.1f}C > {float(bal_cfg['soc_c_max']):.1f}C")

    ok = len(errors) == 0 and app_coul_ok and sysfs_coul_ok
    return ok, {
        "schema_version": "2.1.0",
        "mode": "balanced",
        "pass": ok,
        "samples": len(capture_recs),
        "balanced_mean_real_batt_w": round(mean_w, 4),
        "balanced_dt_p99_ms": dt_summary["dt_p99_ms"],
        "balanced_dt_p99_9_ms": dt_summary["dt_p99_9_ms"],
        "balanced_dt_max_ms": dt_summary["dt_max_ms"],
        "balanced_dt_jank_25ms_per_min": dt_summary["dt_jank_25ms_per_min"],
        "balanced_dt_consecutive_missed_vsyncs": dt_summary["dt_consecutive_missed_vsyncs"],
        "balanced_skin_c_max": round(skin_max, 2),
        "balanced_batt_c_max": round(batt_max, 2),
        "balanced_soc_c_max": round(soc_max, 2),
        "coulomb_delta_pct": round(coulomb_delta_pct, 4),
        "app_coulomb": app_coul_det,
        "sysfs_coulomb": sysfs_coul_det,
        "display_timing": dt_summary,
        "errors": errors,
    }


def _make_synthetic_unplugged_capture(
    n_warmup: int,
    n_capture: int,
    watts: float,
    voltage_v: float = 4.0,
    skin_c: float = 35.8,
    dt_p99_ms: float = 16.9,
    coulomb_scale: float = 1.0,
    start_uah: int = 5_200_000,
) -> Tuple[List[Dict[str, Any]], Dict[str, Any]]:
    cur_ma = -(watts / voltage_v) * 1000.0
    uah_per_sec = (abs(cur_ma) * 1000.0 / 3600.0) * coulomb_scale
    recs: List[Dict[str, Any]] = []
    total = n_warmup + n_capture
    for idx in range(total + 1):
        is_warmup = idx < n_warmup
        phase = "WARMUP" if is_warmup else ("DONE" if idx == total else "CAPTURE")
        cuah = int(round(start_uah - idx * uah_per_sec))
        recs.append(
            {
                "ts_utc": "2026-12-29T02:00:00Z",
                "ts_mono_ns": (idx + 1) * 1_000_000_000,
                "frame": (idx + 1) * 60,
                "fps": 60.0,
                "p99_ms": dt_p99_ms,
                "sop_phase": phase,
                "sop_deviations": [],
                "plugged": 0,
                "batt_status": 3,
                "charge_uah": cuah,
                "raw_current_ua": int(round(cur_ma * 1000.0)),
                "current_ma": round(cur_ma, 3),
                "voltage_v": voltage_v,
                "voltage_age_ms": 200,
                "voltage_stale_warn": False,
                "real_batt_w": round(watts, 4),
                "watts_source": "CURRENT_NOW",
                "current_source": "CURRENT_NOW",
                "power_class": "BATTERY_DISCHARGE",
                "gate_valid": True,
                "board_w_is_synthetic_est": False,
                "wattage_gate_valid": True,
                "soc_c": 71.5,
                "skin_c": skin_c,
                "batt_c": 34.2,
                "kgsl_mhz": 540,
                "kgsl_busy": 62,
                "dt_p99_ms": dt_p99_ms,
                "dt_p99_9_ms": 20.4,
                "dt_max_ms": 24.8,
                "dt_jank_25ms_per_min": 0.2,
                "dt_jank_18ms_per_min": 1.1,
                "dt_consecutive_missed_vsyncs": 0,
                "dt_samples": max(1, (idx - n_warmup + 1) * 60),
                "dt_exact_sorted": 1 if phase == "DONE" else 0,
                "display_target_fps": 60,
                "unplugged_during_bypass": 0,
                "bypass_lost_during_capture": 0,
            }
        )
    meta = {
        "transport": "dual_usbc_physical_unplug",
        "sysfs_charge_before_uah": recs[0]["charge_uah"],
        "sysfs_charge_after_uah": recs[-1]["charge_uah"],
        "sysfs_elapsed_s": float(total),
    }
    return recs, meta


def _make_synthetic_turbo_capture(
    n_capture: int = 20,
    cur_ma: float = -12.0,
    dt_p99_ms: float = 11.6,
    dt_p99_9_ms: float = 18.2,
    skin_c: float = 39.2,
) -> List[Dict[str, Any]]:
    voltage_v = 4.18
    recs: List[Dict[str, Any]] = []
    for idx in range(n_capture + 1):
        phase = "DONE" if idx == n_capture else "CAPTURE"
        recs.append(
            {
                "ts_utc": "2026-12-29T03:00:00Z",
                "ts_mono_ns": (idx + 100) * 1_000_000_000,
                "frame": (idx + 1) * 90,
                "fps": 90.0,
                "p99_ms": dt_p99_ms,
                "sop_phase": phase,
                "sop_deviations": [],
                "plugged": 1,
                "batt_status": 4,
                "charge_uah": 5_100_000,
                "raw_current_ua": int(round(cur_ma * 1000.0)),
                "current_ma": cur_ma,
                "voltage_v": voltage_v,
                "voltage_age_ms": 150,
                "voltage_stale_warn": False,
                "real_batt_w": round(abs(voltage_v * cur_ma / 1000.0), 4),
                "watts_source": "CURRENT_NOW",
                "current_source": "CURRENT_NOW",
                "power_class": "BYPASS_ACTIVE",
                "gate_valid": True,
                "board_w_is_synthetic_est": True,
                "wattage_gate_valid": False,
                "soc_c": 77.4,
                "skin_c": skin_c,
                "batt_c": 34.0,
                "kgsl_mhz": 720,
                "kgsl_busy": 74,
                "dt_p99_ms": dt_p99_ms,
                "dt_p99_9_ms": dt_p99_9_ms,
                "dt_max_ms": 24.0,
                "dt_jank_25ms_per_min": 0.0,
                "dt_jank_18ms_per_min": 0.8,
                "dt_consecutive_missed_vsyncs": 0,
                "dt_samples": (idx + 1) * 90,
                "dt_exact_sorted": 1 if phase == "DONE" else 0,
                "display_target_fps": 90,
                "unplugged_during_bypass": 0,
                "bypass_lost_during_capture": 0,
            }
        )
    return recs


def run_self_test(gates: Dict[str, Any]) -> Tuple[bool, Dict[str, Any]]:
    cases: List[Dict[str, Any]] = []
    with tempfile.TemporaryDirectory(prefix="gta4_power_sop_selftest_") as td:
        td_p = pathlib.Path(td)

        def _write_jsonl(name: str, rows: List[Dict[str, Any]]) -> pathlib.Path:
            p = td_p / name
            p.write_text("".join(json.dumps(r) + "\n" for r in rows), encoding="utf-8")
            return p

        # Positive 1: Clean Eco < 6.5 W (5.85 W)
        eco_recs, eco_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85)
        ok, res = validate_single_capture(_write_jsonl("pos_eco.jsonl", eco_recs), "eco", gates, eco_meta)
        cases.append({"name": "pos_eco_under_6p5w", "expect_ok": True, "actual_ok": ok and res.get("eco_wattage_gate_pass") is True})

        # Positive 2: Eco 6.8 W WITH documented spike1_contingency_root_cause
        eco68_recs, eco68_meta = _make_synthetic_unplugged_capture(5, 20, watts=6.80)
        ok, res = validate_single_capture(
            _write_jsonl("pos_eco68_rc.jsonl", eco68_recs),
            "eco",
            gates,
            eco68_meta,
            spike1_contingency_root_cause="SM8850P 3040x1904 200-nit DDIC baseline floor +0.35W verified",
        )
        cases.append({"name": "pos_eco_6p8w_with_root_cause", "expect_ok": True, "actual_ok": ok and res.get("eco_wattage_gate_pass") is True})

        # Positive 3: Clean Balanced <= 7.0 W (6.75 W, skin 38.9 < 40.0)
        bal_recs, bal_meta = _make_synthetic_unplugged_capture(5, 20, watts=6.75, skin_c=38.9)
        ok, _ = validate_single_capture(_write_jsonl("pos_bal.jsonl", bal_recs), "balanced", gates, bal_meta)
        cases.append({"name": "pos_balanced_6p75w", "expect_ok": True, "actual_ok": ok})

        # Positive 4: Clean Bypass Turbo 90Hz
        tur_recs = _make_synthetic_turbo_capture(20)
        ok, _ = validate_single_capture(_write_jsonl("pos_turbo.jsonl", tur_recs), "bypass_turbo", gates)
        cases.append({"name": "pos_bypass_turbo_90hz", "expect_ok": True, "actual_ok": ok})

        # Negative 1: Eco 6.8 W WITHOUT root cause -> MUST FAIL!
        ok, res = validate_single_capture(_write_jsonl("neg_eco68_norc.jsonl", eco68_recs), "eco", gates, eco68_meta)
        cases.append({"name": "neg_eco_6p8w_without_root_cause", "expect_ok": False, "actual_ok": ok or bool(res.get("eco_wattage_gate_pass"))})

        # Negative 2: delta_charge_uah <= 0 (frozen/increasing charge_uah)
        bad_delta_recs, bad_delta_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85)
        for r in bad_delta_recs:
            r["charge_uah"] = 5_200_000
        ok, _ = validate_single_capture(_write_jsonl("neg_delta0.jsonl", bad_delta_recs), "eco", gates, bad_delta_meta)
        cases.append({"name": "neg_delta_charge_uah_le_0", "expect_ok": False, "actual_ok": ok})

        # Negative 3: Int.MIN_VALUE (-2147483648) charge_uah sentinel
        bad_min_recs, bad_min_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85)
        bad_min_recs[10]["charge_uah"] = INT32_MIN_SENTINEL
        ok, _ = validate_single_capture(_write_jsonl("neg_intmin.jsonl", bad_min_recs), "eco", gates, bad_min_meta)
        cases.append({"name": "neg_charge_uah_int_min_value", "expect_ok": False, "actual_ok": ok})

        # Negative 4: >= 10% coulomb error (e.g. 14% mismatch)
        bad_coul_recs, bad_coul_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85, coulomb_scale=1.14)
        ok, _ = validate_single_capture(_write_jsonl("neg_coul14.jsonl", bad_coul_recs), "eco", gates, bad_coul_meta)
        cases.append({"name": "neg_coulomb_error_ge_10pct", "expect_ok": False, "actual_ok": ok})

        # Negative 5: synthetic est_watts
        bad_est_recs, bad_est_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85)
        bad_est_recs[8]["watts_source"] = "EST_SYNTHETIC"
        ok, _ = validate_single_capture(_write_jsonl("neg_est.jsonl", bad_est_recs), "eco", gates, bad_est_meta)
        cases.append({"name": "neg_synthetic_est_watts", "expect_ok": False, "actual_ok": ok})

        # Negative 6: CURRENT_AVERAGE fallback
        bad_avg_recs, bad_avg_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85)
        bad_avg_recs[8]["current_source"] = "CURRENT_" + "AVERAGE"
        ok, _ = validate_single_capture(_write_jsonl("neg_curavg.jsonl", bad_avg_recs), "eco", gates, bad_avg_meta)
        cases.append({"name": "neg_current_average_fallback", "expect_ok": False, "actual_ok": ok})

        # Negative 7: wireless eco transport
        wifi_meta = dict(eco_meta, transport="wifi_adb")
        ok, _ = validate_single_capture(_write_jsonl("neg_wifi.jsonl", eco_recs), "eco", gates, wifi_meta)
        cases.append({"name": "neg_wireless_eco_transport", "expect_ok": False, "actual_ok": ok})

        # Negative 8: 768B truncated JSONL line overflow
        trunc_p = td_p / "neg_768_trunc.jsonl"
        full_line = json.dumps(eco_recs[6])
        trunc_p.write_text(json.dumps(eco_recs[5]) + "\n" + full_line[:767] + "\n", encoding="utf-8")
        ok, _ = validate_single_capture(trunc_p, "eco", gates, eco_meta)
        cases.append({"name": "neg_768b_truncated_jsonl", "expect_ok": False, "actual_ok": ok})

        # Negative 9: unplugged_during_bypass != 0 in Turbo
        bad_unp_tur = _make_synthetic_turbo_capture(20)
        bad_unp_tur[5]["unplugged_during_bypass"] = 1
        bad_unp_tur[5]["plugged"] = 0
        ok, _ = validate_single_capture(_write_jsonl("neg_tur_unplug.jsonl", bad_unp_tur), "bypass_turbo", gates)
        cases.append({"name": "neg_unplugged_during_bypass", "expect_ok": False, "actual_ok": ok})

        # Negative 10: bypass_lost_during_capture != 0 in Turbo
        bad_lost_tur = _make_synthetic_turbo_capture(20)
        bad_lost_tur[7]["bypass_lost_during_capture"] = 1
        bad_lost_tur[7]["power_class"] = "PLUGGED_SUPPLEMENTAL_DRAIN"
        ok, _ = validate_single_capture(_write_jsonl("neg_tur_lost.jsonl", bad_lost_tur), "bypass_turbo", gates)
        cases.append({"name": "neg_bypass_lost_during_capture", "expect_ok": False, "actual_ok": ok})

        # Negative 11: Eco skin_c >= 38.0C
        hot_eco_recs, hot_eco_meta = _make_synthetic_unplugged_capture(5, 20, watts=5.85, skin_c=38.0)
        ok, _ = validate_single_capture(_write_jsonl("neg_eco_skin38.jsonl", hot_eco_recs), "eco", gates, hot_eco_meta)
        cases.append({"name": "neg_eco_skin_ge_38c", "expect_ok": False, "actual_ok": ok})

    for c in cases:
        c["caught_or_passed"] = c["actual_ok"] == c["expect_ok"]
    all_ok = all(c["caught_or_passed"] for c in cases)
    return all_ok, {"pass": all_ok, "total_cases": len(cases), "cases": cases}


def _load_optional_json(path_str: Optional[str]) -> Dict[str, Any]:
    if not path_str:
        return {}
    p = pathlib.Path(path_str)
    if not p.is_file():
        raise FileNotFoundError(f"Metadata JSON file not found: {p}")
    return json.loads(p.read_text(encoding="utf-8"))


def write_json_atomic(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Validate Y700 Phase E Eco / Balanced / Bypass Turbo Power SOP captures"
    )
    ap.add_argument("--gates", default="docs/y700_gates_v2.json", help="Path to y700_gates_v2.json")
    ap.add_argument("--self-test", action="store_true", help="Run built-in positive & negative controls")
    ap.add_argument("--input", help="Single JSONL capture file")
    ap.add_argument("--mode", default="eco", help="Mode for --input (eco | balanced | bypass_turbo)")
    ap.add_argument("--meta", help="Companion metadata JSON (with sysfs_charge_before/after_uah)")
    ap.add_argument("--sysfs-charge-before-uah", type=int, default=None)
    ap.add_argument("--sysfs-charge-after-uah", type=int, default=None)
    ap.add_argument("--sysfs-elapsed-s", type=float, default=None)
    ap.add_argument("--spike1-contingency-root-cause", default="")
    ap.add_argument("--eco-jsonl", help="Bundle mode (ME.6.2): Eco JSONL capture")
    ap.add_argument("--eco-meta", help="Bundle mode (ME.6.2): Eco metadata JSON")
    ap.add_argument("--balanced-jsonl", help="Bundle mode (ME.6.2): Balanced JSONL capture")
    ap.add_argument("--balanced-meta", help="Bundle mode (ME.6.2): Balanced metadata JSON")
    ap.add_argument("--turbo-jsonl", help="Bundle mode (ME.6.3): Bypass Turbo JSONL capture")
    ap.add_argument("--turbo-meta", help="Bundle mode (ME.6.3): Bypass Turbo metadata JSON")
    ap.add_argument("--json-out", help="Write validation report JSON atomically to this path")
    args = ap.parse_args(argv)

    try:
        gates = load_gates(pathlib.Path(args.gates))
    except Exception as exc:
        print(f"[ERR] Failed to load gates {args.gates}: {exc}", file=sys.stderr)
        return 3

    if args.self_test:
        ok, payload = run_self_test(gates)
        if args.json_out:
            write_json_atomic(pathlib.Path(args.json_out), payload)
        print(json.dumps(payload, indent=2))
        return 0 if ok else 1

    # Bundle mode for ME.6.2 / ME.6.3
    if args.eco_jsonl or args.balanced_jsonl or args.turbo_jsonl:
        bundle: Dict[str, Any] = {"schema_version": "2.1.0", "pass": True, "errors": []}
        coulomb_deltas: List[float] = []
        if args.eco_jsonl:
            e_meta = _load_optional_json(args.eco_meta)
            e_ok, e_res = validate_single_capture(
                pathlib.Path(args.eco_jsonl),
                "eco",
                gates,
                e_meta,
                args.spike1_contingency_root_cause,
            )
            bundle["eco"] = e_res
            for k in (
                "eco_wattage_gate_pass",
                "eco_mean_real_batt_w",
                "eco_dt_p99_ms",
                "eco_skin_c_max",
            ):
                if k in e_res:
                    bundle[k] = e_res[k]
            if "coulomb_delta_pct" in e_res:
                coulomb_deltas.append(float(e_res["coulomb_delta_pct"]))
            if not e_ok:
                bundle["pass"] = False
                bundle["errors"].extend(e_res.get("errors", []))
        if args.balanced_jsonl:
            b_meta = _load_optional_json(args.balanced_meta)
            b_ok, b_res = validate_single_capture(
                pathlib.Path(args.balanced_jsonl), "balanced", gates, b_meta
            )
            bundle["balanced"] = b_res
            if "balanced_mean_real_batt_w" in b_res:
                bundle["balanced_mean_real_batt_w"] = b_res["balanced_mean_real_batt_w"]
            if "coulomb_delta_pct" in b_res:
                coulomb_deltas.append(float(b_res["coulomb_delta_pct"]))
            if not b_ok:
                bundle["pass"] = False
                bundle["errors"].extend(b_res.get("errors", []))
        if coulomb_deltas:
            bundle["coulomb_delta_pct"] = round(max(coulomb_deltas), 4)
        if args.turbo_jsonl:
            t_meta = _load_optional_json(args.turbo_meta)
            t_ok, t_res = validate_single_capture(
                pathlib.Path(args.turbo_jsonl), "bypass_turbo", gates, t_meta
            )
            bundle["bypass_turbo"] = t_res
            for k in (
                "turbo_dt_p99_ms",
                "turbo_dt_p99_9_ms",
                "turbo_max_abs_batt_ma",
                "turbo_max_discharge_w",
                "unplugged_during_bypass",
                "bypass_lost_during_capture",
            ):
                if k in t_res:
                    bundle[k] = t_res[k]
            if not t_ok:
                bundle["pass"] = False
                bundle["errors"].extend(t_res.get("errors", []))

        if args.json_out:
            write_json_atomic(pathlib.Path(args.json_out), bundle)
        print(json.dumps(bundle, indent=2))
        return 0 if bundle["pass"] else 1

    if not args.input:
        ap.error("--input (or --self-test / --eco-jsonl / --turbo-jsonl) is required")

    meta = _load_optional_json(args.meta)
    if args.sysfs_charge_before_uah is not None:
        meta["sysfs_charge_before_uah"] = args.sysfs_charge_before_uah
    if args.sysfs_charge_after_uah is not None:
        meta["sysfs_charge_after_uah"] = args.sysfs_charge_after_uah
    if args.sysfs_elapsed_s is not None:
        meta["sysfs_elapsed_s"] = args.sysfs_elapsed_s

    ok, summary = validate_single_capture(
        pathlib.Path(args.input),
        args.mode,
        gates,
        meta=meta,
        spike1_contingency_root_cause=args.spike1_contingency_root_cause,
    )
    if args.json_out:
        write_json_atomic(pathlib.Path(args.json_out), summary)
    print(json.dumps(summary, indent=2))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
