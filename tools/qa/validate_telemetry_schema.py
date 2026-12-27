#!/usr/bin/env python3
"""
tools/qa/validate_telemetry_schema.py

Pure Python 3 stdlib validator for Phase 0 Spike 1 1 Hz JSONL power telemetry
captures (docs/y700_gates_v2.json schema_version 2.1.0).

Modes:
  --self-test --gates docs/y700_gates_v2.json
      Runs positive/negative schema tests and writes
      docs/phases/evidence/phase0/m0_3_4_jsonl_schema_selftest.json.
  --input <file.jsonl> --mode eco|eco_prearm_check|bypass_check --gates docs/y700_gates_v2.json
      Validates a real device capture for M0.7.4 / M0.7.5.
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import sys
from typing import Any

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
    "WARMUP",
    "CAPTURE",
    "DONE",
}


def load_gates(gates_path: pathlib.Path) -> dict[str, Any]:
    data = json.loads(gates_path.read_text(encoding="utf-8"))
    if data.get("schema_version") != "2.1.0":
        raise ValueError(f"Unsupported gates schema_version: {data.get('schema_version')!r}")
    return data


def validate_record_schema(rec: dict[str, Any], require_gate_valid: bool = True) -> list[str]:
    errs: list[str] = []
    if not isinstance(rec, dict):
        return ["record is not a JSON object"]

    missing = [k for k in REQUIRED_FIELDS if k not in rec]
    if missing:
        errs.append(f"missing required fields: {missing}")

    if "real_batt_w" in rec:
        rbw = rec["real_batt_w"]
        if isinstance(rbw, bool) or not isinstance(rbw, (int, float)) or not math.isfinite(float(rbw)):
            errs.append(f"invalid real_batt_w: {rbw!r}")

    ws = rec.get("watts_source")
    cs = rec.get("current_source")
    if ws == "EST_SYNTHETIC":
        errs.append("synthetic est_watts (EST_SYNTHETIC) is forbidden for gates")
    if require_gate_valid:
        if ws not in ALLOWED_REAL_SOURCES:
            errs.append(f"watts_source must be in {sorted(ALLOWED_REAL_SOURCES)}, got {ws!r}")
        if cs not in ALLOWED_REAL_SOURCES:
            errs.append(f"current_source must be in {sorted(ALLOWED_REAL_SOURCES)}, got {cs!r}")
        if rec.get("gate_valid") is not True:
            errs.append(f"gate_valid must be true, got {rec.get('gate_valid')!r}")

    if "voltage_age_ms" in rec:
        va = rec["voltage_age_ms"]
        if isinstance(va, bool) or not isinstance(va, (int, float)) or va < 0:
            errs.append(f"voltage_age_ms must be a non-negative number, got {va!r}")

    pc = rec.get("power_class")
    if pc not in ALLOWED_POWER_CLASSES:
        errs.append(f"invalid power_class: {pc!r}")

    sp = rec.get("sop_phase")
    if sp not in ALLOWED_SOP_PHASES:
        errs.append(f"invalid sop_phase: {sp!r}")

    devs = rec.get("sop_deviations")
    if not isinstance(devs, list):
        errs.append("sop_deviations must be a list")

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
) -> tuple[bool, dict[str, Any]]:
    sop = gates.get("measurement_sop", {})
    fg = sop.get("fuel_gauge_protocol", {})
    bp = sop.get("bypass_verification_protocol", {})
    w_min, w_max = fg.get("unit_sanity_watts_range", [0.5, 25.0])
    max_abs_i_ma = float(bp.get("max_sustained_abs_battery_current_ma", 50.0))
    max_dis_w = float(bp.get("max_sustained_battery_discharge_watts", 0.25))
    sustained_s = float(bp.get("sustained_window_seconds", 60.0))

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
        errs = validate_record_schema(obj, require_gate_valid=True)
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

    # Filter capture records if phase tagging is present
    capture_recs = [r for r in records if r.get("sop_phase") == "CAPTURE"]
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

    if mode == "eco":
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
            "mode": "eco",
            "samples": len(eval_recs),
            "plugged_samples": plugged_cnt,
            "mean_w": round(mean_w, 4),
            "sanity_range_w": [w_min, w_max],
            "voltage_age_ms_p95": round(v_age_p95, 2),
            "all_real_current_source": all_real,
            "pass": ok,
        }

    if mode == "bypass_check":
        quiet_start_ns: int | None = None
        violations: list[str] = []
        bypass_active_count = 0
        supplemental_count = 0
        for idx, r in enumerate(eval_recs, start=1):
            cls = r.get("power_class")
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
                bypass_active_count += 1
                if not is_quiet or elapsed_s < sustained_s:
                    violations.append(
                        f"line {idx}: BYPASS_ACTIVE claimed without {sustained_s:.0f}s quiet window "
                        f"(|I|={i_ma:.1f}mA dis_w={dis_w:.3f}W elapsed={elapsed_s:.1f}s)"
                    )
            elif cls == "PLUGGED_SUPPLEMENTAL_DRAIN":
                supplemental_count += 1

        ok = len(violations) == 0 and len(eval_recs) > 0
        return ok, {
            "mode": "bypass_check",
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

    cases = [
        ("accept_valid_current_now", validate_record_schema(valid_eco, True), True),
        ("reject_missing_real_batt_w", validate_record_schema(bad_missing_real, True), False),
        ("reject_est_watts_only", validate_record_schema(bad_est_only, True), False),
        ("reject_missing_voltage_age_ms", validate_record_schema(bad_missing_vage, True), False),
        ("reject_unavailable_source", validate_record_schema(bad_unavail, True), False),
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
    ap = argparse.ArgumentParser(description="Validate Phase 0 Spike 1 JSONL telemetry captures")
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
        choices=("eco", "eco_prearm_check", "bypass_check"),
        default="eco",
        help="Validation mode",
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

    ok, summary = validate_jsonl_file(in_path, args.mode, gates)
    print(json.dumps(summary, indent=2))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
