#!/usr/bin/env python3
"""
tests/test_verify_phase0_completion.py

Unit tests for tools/qa/verify_phase0_completion.py covering exit codes 0/1/2/3,
all 10 JSON assertion operators, bijection validation, sha256sums.txt verification
(including self & --json-out exclusion), and invalid gates/plan inputs.
"""

from __future__ import annotations

import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "tools" / "qa" / "verify_phase0_completion.py"


def _write_valid_gates(root: pathlib.Path, version: str = "2.1.0") -> pathlib.Path:
    p = root / "y700_gates_v2.json"
    p.write_text(
        json.dumps(
            {
                "schema_version": version,
                "environments": {
                    "l0_mac_static_corpus": {},
                    "l1_mac_native_and_ndk": {},
                    "l2_y700_device_audit": {},
                    "l3_y700_device_perf": {},
                },
            }
        ),
        encoding="utf-8",
    )
    return p


def _write_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASE0.md"
    content = "\n".join(lines) + "\n\n```json phase0-registry\n" + json.dumps(registry, indent=2) + "\n```\n"
    p.write_text(content, encoding="utf-8")
    return p


def _run(args: list[str]) -> tuple[int, dict | None, str]:
    proc = subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
    )
    parsed = None
    try:
        parsed = json.loads(proc.stdout)
    except Exception:
        pass
    return proc.returncode, parsed, proc.stderr


