#!/usr/bin/env python3
"""
tools/qa/gates_lib.py

Shared pure Python 3 stdlib gate framework library for GTA IV Recomp Y700
(v2.1 SSOT). Provides the 4-state model (PASS/FAIL/BLOCKED/PENDING), phase
ordering (0 < A < B < C < D < E < F), exit code contract (0/1/2/3), and
strict read-only loader for docs/y700_gates_v2.json.
"""

from __future__ import annotations

import json
import pathlib
from typing import Any, Dict, Iterable, List, Tuple

SCHEMA_VERSION = "2.1.0"

STATUS_PASS = "PASS"
STATUS_FAIL = "FAIL"
STATUS_BLOCKED = "BLOCKED"
STATUS_PENDING = "PENDING"
VALID_STATUSES = (STATUS_PASS, STATUS_FAIL, STATUS_BLOCKED, STATUS_PENDING)

PHASE_ORDER: Dict[str, int] = {
    "0": 0,
    "A": 1,
    "B": 2,
    "C": 3,
    "D": 4,
    "E": 5,
    "F": 6,
}

EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_BLOCKED = 2
EXIT_ERROR = 3

REQUIRED_ENV_KEYS = (
    "l0_mac_static_corpus",
    "l1_mac_native_and_ndk",
    "l2_y700_device_audit",
    "l3_y700_device_perf",
)


def phase_rank(phase: str) -> int:
    key = phase.strip().upper() if phase.strip().lower() != "0" else "0"
    if key not in PHASE_ORDER:
        raise ValueError(f"Unknown phase {phase!r}; expected one of {tuple(PHASE_ORDER.keys())}")
    return PHASE_ORDER[key]


def is_phase_required(owner_phase: str, current_phase: str) -> bool:
    return phase_rank(owner_phase) <= phase_rank(current_phase)


def load_gates(gates_path: pathlib.Path) -> Dict[str, Any]:
    if not gates_path.is_file():
        raise FileNotFoundError(f"Gates SSOT file not found: {gates_path}")
    data = json.loads(gates_path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError("Gates SSOT root must be a JSON object")
    ver = data.get("schema_version")
    if ver != SCHEMA_VERSION:
        raise ValueError(f"Invalid gates schema_version {ver!r}; expected {SCHEMA_VERSION!r}")
    envs = data.get("environments")
    if not isinstance(envs, dict):
        raise ValueError("Gates SSOT missing 'environments' object")
    missing_envs = [k for k in REQUIRED_ENV_KEYS if k not in envs]
    if missing_envs:
        raise ValueError(f"Gates SSOT missing environments keys: {missing_envs}")
    return data


def lookup_gate(gates: Dict[str, Any], dotted_path: str) -> Any:
    cur: Any = gates
    for part in dotted_path.split("."):
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        elif isinstance(cur, list):
            idx = int(part)
            cur = cur[idx]
        else:
            raise KeyError(f"Gate threshold path not found: {dotted_path}")
    return cur


def get_shard_spec(gates: Dict[str, Any], shard_id: str) -> Dict[str, Any]:
    sid = shard_id.strip().upper()
    shards = lookup_gate(gates, "shards")
    for entry in shards:
        if isinstance(entry, dict) and entry.get("id", "").upper() == sid:
            return entry
    raise KeyError(f"Shard {sid!r} not found in gates SSOT")


def make_check(
    check_id: str,
    status: str,
    owner_phase: str,
    detail: str = "",
    value: Any = None,
    threshold: Any = None,
) -> Dict[str, Any]:
    if status not in VALID_STATUSES:
        raise ValueError(f"Invalid status {status!r}; expected one of {VALID_STATUSES}")
    # Validate owner_phase immediately
    phase_rank(owner_phase)
    rec: Dict[str, Any] = {
        "id": check_id,
        "status": status,
        "owner_phase": owner_phase,
        "detail": detail,
    }
    if value is not None:
        rec["value"] = value
    if threshold is not None:
        rec["threshold"] = threshold
    return rec


def status_to_exit_code(status: str) -> int:
    if status == STATUS_PASS:
        return EXIT_PASS
    if status == STATUS_FAIL:
        return EXIT_FAIL
    if status in (STATUS_BLOCKED, STATUS_PENDING):
        return EXIT_BLOCKED
    raise ValueError(f"Invalid status {status!r}; expected one of {VALID_STATUSES}")


def aggregate_checks(checks: Iterable[Dict[str, Any]], current_phase: str) -> Tuple[str, int]:
    cur_rank = phase_rank(current_phase)
    has_fail = False
    has_blocked = False
    for chk in checks:
        st = chk.get("status", "")
        if st not in VALID_STATUSES:
            raise ValueError(f"Check {chk.get('id')!r} has invalid status {st!r}")
        owner = str(chk.get("owner_phase", current_phase))
        owner_r = phase_rank(owner)
        if st == STATUS_FAIL:
            has_fail = True
        elif st == STATUS_BLOCKED:
            has_blocked = True
        elif st == STATUS_PENDING and owner_r <= cur_rank:
            has_blocked = True

    if has_fail:
        return STATUS_FAIL, EXIT_FAIL
    if has_blocked:
        return STATUS_BLOCKED, EXIT_BLOCKED
    return STATUS_PASS, EXIT_PASS


def summarize_checks(checks: List[Dict[str, Any]], current_phase: str) -> Dict[str, Any]:
    overall_status, exit_code = aggregate_checks(checks, current_phase)
    counts = {st: 0 for st in VALID_STATUSES}
    for chk in checks:
        counts[chk["status"]] += 1
    return {
        "phase": current_phase,
        "status": overall_status,
        "exit_code": exit_code,
        "counts": counts,
        "checks": checks,
    }
