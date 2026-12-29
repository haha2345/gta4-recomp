#!/usr/bin/env python3
"""
tools/qa/validate_telemetry_schema.py

Pure Python 3 stdlib validator for Phase 0 & Phase E 1 Hz JSONL power telemetry
captures (docs/y700_gates_v2.json schema_version 2.1.0).

Modes:
  --self-test --gates docs/y700_gates_v2.json
      Runs positive/negative schema tests (Phase 0 + Phase E fields & states) and writes
      report JSON to --selftest-out.
  --input <file.jsonl> --mode eco|eco_prearm_check|bypass_check|phaseE_eco|phaseE_balanced|bypass_turbo|bypass_prearm_check
      Validates a real device JSONL capture.
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import sys
from typing import Any

INT32_MIN_SENTINEL = -2147483648

REQUIRED_FIELDS = (
    "ts_mono_ns",
    "plugged",
    "real_batt_w",
    "watts_source",
    "current_source",
    "current_ma",
    "voltage_v",
    "voltage_age_ms",
    "power_class",
    "gate_valid",
    "sop_phase",
    "sop_deviations",
)

PHASE_E_REQUIRED_FIELDS = (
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

ALLOWED_REAL_SOURCES = {"CURRENT_NOW", "SYSFS"}
ALLOWED_POWER_CLASSES = {
    "UNKNOWN_NO_CURRENT",
    "BATTERY_DISCHARGE",
    "CHARGING",
    "PLUGGED_SUPPLEMENTAL_DRAIN",
    "BYPASS_ACTIVE",
}
ALLOWED_SOP_PHASES = {
    "IDLE",
    "ARMED_WAITING_UNPLUG",
    "ARMED_PLUGGED_BYPASS",
    "WARMUP",
    "CAPTURE",
    "DONE",
}

PHASE_E_MODES = {
    "phaseE_eco",
    "phaseE_balanced",
    "bypass_turbo",
    "bypass_prearm_check",
}


def load_gates(gates_path: pathlib.Path) -> dict[str, Any]:
    data = json.loads(gates_path.read_text(encoding="utf-8"))
    if data.get("schema_version") != "2.1.0":
        raise ValueError(f"Unsupported gates schema_version: {data.get('schema_version')!r}")
    return data


def _is_strict_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool)


def _is_finite_number(val: Any) -> bool:
    return (not isinstance(val, bool)) and isinstance(val, (int, float)) and math.isfinite(float(val))


def validate_record_schema(
    rec: dict[str, Any],
    require_gate_valid: bool = True,
    require_phase_e_fields: bool = False,
) -> list[str]:
    errs: list[str] = []
    if not isinstance(rec, dict):
        return ["record is not a JSON object"]

    missing = [k for k in REQUIRED_FIELDS if k not in rec]
    if missing:
        errs.append(f"missing required fields: {missing}")

    if require_phase_e_fields:
        missing_e = [k for k in PHASE_E_REQUIRED_FIELDS if k not in rec]
        if missing_e:
            errs.append(f"missing Phase E required fields: {missing_e}")

    if "real_batt_w" in rec:
        rbw = rec["real_batt_w"]
        if not _is_finite_number(rbw) or float(rbw) < 0.0:
            errs.append(f"invalid real_batt_w: {rbw!r}")

    ws = rec.get("watts_source")
    cs = rec.get("current_source")
    cur_avg_tok = "CURRENT_" + "AVERAGE"
    if ws == cur_avg_tok or cs == cur_avg_tok:
        errs.append(f"forbidden {cur_avg_tok} fallback in telemetry record")
    if ws == "EST_SYNTHETIC":
        errs.append("synthetic est_watts (EST_SYNTHETIC) is forbidden for gates")

    if "est_watts" in rec:
        ew = rec["est_watts"]
        if not _is_finite_number(ew):
            errs.append(f"invalid est_watts: {ew!r}")
        elif require_gate_valid and float(ew) > 0.0:
            errs.append(f"non-zero synthetic est_watts ({ew!r}) is forbidden for SOP gates")

    if require_gate_valid:
        if ws not in ALLOWED_REAL_SOURCES:
            errs.append(f"watts_source must be in {sorted(ALLOWED_REAL_SOURCES)}, got {ws!r}")
        if cs not in ALLOWED_REAL_SOURCES:
            errs.append(f"current_source must be in {sorted(ALLOWED_REAL_SOURCES)}, got {cs!r}")
        if rec.get("gate_valid") is not True:
            errs.append(f"gate_valid must be true, got {rec.get('gate_valid')!r}")

    if "voltage_age_ms" in rec:
        va = rec["voltage_age_ms"]
        if not _is_finite_number(va) or float(va) < 0.0:
            errs.append(f"voltage_age_ms must be a non-negative number, got {va!r}")

    pc = rec.get("power_class")
    if pc not in ALLOWED_POWER_CLASSES:
        errs.append(f"invalid power_class: {pc!r}")

    sp = rec.get("sop_phase")
    if sp not in ALLOWED_SOP_PHASES:
        errs.append(f"invalid sop_phase: {sp!r}")

    devs = rec.get("sop_deviations")
    if not isinstance(devs, list) or any(not isinstance(d, str) for d in devs):
        errs.append("sop_deviations must be a list of strings")

    # Phase E field validations (always checked whenever present, and required when require_phase_e_fields=True)
    if "charge_uah" in rec:
        cuah = rec["charge_uah"]
        if not _is_strict_int(cuah):
            errs.append(f"charge_uah must be an integer, got {cuah!r}")
        elif cuah == INT32_MIN_SENTINEL:
            errs.append(f"charge_uah is Int.MIN_VALUE ({INT32_MIN_SENTINEL}) invalid sentinel")
        elif cuah <= 0:
            errs.append(f"charge_uah must be > 0, got {cuah!r}")

    for dt_key in (
        "dt_p99_ms",
        "dt_p99_9_ms",
        "dt_max_ms",
        "dt_jank_25ms_per_min",
        "dt_jank_18ms_per_min",
    ):
        if dt_key in rec:
            dv = rec[dt_key]
            if not _is_finite_number(dv) or float(dv) < 0.0:
                errs.append(f"{dt_key} must be a non-negative finite number, got {dv!r}")

    if all(k in rec and _is_finite_number(rec[k]) for k in ("dt_p99_ms", "dt_p99_9_ms", "dt_max_ms")):
        p99 = float(rec["dt_p99_ms"])
        p999 = float(rec["dt_p99_9_ms"])
        dmax = float(rec["dt_max_ms"])
        if p99 > p999 + 1e-4 or p999 > dmax + 1e-4:
            errs.append(
                f"display timing percentile ordering violated: p99={p99} p99_9={p999} max={dmax}"
            )

    if "dt_consecutive_missed_vsyncs" in rec:
        cmv = rec["dt_consecutive_missed_vsyncs"]
        if not _is_strict_int(cmv) or cmv < 0:
            errs.append(f"dt_consecutive_missed_vsyncs must be a non-negative integer, got {cmv!r}")

    if "display_target_fps" in rec:
        tfps = rec["display_target_fps"]
        if not _is_strict_int(tfps) or tfps < 0:
            errs.append(f"display_target_fps must be a non-negative integer, got {tfps!r}")

    if "unplugged_during_bypass" in rec:
        udb = rec["unplugged_during_bypass"]
        if not _is_strict_int(udb) or udb < 0:
            errs.append(f"unplugged_during_bypass must be a non-negative integer, got {udb!r}")
        elif require_gate_valid and udb != 0:
            errs.append(f"unplugged_during_bypass must be 0, got {udb}")

    if "bypass_lost_during_capture" in rec:
        bldc = rec["bypass_lost_during_capture"]
        if not _is_strict_int(bldc) or bldc < 0:
            errs.append(f"bypass_lost_during_capture must be a non-negative integer, got {bldc!r}")
        elif require_gate_valid and bldc != 0:
            errs.append(f"bypass_lost_during_capture must be 0, got {bldc}")

    return errs


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(math.ceil((p / 100.0) * len(s))) - 1))
    return s[idx]


def validate_jsonl_file(
    path: pathlib.Path,
    mode: str,
    gates: dict[str, Any],
    require_phase_e_fields: bool = False,
) -> tuple[bool, dict[str, Any]]:
    sop = gates.get("measurement_sop", {})
    fg = sop.get("fuel_gauge_protocol", {})
    bp = sop.get("bypass_verification_protocol", {})
    w_min, w_max = fg.get("unit_sanity_watts_range", [0.5, 25.0])
    max_abs_i_ma = float(bp.get("max_sustained_abs_battery_current_ma", 50.0))
    max_dis_w = float(bp.get("max_sustained_battery_discharge_watts", 0.25))
    sustained_s = float(bp.get("sustained_window_seconds", 60.0))
    enforce_e = require_phase_e_fields or (mode in PHASE_E_MODES)

    raw_lines = [ln.strip() for ln in path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    if not raw_lines:
        return False, {"error": "empty JSONL file", "lines": 0}

    records: list[dict[str, Any]] = []
    schema_errors: list[dict[str, Any]] = []
    for idx, line in enumerate(raw_lines, start=1):
        try:
            obj = json.loads(line)
        except json.JSONDecodeError as exc:
            schema_errors.append({"line": idx, "errors": [f"invalid JSON: {exc}"]})
            continue
        errs = validate_record_schema(
            obj,
            require_gate_valid=True,
            require_phase_e_fields=enforce_e,
        )
        if errs:
            schema_errors.append({"line": idx, "errors": errs})
        records.append(obj)

    if schema_errors:
        return False, {
            "mode": mode,
            "lines": len(raw_lines),
            "schema_errors": schema_errors[:20],
            "schema_error_count": len(schema_errors),
        }

    # Filter steady CAPTURE (+ DONE summary if present) records when phase tagging is active
    capture_recs = [r for r in records if r.get("sop_phase") in ("CAPTURE", "DONE")]
    eval_recs = capture_recs if capture_recs else records

    if mode == "eco_prearm_check":
        exp_warmup = int(sop.get("warmup_seconds", 900))
        exp_capture = int(sop.get("steady_measurement_seconds", 900))
        v_ages = [float(r["voltage_age_ms"]) for r in records]
        v_age_p95 = percentile(v_ages, 95.0)
        all_armed = all(r.get("sop_phase") == "ARMED_WAITING_UNPLUG" for r in records)
        all_cur_now = all(r.get("current_source") == "CURRENT_NOW" for r in records)
        all_deferred = all(
            "DEFERRED_31MIN_UNPLUG_TO_PHASE_E_WP_E3" in r.get("sop_deviations", [])
            for r in records
        )
        all_warmup = all(r.get("warmup_s") == exp_warmup for r in records)
        all_capture = all(r.get("capture_s") == exp_capture for r in records)
        ok = (
            len(records) >= 5
            and all_armed
            and all_cur_now
            and all_deferred
            and all_warmup
            and all_capture
            and v_age_p95 <= 5000.0
        )
        return ok, {
            "mode": "eco_prearm_check",
            "samples": len(records),
            "all_armed_waiting_unplug": all_armed,
            "all_current_now": all_cur_now,
            "all_deferred_tag_present": all_deferred,
            "all_warmup_s_match": all_warmup,
            "all_capture_s_match": all_capture,
            "expected_warmup_s": exp_warmup,
            "expected_capture_s": exp_capture,
            "voltage_age_ms_p95": round(v_age_p95, 2),
            "pass": ok,
        }

    if mode == "bypass_prearm_check":
        v_ages = [float(r["voltage_age_ms"]) for r in records]
        v_age_p95 = percentile(v_ages, 95.0)
        all_armed_bp = all(r.get("sop_phase") == "ARMED_PLUGGED_BYPASS" for r in records)
        all_plugged = all(int(r.get("plugged", 0)) != 0 for r in records)
        ok = len(records) >= 1 and all_armed_bp and all_plugged and v_age_p95 <= 5000.0
        return ok, {
            "mode": "bypass_prearm_check",
            "samples": len(records),
            "all_armed_plugged_bypass": all_armed_bp,
            "all_plugged": all_plugged,
            "voltage_age_ms_p95": round(v_age_p95, 2),
            "pass": ok,
        }

    if mode in ("eco", "phaseE_eco", "phaseE_balanced"):
        plugged_cnt = sum(1 for r in eval_recs if int(r.get("plugged", 0)) != 0)
        mean_w = sum(float(r["real_batt_w"]) for r in eval_recs) / len(eval_recs)
        v_ages = [float(r["voltage_age_ms"]) for r in eval_recs]
        v_age_p95 = percentile(v_ages, 95.0)
        all_real = all(r.get("current_source") in ALLOWED_REAL_SOURCES for r in eval_recs)
        ok = (
            plugged_cnt == 0
            and all_real
            and (float(w_min) <= mean_w <= float(w_max))
            and v_age_p95 <= 5000.0
        )
        return ok, {
            "mode": mode,
            "samples": len(eval_recs),
            "plugged_samples": plugged_cnt,
            "mean_w": round(mean_w, 4),
            "sanity_range_w": [w_min, w_max],
            "voltage_age_ms_p95": round(v_age_p95, 2),
            "all_real_current_source": all_real,
            "pass": ok,
        }

    if mode in ("bypass_check", "bypass_turbo"):
        quiet_start_ns: int | None = None
        violations: list[str] = []
        bypass_active_count = 0
        supplemental_count = 0
        # Walk all records so a 60s quiet window built during ARMED_PLUGGED_BYPASS / WARMUP carries into CAPTURE
        for idx, r in enumerate(records, start=1):
            cls = r.get("power_class")
            sp = r.get("sop_phase")
            i_ma = abs(float(r["current_ma"]))
            signed_w = float(r["voltage_v"]) * (float(r["current_ma"]) / 1000.0)
            dis_w = max(0.0, -signed_w)
            ts_ns = int(r["ts_mono_ns"])
            is_quiet = (i_ma < max_abs_i_ma) and (dis_w < max_dis_w) and (int(r["plugged"]) != 0)
            if is_quiet:
                if quiet_start_ns is None:
                    quiet_start_ns = ts_ns
                elapsed_s = (ts_ns - quiet_start_ns) / 1e9 if ts_ns >= quiet_start_ns else 0.0
            else:
                quiet_start_ns = None
                elapsed_s = 0.0

            if cls == "BYPASS_ACTIVE":
                if sp in ("CAPTURE", "DONE"):
                    bypass_active_count += 1
                if not is_quiet or (mode == "bypass_check" and elapsed_s < sustained_s):
                    violations.append(
                        f"line {idx}: BYPASS_ACTIVE claimed without quiet criteria "
                        f"(|I|={i_ma:.1f}mA dis_w={dis_w:.3f}W elapsed={elapsed_s:.1f}s)"
                    )
            elif cls == "PLUGGED_SUPPLEMENTAL_DRAIN":
                if sp in ("CAPTURE", "DONE"):
                    supplemental_count += 1
                if mode == "bypass_turbo" and sp in ("CAPTURE", "DONE"):
                    violations.append(f"line {idx}: bypass_turbo lost BYPASS_ACTIVE during {sp}")

            if mode == "bypass_turbo" and sp in ("CAPTURE", "DONE"):
                if int(r.get("plugged", 0)) == 0 or int(r.get("unplugged_during_bypass", 0)) != 0:
                    violations.append(f"line {idx}: unplugged_during_bypass during {sp}")
                if cls != "BYPASS_ACTIVE" or int(r.get("bypass_lost_during_capture", 0)) != 0:
                    violations.append(f"line {idx}: bypass_lost_during_capture during {sp}")

        ok = len(violations) == 0 and len(eval_recs) > 0
        if mode == "bypass_turbo":
            ok = ok and bypass_active_count == len(eval_recs)
        return ok, {
            "mode": mode,
            "samples": len(eval_recs),
            "bypass_active_samples": bypass_active_count,
            "supplemental_drain_samples": supplemental_count,
            "violations": violations[:20],
            "pass": ok,
        }

    return False, {"error": f"unknown mode: {mode!r}"}


def run_self_test(gates: dict[str, Any], out_path: pathlib.Path) -> int:
    valid_eco = {
        "ts_mono_ns": 1_000_000_000,
        "plugged": 0,
        "real_batt_w": 5.42,
        "est_watts": 0.0,
        "watts_source": "CURRENT_NOW",
        "current_source": "CURRENT_NOW",
        "current_ma": -1355.0,
        "voltage_v": 4.0,
        "voltage_age_ms": 420,
        "power_class": "BATTERY_DISCHARGE",
        "gate_valid": True,
        "sop_phase": "CAPTURE",
        "sop_deviations": [],
    }
    valid_phase_e_bypass = {
        "ts_mono_ns": 65_000_000_000,
        "plugged": 1,
        "real_batt_w": 0.048,
        "watts_source": "CURRENT_NOW",
        "current_source": "CURRENT_NOW",
        "current_ma": -11.5,
        "voltage_v": 4.18,
        "voltage_age_ms": 180,
        "power_class": "BYPASS_ACTIVE",
        "gate_valid": True,
        "sop_phase": "ARMED_PLUGGED_BYPASS",
        "sop_deviations": [],
        "charge_uah": 5120000,
        "dt_p99_ms": 11.4,
        "dt_p99_9_ms": 16.2,
        "dt_max_ms": 21.8,
        "dt_jank_25ms_per_min": 0.0,
        "dt_jank_18ms_per_min": 0.4,
        "dt_consecutive_missed_vsyncs": 0,
        "display_target_fps": 90,
        "unplugged_during_bypass": 0,
        "bypass_lost_during_capture": 0,
    }
    bad_missing_real = dict(valid_eco)
    del bad_missing_real["real_batt_w"]

    bad_est_only = {
        "ts_mono_ns": 2_000_000_000,
        "plugged": 0,
        "est_watts": 5.5,
        "watts_source": "EST_SYNTHETIC",
        "current_source": "UNAVAILABLE",
        "current_ma": 0.0,
        "voltage_v": 4.0,
        "voltage_age_ms": 100,
        "power_class": "UNKNOWN_NO_CURRENT",
        "gate_valid": False,
        "sop_phase": "CAPTURE",
        "sop_deviations": [],
    }

    bad_missing_vage = dict(valid_eco)
    del bad_missing_vage["voltage_age_ms"]

    bad_unavail = dict(valid_eco)
    bad_unavail["current_source"] = "UNAVAILABLE"
    bad_unavail["watts_source"] = "UNAVAILABLE"
    bad_unavail["gate_valid"] = False

    bad_charge_int_min = dict(valid_phase_e_bypass)
    bad_charge_int_min["charge_uah"] = INT32_MIN_SENTINEL

    bad_current_avg = dict(valid_phase_e_bypass)
    bad_current_avg["current_source"] = "CURRENT_" + "AVERAGE"

    bad_unplugged_bypass = dict(valid_phase_e_bypass)
    bad_unplugged_bypass["unplugged_during_bypass"] = 1

    bad_lost_bypass = dict(valid_phase_e_bypass)
    bad_lost_bypass["bypass_lost_during_capture"] = 1

    bad_missing_phase_e = dict(valid_eco)

    cases = [
        ("accept_valid_current_now", validate_record_schema(valid_eco, True, False), True),
        ("accept_phaseE_armed_plugged_bypass", validate_record_schema(valid_phase_e_bypass, True, True), True),
        ("reject_missing_real_batt_w", validate_record_schema(bad_missing_real, True, False), False),
        ("reject_est_watts_only", validate_record_schema(bad_est_only, True, False), False),
        ("reject_missing_voltage_age_ms", validate_record_schema(bad_missing_vage, True, False), False),
        ("reject_unavailable_source", validate_record_schema(bad_unavail, True, False), False),
        ("reject_charge_uah_int_min", validate_record_schema(bad_charge_int_min, True, True), False),
        ("reject_current_average", validate_record_schema(bad_current_avg, True, True), False),
        ("reject_unplugged_during_bypass", validate_record_schema(bad_unplugged_bypass, True, True), False),
        ("reject_bypass_lost_during_capture", validate_record_schema(bad_lost_bypass, True, True), False),
        ("reject_missing_phaseE_fields", validate_record_schema(bad_missing_phase_e, True, True), False),
    ]

    results = []
    all_ok = True
    for name, errs, expect_valid in cases:
        is_valid = len(errs) == 0
        case_ok = is_valid == expect_valid
        if not case_ok:
            all_ok = False
        results.append(
            {
                "name": name,
                "expect_valid": expect_valid,
                "actual_valid": is_valid,
                "ok": case_ok,
                "errors": errs,
            }
        )

    sop = gates.get("measurement_sop", {})
    payload = {
        "schema_version": gates.get("schema_version"),
        "warmup_seconds": sop.get("warmup_seconds"),
        "steady_measurement_seconds": sop.get("steady_measurement_seconds"),
        "cases": results,
        "pass": all_ok,
    }
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(payload, indent=2))
    return 0 if all_ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Validate Phase 0 & Phase E JSONL telemetry captures")
    ap.add_argument("--gates", default="docs/y700_gates_v2.json", help="Path to y700_gates_v2.json")
    ap.add_argument("--self-test", action="store_true", help="Run built-in positive/negative schema tests")
    ap.add_argument(
        "--selftest-out",
        default="docs/phases/evidence/phase0/m0_3_4_jsonl_schema_selftest.json",
        help="Output path for --self-test report JSON",
    )
    ap.add_argument("--input", help="Input JSONL capture file")
    ap.add_argument(
        "--mode",
        choices=(
            "eco",
            "eco_prearm_check",
            "bypass_check",
            "phaseE_eco",
            "phaseE_balanced",
            "bypass_turbo",
            "bypass_prearm_check",
        ),
        default="eco",
        help="Validation mode",
    )
    ap.add_argument(
        "--require-phase-e-fields",
        action="store_true",
        help="Require all Phase E coulomb + display-timing + bypass-loss fields",
    )
    args = ap.parse_args()

    try:
        gates = load_gates(pathlib.Path(args.gates))
    except Exception as exc:
        print(f"[ERR] Failed to load gates file {args.gates}: {exc}", file=sys.stderr)
        return 3

    if args.self_test:
        return run_self_test(gates, pathlib.Path(args.selftest_out))

    if not args.input:
        ap.error("--input is required unless --self-test is specified")

    in_path = pathlib.Path(args.input)
    if not in_path.is_file():
        print(f"[ERR] Input file not found: {in_path}", file=sys.stderr)
        return 1

    ok, summary = validate_jsonl_file(
        in_path,
        args.mode,
        gates,
        require_phase_e_fields=args.require_phase_e_fields,
    )
    print(json.dumps(summary, indent=2))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