class TestVerifyPhase0Completion(unittest.TestCase):
    def test_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "m1.json").write_text(
                json.dumps(
                    {
                        "a": 1,
                        "b": 2,
                        "c": 10,
                        "s": "ok",
                        "arr": ["x", "y"],
                        "nested": {"k": "v"},
                    }
                ),
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                [
                    "- [x] `M0.1.1` [MAC-HOST] checked item",
                    "- [ ] `M0.7.1` [Y700-DEVICE] pending device item",
                ],
                {
                    "M0.1.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/m1.json"],
                        "json_assertions": [
                            {"file": "ev/m1.json", "path": "a", "op": "==", "value": 1},
                            {"file": "ev/m1.json", "path": "a", "op": "!=", "value": 99},
                            {"file": "ev/m1.json", "path": "a", "op": "<", "value": 2},
                            {"file": "ev/m1.json", "path": "b", "op": "<=", "value": 2},
                            {"file": "ev/m1.json", "path": "c", "op": ">", "value": 5},
                            {"file": "ev/m1.json", "path": "c", "op": ">=", "value": 10},
                            {"file": "ev/m1.json", "path": "nested.k", "op": "exists", "value": True},
                            {"file": "ev/m1.json", "path": "s", "op": "in", "value": ["ok", "pass"]},
                            {"file": "ev/m1.json", "path": "arr", "op": "contains_all", "value": ["x", "y"]},
                            {"file": "ev/m1.json", "path": "arr", "op": "len==", "value": 2},
                        ],
                    },
                    "M0.7.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                ["- [ ] `M0.1.1` [MAC-HOST] not done"],
                {"M0.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["unchecked_count"], 1)

    def test_exit_1_missing_file_and_assertion_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "bad.json").write_text(json.dumps({"val": 42}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                [
                    "- [x] `M0.1.1` [MAC-HOST] missing file",
                    "- [x] `M0.1.2` [MAC-HOST] bad assertion",
                ],
                {
                    "M0.1.1": {"tag": "MAC-HOST", "required_files": ["ev/does_not_exist.txt"], "json_assertions": []},
                    "M0.1.2": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/bad.json"],
                        "json_assertions": [{"file": "ev/bad.json", "path": "val", "op": "==", "value": 100}],
                    },
                },
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 2)

    def test_exit_1_bijection_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                ["- [ ] `M0.1.1` [MAC-HOST] item"],
                {
                    "M0.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "M0.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertFalse(report["registry_bijection_ok"])

    def test_exit_1_sha256_tampered_and_pass_with_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "a.txt"
            artifact.write_text("hello", encoding="utf-8")
            good_sha = hashlib.sha256(b"hello").hexdigest()
            audit_out = ev / "phase0_audit_final.json"
            sums = ev / "sha256sums.txt"
            # Include sha256sums.txt itself and audit_out with dummy hashes to ensure exclusion works
            sums.write_text(
                f"{good_sha}  ev/a.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phase0_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                ["- [x] `M0.8.2` [EXIT-GATE] sums"],
                {"M0.8.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_ok, report_ok, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                    "--json-out", str(audit_out),
                ]
            )
            self.assertEqual(rc_ok, 0)
            self.assertEqual(report_ok["sha256_mismatches"], [])

            # Tamper file -> must exit 1
            artifact.write_text("tampered", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                    "--json-out", str(audit_out),
                ]
            )
            self.assertEqual(rc_bad, 1)
            self.assertEqual(len(report_bad["sha256_mismatches"]), 1)

    def test_exit_1_bad_gates_version(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root, version="1.0.0")
            plan = _write_plan(
                root,
                ["- [ ] `M0.1.1` [MAC-HOST] item"],
                {"M0.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertFalse(report["gates_file_valid"])

    def test_exit_3_parse_error_and_missing_plan(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad.md"
            bad_plan.write_text("no registry block here\n", encoding="utf-8")
            rc1, _, _ = _run(["--plan", str(bad_plan), "--gates", str(gates), "--evidence-dir", str(ev)])
            self.assertEqual(rc1, 3)

            rc2, _, _ = _run(["--plan", str(root / "missing.md"), "--gates", str(gates), "--evidence-dir", str(ev)])
            self.assertEqual(rc2, 3)

    def test_exit_1_bad_json_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "corrupt.json").write_text("{not valid json", encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_plan(
                root,
                ["- [x] `M0.1.1` [MAC-HOST] corrupt json"],
                {
                    "M0.1.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/corrupt.json"],
                        "json_assertions": [{"file": "ev/corrupt.json", "path": "a", "op": "==", "value": 1}],
                    }
                },
            )
            rc, report, _ = _run(
                [
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 1)

    def test_m083_self_referential_json_out_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phase0_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "M0.8.3": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phase0_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phase0_audit_final.json", "path": "unchecked_count", "op": "==", "value": 0},
                        {"file": "ev/phase0_audit_final.json", "path": "invalid_checked_count", "op": "==", "value": 0},
                    ],
                }
            }

            # 1) All checked, phase0_audit_final.json does NOT exist yet -> first strict run exits 0
            plan_checked = _write_plan(root, ["- [x] `M0.8.3` [EXIT-GATE] final audit"], registry)
            self.assertFalse(audit_out.exists())
            rc_ok, report_ok, _ = _run(
                [
                    "--plan", str(plan_checked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                    "--json-out", str(audit_out),
                ]
            )
            self.assertEqual(rc_ok, 0)
            self.assertEqual(report_ok["unchecked_count"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            # 2) M0.8.3 unchecked under --strict -> exits 2
            plan_unchecked = _write_plan(root, ["- [ ] `M0.8.3` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--plan", str(plan_unchecked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                    "--json-out", str(audit_out),
                ]
            )
            self.assertEqual(rc_un, 2)
            self.assertEqual(report_un["unchecked_count"], 1)

            # 3) Checked M0.8.3 + unrelated broken checked item -> self-assertion also fails (exit 1)
            reg_fail = dict(registry)
            reg_fail["M0.1.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_plan(
                root,
                [
                    "- [x] `M0.1.1` [MAC-HOST] broken",
                    "- [x] `M0.8.3` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--plan", str(plan_fail),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                    "--json-out", str(audit_out),
                ]
            )
            self.assertEqual(rc_fail, 1)
            self.assertEqual(report_fail["invalid_checked_count"], 2)


if __name__ == "__main__":
    unittest.main()
