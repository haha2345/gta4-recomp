#!/usr/bin/env python3
"""
tools/qa/verify_phase_completion.py

Pure Python 3 stdlib completion & anti-omission auditor for GTA IV Recomp Y700
Phase 0, Phase A, Phase B, Phase C, Phase D, and Phase E (v2.1 SSOT). Zero third-party pip dependencies.

Exit codes:
  0  All checks passed (non-strict mode allows unchecked [ ] items)
  1  Validation failure (broken/empty evidence, failed assertion, bijection mismatch,
     duplicate/invalid ID/tag, invalid gates file, or sha256sums.txt mismatch)
  2  --strict mode enabled and at least one in-scope item is unchecked [ ]
  3  CLI argument, missing input file, or markdown/JSON parse error
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys
from typing import Any, Dict, List, Optional, Tuple

PHASE_CONFIGS: Dict[str, Dict[str, str]] = {
    "0": {
        "id_pattern": r"M0\.\d+\.\d+",
        "registry_name": "phase0-registry",
        "audit_filename": "phase0_audit_final.json",
        "sha256_trigger_id": "M0.8.2",
        "default_evidence_dir": "docs/phases/evidence/phase0",
    },
    "A": {
        "id_pattern": r"MA\.\d+\.\d+",
        "registry_name": "phaseA-registry",
        "audit_filename": "phaseA_audit_final.json",
        "sha256_trigger_id": "MA.7.5",
        "default_evidence_dir": "docs/phases/evidence/phaseA",
    },
    "B": {
        "id_pattern": r"MB\.\d+\.\d+",
        "registry_name": "phaseB-registry",
        "audit_filename": "phaseB_audit_final.json",
        "sha256_trigger_id": "MB.7.2",
        "default_evidence_dir": "docs/phases/evidence/phaseB",
    },
    "C": {
        "id_pattern": r"MC\.\d+\.\d+",
        "registry_name": "phaseC-registry",
        "audit_filename": "phaseC_audit_final.json",
        "sha256_trigger_id": "MC.6.2",
        "default_evidence_dir": "docs/phases/evidence/phaseC",
    },
    "D": {
        "id_pattern": r"MD\.\d+\.\d+",
        "registry_name": "phaseD-registry",
        "audit_filename": "phaseD_audit_final.json",
        "sha256_trigger_id": "MD.6.2",
        "default_evidence_dir": "docs/phases/evidence/phaseD",
    },
    "E": {
        "id_pattern": r"ME\.\d+\.\d+",
        "registry_name": "phaseE-registry",
        "audit_filename": "phaseE_audit_final.json",
        "sha256_trigger_id": "ME.7.2",
        "default_evidence_dir": "docs/phases/evidence/phaseE",
    },
}

VALID_PHASES = tuple(PHASE_CONFIGS.keys())
VALID_SCOPES = ("MAC-HOST", "Y700-DEVICE", "EXIT-GATE", "ALL")
REQUIRED_ENV_KEYS = (
    "l0_mac_static_corpus",
    "l1_mac_native_and_ndk",
    "l2_y700_device_audit",
    "l3_y700_device_perf",
)


def get_phase_config(phase: str) -> Dict[str, str]:
    if phase not in PHASE_CONFIGS:
        raise ValueError(f"Unsupported phase {phase!r}; expected one of {VALID_PHASES}")
    return PHASE_CONFIGS[phase]


def build_phase_regexes(
    phase: str,
) -> Tuple[re.Pattern[str], re.Pattern[str], re.Pattern[str]]:
    cfg = get_phase_config(phase)
    id_pat = cfg["id_pattern"]
    reg_name = re.escape(cfg["registry_name"])
    checkbox_re = re.compile(
        rf"^- \[(?P<state>[ xX])\] `?(?P<id>{id_pat})`?\s+`?\[(?P<tag>MAC-HOST|Y700-DEVICE|EXIT-GATE)\]`?\s+(?P<desc>.+)$"
    )
    any_checkbox_re = re.compile(
        rf"^- \[[ xX]\]\s+`?({id_pat})`?\s+`?\[([^\]]+)\]`?"
    )
    registry_block_re = re.compile(
        rf"```json\s+{reg_name}\s*\n(.*?)\n```", re.DOTALL
    )
    return checkbox_re, any_checkbox_re, registry_block_re


# Default Phase 0 regexes kept for backward compatibility
CHECKBOX_RE, ANY_M0_CHECKBOX_RE, REGISTRY_BLOCK_RE = build_phase_regexes("0")


def parse_plan(
    plan_text: str,
    phase: str = "0",
) -> Tuple[List[Dict[str, Any]], Dict[str, Any], List[str]]:
    cfg = get_phase_config(phase)
    checkbox_re, any_checkbox_re, registry_block_re = build_phase_regexes(phase)
    reg_name = cfg["registry_name"]

    errors: List[str] = []
    checkboxes: List[Dict[str, Any]] = []
    seen_ids: set[str] = set()

    for lineno, line in enumerate(plan_text.splitlines(), 1):
        m = checkbox_re.match(line)
        if m:
            mid = m.group("id")
            if mid in seen_ids:
                errors.append(f"duplicate checkbox id {mid} at line {lineno}")
            seen_ids.add(mid)
            checkboxes.append(
                {
                    "id": mid,
                    "tag": m.group("tag"),
                    "checked": m.group("state").lower() == "x",
                    "line": str(lineno),
                }
            )
            continue

        # Detect checkboxes with invalid tag format
        bad = any_checkbox_re.match(line)
        if bad:
            errors.append(f"invalid tag '{bad.group(2)}' for {bad.group(1)} at line {lineno}")

    reg_matches = registry_block_re.findall(plan_text)
    if len(reg_matches) != 1:
        raise ValueError(f"Expected exactly 1 {reg_name} JSON block, found {len(reg_matches)}")
    registry = json.loads(reg_matches[0])
    if not isinstance(registry, dict):
        raise ValueError(f"{reg_name} block must be a JSON object")

    return checkboxes, registry, errors


def lookup_json_path(doc: Any, dotted_path: str) -> Tuple[bool, Any]:
    cur = doc
    for part in dotted_path.split("."):
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        elif isinstance(cur, list):
            try:
                idx = int(part)
            except ValueError:
                return False, None
            if 0 <= idx < len(cur):
                cur = cur[idx]
            else:
                return False, None
        else:
            return False, None
    return True, cur


def eval_assertion(doc: Any, assertion: Dict[str, Any]) -> Tuple[bool, str]:
    path = assertion.get("path", "")
    op = assertion.get("op", "")
    expected = assertion.get("value")
    found, actual = lookup_json_path(doc, path)

    if op == "exists":
        want = bool(expected)
        ok = found == want
        return ok, f"{path} exists={found} (expected {want})"

    if not found:
        return False, f"{path} missing in JSON"

    if op == "==":
        return actual == expected, f"{path}={actual!r} == {expected!r}"
    if op == "!=":
        return actual != expected, f"{path}={actual!r} != {expected!r}"
    if op == "<":
        return actual < expected, f"{path}={actual!r} < {expected!r}"
    if op == "<=":
        return actual <= expected, f"{path}={actual!r} <= {expected!r}"
    if op == ">":
        return actual > expected, f"{path}={actual!r} > {expected!r}"
    if op == ">=":
        return actual >= expected, f"{path}={actual!r} >= {expected!r}"
    if op == "in":
        ok = actual in expected
        return ok, f"{path}={actual!r} in {expected!r}"
    if op == "contains_all":
        if isinstance(actual, dict):
            ok = all(k in actual for k in expected)
        elif isinstance(actual, (list, tuple, set)):
            ok = all(k in actual for k in expected)
        else:
            ok = False
        return ok, f"{path} contains_all {expected!r}"
    if op == "len==":
        try:
            actual_len = len(actual)
        except TypeError:
            return False, f"{path} has no len()"
        return actual_len == expected, f"len({path})={actual_len} == {expected}"

    return False, f"unsupported operator {op!r} for {path}"


def verify_sha256sums(
    sums_path: pathlib.Path,
    repo_root: pathlib.Path,
    json_out_path: Optional[pathlib.Path],
    phase: str = "0",
) -> List[str]:
    cfg = get_phase_config(phase)
    audit_filename = cfg["audit_filename"]

    mismatches: List[str] = []
    if not sums_path.is_file():
        return [f"missing sha256sums file: {sums_path}"]

    sums_resolved = sums_path.resolve()
    json_out_resolved = json_out_path.resolve() if json_out_path else None

    for lineno, raw_line in enumerate(sums_path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            mismatches.append(f"sha256sums.txt:{lineno}: malformed line")
            continue
        expected_hash = parts[0].lower()
        target_rel = parts[1].lstrip("*").strip()
        target_path = pathlib.Path(target_rel)
        if not target_path.is_absolute():
            cand_local = sums_path.parent / target_rel
            cand_root = repo_root / target_rel
            if cand_root.exists():
                target_path = cand_root
            else:
                target_path = cand_local

        resolved = target_path.resolve()
        if resolved == sums_resolved:
            continue
        if json_out_resolved is not None and resolved == json_out_resolved:
            continue
        if target_path.name == audit_filename:
            continue

        if not target_path.is_file():
            mismatches.append(f"sha256sums.txt:{lineno}: missing file {target_rel}")
            continue

        actual_hash = hashlib.sha256(target_path.read_bytes()).hexdigest().lower()
        if actual_hash != expected_hash:
            mismatches.append(
                f"sha256sums.txt:{lineno}: mismatch for {target_rel} "
                f"(expected {expected_hash}, got {actual_hash})"
            )

    return mismatches


def validate_gates(gates_path: pathlib.Path) -> Tuple[bool, List[str]]:
    errors: List[str] = []
    try:
        data = json.loads(gates_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return False, [f"failed to parse gates JSON: {exc}"]

    if not isinstance(data, dict):
        return False, ["gates JSON root must be an object"]

    if data.get("schema_version") != "2.1.0":
        errors.append(f"gates schema_version={data.get('schema_version')!r} != '2.1.0'")

    envs = data.get("environments")
    if not isinstance(envs, dict):
        errors.append("gates missing 'environments' object")
    else:
        for key in REQUIRED_ENV_KEYS:
            if key not in envs:
                errors.append(f"gates missing environments.{key}")

    return len(errors) == 0, errors


def run_audit(
    plan_path: pathlib.Path,
    gates_path: pathlib.Path,
    evidence_dir: pathlib.Path,
    repo_root: pathlib.Path,
    scope: str = "ALL",
    strict: bool = False,
    json_out: Optional[pathlib.Path] = None,
    phase: str = "0",
) -> Tuple[int, Dict[str, Any]]:
    try:
        cfg = get_phase_config(phase)
    except ValueError as exc:
        return 3, {"error": str(exc)}

    if not plan_path.is_file():
        return 3, {"error": f"plan file not found: {plan_path}"}
    if not gates_path.is_file():
        return 3, {"error": f"gates file not found: {gates_path}"}

    try:
        plan_text = plan_path.read_text(encoding="utf-8")
        checkboxes, registry, parse_errors = parse_plan(plan_text, phase=phase)
    except Exception as exc:
        return 3, {"error": f"parse error: {exc}"}

    errors: List[str] = list(parse_errors)
    gates_valid, gate_errors = validate_gates(gates_path)
    errors.extend(gate_errors)

    # Strict 1:1 bijection check between markdown checkboxes and phase registry
    cb_map = {cb["id"]: cb for cb in checkboxes}
    reg_ids = set(registry.keys())
    cb_ids = set(cb_map.keys())
    only_in_md = sorted(cb_ids - reg_ids)
    only_in_reg = sorted(reg_ids - cb_ids)
    tag_mismatches = sorted(
        mid for mid in (cb_ids & reg_ids) if cb_map[mid]["tag"] != registry[mid].get("tag")
    )
    if only_in_md:
        errors.append(f"ids in markdown but missing from registry: {only_in_md}")
    if only_in_reg:
        errors.append(f"ids in registry but missing from markdown: {only_in_reg}")
    if tag_mismatches:
        errors.append(f"tag mismatches between markdown and registry: {tag_mismatches}")

    bijection_ok = (not only_in_md) and (not only_in_reg) and (not tag_mismatches) and (not parse_errors)

    in_scope = [
        cb for cb in checkboxes if scope == "ALL" or cb["tag"] == scope
    ]
    checked_count = 0
    unchecked_ids: List[str] = []
    invalid_checked: List[Dict[str, Any]] = []
    json_cache: Dict[pathlib.Path, Any] = {}
    json_out_resolved = json_out.resolve() if json_out is not None else None
    self_assertions: List[Tuple[str, Dict[str, Any]]] = []

    for cb in in_scope:
        mid = cb["id"]
        if not cb["checked"]:
            unchecked_ids.append(mid)
            continue

        checked_count += 1
        item_errs: List[str] = []
        reg_entry = registry.get(mid)
        if reg_entry is None:
            item_errs.append("missing registry entry")
        else:
            for req in reg_entry.get("required_files", []):
                fp = repo_root / req
                if json_out_resolved is not None and fp.resolve() == json_out_resolved:
                    continue
                if not fp.is_file():
                    item_errs.append(f"missing required file: {req}")
                elif fp.stat().st_size == 0:
                    item_errs.append(f"empty required file: {req}")

            for assertion in reg_entry.get("json_assertions", []):
                af_rel = assertion.get("file", "")
                af_path = repo_root / af_rel
                if json_out_resolved is not None and af_path.resolve() == json_out_resolved:
                    self_assertions.append((mid, assertion))
                    continue
                if not af_path.is_file():
                    item_errs.append(f"missing assertion file: {af_rel}")
                    continue
                if af_path not in json_cache:
                    try:
                        json_cache[af_path] = json.loads(af_path.read_text(encoding="utf-8"))
                    except Exception as exc:
                        item_errs.append(f"invalid JSON in {af_rel}: {exc}")
                        continue
                ok, detail = eval_assertion(json_cache[af_path], assertion)
                if not ok:
                    item_errs.append(f"assertion failed in {af_rel}: {detail}")

        if item_errs:
            invalid_checked.append({"id": mid, "errors": item_errs})

    # Verify sha256sums.txt if the phase trigger milestone (M0.8.2 / MA.7.5 / MB.7.2 / MC.6.2 / MD.6.2 / ME.7.2) is checked
    sha256_mismatches: List[str] = []
    sums_path = evidence_dir / "sha256sums.txt"
    trigger_id = cfg["sha256_trigger_id"]
    trigger_checked = cb_map.get(trigger_id, {}).get("checked", False)
    if (trigger_checked and (scope in ("EXIT-GATE", "ALL"))) or (sums_path.is_file() and trigger_checked):
        sha256_mismatches = verify_sha256sums(sums_path, repo_root, json_out, phase=phase)
        if sha256_mismatches:
            errors.extend(sha256_mismatches)

    if (not gates_valid) or (not bijection_ok) or invalid_checked or sha256_mismatches or parse_errors:
        exit_code = 1
    elif strict and unchecked_ids:
        exit_code = 2
    else:
        exit_code = 0

    report = {
        "schema_version": "2.1.0",
        "phase": phase,
        "scope": scope,
        "strict": strict,
        "gates_file_valid": gates_valid,
        "total_checkboxes": len(checkboxes),
        "registry_entries": len(registry),
        "registry_bijection_ok": bijection_ok,
        "in_scope_total": len(in_scope),
        "checked_count": checked_count,
        "unchecked_count": len(unchecked_ids),
        "unchecked_ids": unchecked_ids,
        "invalid_checked_count": len(invalid_checked),
        "invalid_checked": invalid_checked,
        "sha256_mismatches": sha256_mismatches,
        "errors": errors,
        "exit_code": exit_code,
    }

    if self_assertions:
        self_failures: Dict[str, List[str]] = {}
        for mid, assertion in self_assertions:
            ok, detail = eval_assertion(report, assertion)
            if not ok:
                af_rel = assertion.get("file", "")
                self_failures.setdefault(mid, []).append(f"assertion failed in {af_rel}: {detail}")
        if self_failures:
            inv_by_id = {entry["id"]: entry for entry in invalid_checked}
            for mid, errs in self_failures.items():
                if mid in inv_by_id:
                    inv_by_id[mid]["errors"].extend(errs)
                else:
                    entry = {"id": mid, "errors": errs}
                    invalid_checked.append(entry)
                    inv_by_id[mid] = entry
            report["invalid_checked_count"] = len(invalid_checked)
            exit_code = 1
            report["exit_code"] = 1

    return exit_code, report


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify GTA IV Recomp Y700 phase completion (Phase 0 / A / B / C / D / E)"
    )
    parser.add_argument(
        "--phase",
        choices=VALID_PHASES,
        default="0",
        help="Target phase to audit ('0', 'A', 'B', 'C', 'D', or 'E'; default: '0')",
    )
    parser.add_argument("--plan", required=True, help="Path to PHASE*_实施方案与里程碑清单.md")
    parser.add_argument("--gates", required=True, help="Path to docs/y700_gates_v2.json")
    parser.add_argument(
        "--evidence-dir",
        default=None,
        help="Path to phase evidence directory (defaults to docs/phases/evidence/phase{0|A|B|C|D|E})",
    )
    parser.add_argument(
        "--repo-root",
        default=".",
        help="Repository root directory for resolving required_files paths",
    )
    parser.add_argument("--scope", choices=VALID_SCOPES, default="ALL")
    parser.add_argument("--strict", action="store_true", help="Fail (exit 2) if any in-scope item is unchecked")
    parser.add_argument("--json-out", help="Write audit JSON report to this path")
    args = parser.parse_args(argv)

    cfg = get_phase_config(args.phase)
    evidence_dir = pathlib.Path(args.evidence_dir or cfg["default_evidence_dir"])
    json_out_path = pathlib.Path(args.json_out) if args.json_out else None

    exit_code, report = run_audit(
        plan_path=pathlib.Path(args.plan),
        gates_path=pathlib.Path(args.gates),
        evidence_dir=evidence_dir,
        repo_root=pathlib.Path(args.repo_root),
        scope=args.scope,
        strict=args.strict,
        json_out=json_out_path,
        phase=args.phase,
    )

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if json_out_path is not None and exit_code != 3:
        json_out_path.parent.mkdir(parents=True, exist_ok=True)
        json_out_path.write_text(rendered + "\n", encoding="utf-8")

    print(rendered)
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
