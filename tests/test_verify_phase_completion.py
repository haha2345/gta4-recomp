#!/usr/bin/env python3
"""
tests/test_verify_phase_completion.py

Unit tests for tools/qa/verify_phase_completion.py covering --phase A,
--phase B, --phase C, and --phase D positive/negative cases, MA.7.5 / MB.7.2 /
MC.6.2 / MD.6.2 sha256sums.txt tampering (exit 1) and self-exclusion, MA.7.6 /
MB.7.3 / MC.6.3 / MD.6.3 --json-out self-assertion bootstrap (exit 0), bijection
mismatch (exit 1), --strict unchecked (exit 2), parse error (exit 3), and real
Phase A/B/C/D plan structural validation.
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
SCRIPT = REPO_ROOT / "tools" / "qa" / "verify_phase_completion.py"
REAL_PHASE_A_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEA_实施方案与里程碑清单.md"
REAL_PHASE_B_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEB_实施方案与里程碑清单.md"
REAL_PHASE_C_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEC_实施方案与里程碑清单.md"
REAL_PHASE_D_PLAN = REPO_ROOT / "docs" / "phases" / "PHASED_实施方案与里程碑清单.md"
REAL_PHASE_E_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEE_实施方案与里程碑清单.md"
REAL_GATES = REPO_ROOT / "docs" / "y700_gates_v2.json"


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


def _write_phase_a_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASEA.md"
    content = (
        "\n".join(lines)
        + "\n\n```json phaseA-registry\n"
        + json.dumps(registry, indent=2)
        + "\n```\n"
    )
    p.write_text(content, encoding="utf-8")
    return p


def _write_phase_b_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASEB.md"
    content = (
        "\n".join(lines)
        + "\n\n```json phaseB-registry\n"
        + json.dumps(registry, indent=2)
        + "\n```\n"
    )
    p.write_text(content, encoding="utf-8")
    return p


def _write_phase_c_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASEC.md"
    content = (
        "\n".join(lines)
        + "\n\n```json phaseC-registry\n"
        + json.dumps(registry, indent=2)
        + "\n```\n"
    )
    p.write_text(content, encoding="utf-8")
    return p


def _write_phase_d_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASED.md"
    content = (
        "\n".join(lines)
        + "\n\n```json phaseD-registry\n"
        + json.dumps(registry, indent=2)
        + "\n```\n"
    )
    p.write_text(content, encoding="utf-8")
    return p


def _write_phase_e_plan(root: pathlib.Path, lines: list[str], registry: dict) -> pathlib.Path:
    p = root / "PHASEE.md"
    content = (
        "\n".join(lines)
        + "\n\n```json phaseE-registry\n"
        + json.dumps(registry, indent=2)
        + "\n```\n"
    )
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


class TestVerifyPhaseACompletion(unittest.TestCase):
    def test_phase_a_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "ma03.json").write_text(
                json.dumps(
                    {
                        "gates_valid": True,
                        "tracked_new_secret_hits": 0,
                        "tracked_secret_known_warnings": ["a", "b"],
                    }
                ),
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_a_plan(
                root,
                [
                    "- [x] `MA.0.3` [MAC-HOST] baseline snapshot",
                    "- [ ] `MA.6.1` [Y700-DEVICE] pending device item",
                ],
                {
                    "MA.0.3": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/ma03.json"],
                        "json_assertions": [
                            {"file": "ev/ma03.json", "path": "gates_valid", "op": "==", "value": True},
                            {"file": "ev/ma03.json", "path": "tracked_new_secret_hits", "op": "==", "value": 0},
                            {"file": "ev/ma03.json", "path": "tracked_secret_known_warnings", "op": "len==", "value": 2},
                        ],
                    },
                    "MA.6.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(report["phase"], "A")
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_phase_a_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_a_plan(
                root,
                ["- [ ] `MA.1.1` [MAC-HOST] not done"],
                {"MA.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["phase"], "A")
            self.assertEqual(report["unchecked_count"], 1)

    def test_phase_a_exit_1_bijection_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_a_plan(
                root,
                ["- [ ] `MA.1.1` [MAC-HOST] item"],
                {
                    "MA.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "MA.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["phase"], "A")
            self.assertFalse(report["registry_bijection_ok"])

    def test_phase_a_exit_1_missing_evidence_and_assertion_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "bad.json").write_text(json.dumps({"caught": 10}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_a_plan(
                root,
                [
                    "- [x] `MA.0.1` [MAC-HOST] missing file",
                    "- [x] `MA.4.6` [MAC-HOST] bad assertion",
                ],
                {
                    "MA.0.1": {"tag": "MAC-HOST", "required_files": ["ev/missing.txt"], "json_assertions": []},
                    "MA.4.6": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/bad.json"],
                        "json_assertions": [{"file": "ev/bad.json", "path": "caught", "op": ">=", "value": 24}],
                    },
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 2)

    def test_phase_a_ma75_sha256_tampering_and_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "proof.txt"
            artifact.write_text("clean-evidence", encoding="utf-8")
            good_sha = hashlib.sha256(b"clean-evidence").hexdigest()
            audit_out = ev / "phaseA_audit_final.json"
            sums = ev / "sha256sums.txt"
            # Include sha256sums.txt and phaseA_audit_final.json with dummy hashes
            # to verify both are excluded by Phase A self-exclusion rules.
            sums.write_text(
                f"{good_sha}  ev/proof.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phaseA_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_a_plan(
                root,
                ["- [x] `MA.7.5` [EXIT-GATE] sums"],
                {"MA.7.5": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "A",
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

            # Also verify phaseA_audit_final.json is excluded even without --json-out
            rc_no_out, report_no_out, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                ]
            )
            self.assertEqual(rc_no_out, 0)
            self.assertEqual(report_no_out["sha256_mismatches"], [])

            # Tamper artifact -> must exit 1
            artifact.write_text("tampered-evidence", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--phase", "A",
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

    def test_phase_a_ma76_self_assertion_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phaseA_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "MA.7.6": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phaseA_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phaseA_audit_final.json", "path": "exit_code", "op": "==", "value": 0},
                    ],
                }
            }

            # 1) All checked, phaseA_audit_final.json does not exist yet -> exits 0
            plan_checked = _write_phase_a_plan(root, ["- [x] `MA.7.6` [EXIT-GATE] final audit"], registry)
            self.assertFalse(audit_out.exists())
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "A",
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
            self.assertEqual(report_ok["phase"], "A")
            self.assertEqual(report_ok["exit_code"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            # 2) MA.7.6 unchecked under --strict -> exits 2
            plan_unchecked = _write_phase_a_plan(root, ["- [ ] `MA.7.6` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--phase", "A",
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

            # 3) Checked MA.7.6 + unrelated broken item -> self-assertion also fails (exit 1)
            reg_fail = dict(registry)
            reg_fail["MA.0.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_phase_a_plan(
                root,
                [
                    "- [x] `MA.0.1` [MAC-HOST] broken",
                    "- [x] `MA.7.6` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--phase", "A",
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

    def test_phase_a_exit_3_parse_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad_phaseA.md"
            # Contains phase0-registry instead of phaseA-registry -> must fail parse with exit 3
            bad_plan.write_text(
                "- [ ] `MA.0.1` [MAC-HOST] item\n\n```json phase0-registry\n{}\n```\n",
                encoding="utf-8",
            )
            rc, _, _ = _run(
                [
                    "--phase", "A",
                    "--plan", str(bad_plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                ]
            )
            self.assertEqual(rc, 3)

    def test_real_phase_a_plan_structure(self) -> None:
        rc, report, _ = _run(
            [
                "--phase", "A",
                "--plan", str(REAL_PHASE_A_PLAN),
                "--gates", str(REAL_GATES),
                "--evidence-dir", str(REPO_ROOT / "docs" / "phases" / "evidence" / "phaseA"),
                "--repo-root", str(REPO_ROOT),
                "--scope", "ALL",
            ]
        )
        self.assertEqual(rc, 0)
        self.assertEqual(report["phase"], "A")
        self.assertTrue(report["gates_file_valid"])
        self.assertEqual(report["total_checkboxes"], 42)
        self.assertEqual(report["registry_entries"], 42)
        self.assertTrue(report["registry_bijection_ok"])
        self.assertEqual(report["invalid_checked_count"], 0)


class TestVerifyPhaseBCompletion(unittest.TestCase):
    def test_phase_b_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "mb_0_1_l0.json").write_text(json.dumps({"pass": True}), encoding="utf-8")
            (ev / "mb_0_1.json").write_text(json.dumps({"total_checkboxes": 15}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_b_plan(
                root,
                [
                    "- [x] `MB.0.1` [MAC-HOST] register phase B gates",
                    "- [ ] `MB.6.1` [Y700-DEVICE] pending device TSO check",
                ],
                {
                    "MB.0.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/mb_0_1_l0.json", "ev/mb_0_1.json"],
                        "json_assertions": [
                            {"file": "ev/mb_0_1_l0.json", "path": "pass", "op": "==", "value": True},
                            {"file": "ev/mb_0_1.json", "path": "total_checkboxes", "op": "==", "value": 15},
                        ],
                    },
                    "MB.6.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(report["phase"], "B")
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_phase_b_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_b_plan(
                root,
                ["- [ ] `MB.1.1` [MAC-HOST] not done"],
                {"MB.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["phase"], "B")
            self.assertEqual(report["unchecked_count"], 1)

    def test_phase_b_exit_1_bijection_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_b_plan(
                root,
                ["- [ ] `MB.1.1` [MAC-HOST] item"],
                {
                    "MB.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "MB.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["phase"], "B")
            self.assertFalse(report["registry_bijection_ok"])

    def test_phase_b_mb72_sha256_trigger_and_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "proof.txt"
            artifact.write_text("clean-phaseB-evidence", encoding="utf-8")
            good_sha = hashlib.sha256(b"clean-phaseB-evidence").hexdigest()
            audit_out = ev / "phaseB_audit_final.json"
            sums = ev / "sha256sums.txt"
            sums.write_text(
                f"{good_sha}  ev/proof.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phaseB_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_b_plan(
                root,
                ["- [x] `MB.7.2` [EXIT-GATE] sums"],
                {"MB.7.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            # Clean pass with --json-out
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "B",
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

            # phaseB_audit_final.json excluded even without --json-out
            rc_no_out, report_no_out, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                ]
            )
            self.assertEqual(rc_no_out, 0)
            self.assertEqual(report_no_out["sha256_mismatches"], [])

            # Tamper artifact -> MB.7.2 trigger must fail with exit 1
            artifact.write_text("tampered-phaseB-evidence", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--phase", "B",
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

            # Unchecked MB.7.2 does NOT trigger sha256 verification (non-strict exits 0)
            plan_unchecked = _write_phase_b_plan(
                root,
                ["- [ ] `MB.7.2` [EXIT-GATE] sums"],
                {"MB.7.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_skip, report_skip, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(plan_unchecked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc_skip, 0)
            self.assertEqual(report_skip["sha256_mismatches"], [])

    def test_phase_b_mb73_self_assertion_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phaseB_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "MB.7.3": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phaseB_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phaseB_audit_final.json", "path": "exit_code", "op": "==", "value": 0},
                    ],
                }
            }
            plan_checked = _write_phase_b_plan(root, ["- [x] `MB.7.3` [EXIT-GATE] final audit"], registry)
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "B",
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
            self.assertEqual(report_ok["phase"], "B")
            self.assertEqual(report_ok["exit_code"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            # Unchecked MB.7.3 under --strict -> exit 2
            plan_unchecked = _write_phase_b_plan(root, ["- [ ] `MB.7.3` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--phase", "B",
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

            # Checked MB.7.3 + broken item -> exit 1
            reg_fail = dict(registry)
            reg_fail["MB.0.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_phase_b_plan(
                root,
                [
                    "- [x] `MB.0.1` [MAC-HOST] broken",
                    "- [x] `MB.7.3` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--phase", "B",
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

    def test_phase_b_exit_3_wrong_registry_block(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad_phaseB.md"
            bad_plan.write_text(
                "- [ ] `MB.0.1` [MAC-HOST] item\n\n```json phaseA-registry\n{}\n```\n",
                encoding="utf-8",
            )
            rc, _, _ = _run(
                [
                    "--phase", "B",
                    "--plan", str(bad_plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                ]
            )
            self.assertEqual(rc, 3)

    def test_real_phase_b_plan_structure(self) -> None:
        rc, report, _ = _run(
            [
                "--phase", "B",
                "--plan", str(REAL_PHASE_B_PLAN),
                "--gates", str(REAL_GATES),
                "--evidence-dir", str(REPO_ROOT / "docs" / "phases" / "evidence" / "phaseB"),
                "--repo-root", str(REPO_ROOT),
                "--scope", "ALL",
            ]
        )
        self.assertEqual(rc, 0)
        self.assertEqual(report["phase"], "B")
        self.assertTrue(report["gates_file_valid"])
        self.assertEqual(report["total_checkboxes"], 15)
        self.assertEqual(report["registry_entries"], 15)
        self.assertTrue(report["registry_bijection_ok"])
        self.assertEqual(report["invalid_checked_count"], 0)
        self.assertEqual(report["exit_code"], 0)


class TestVerifyPhaseCCompletion(unittest.TestCase):
    def test_phase_c_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "c01_l0.json").write_text(json.dumps({"pass": True}), encoding="utf-8")
            (ev / "c01.json").write_text(json.dumps({"total_checkboxes": 15}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_c_plan(
                root,
                [
                    "- [x] `MC.0.1` [MAC-HOST] register phase C gates",
                    "- [ ] `MC.5.1` [Y700-DEVICE] pending device VVL check",
                ],
                {
                    "MC.0.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/c01_l0.json", "ev/c01.json"],
                        "json_assertions": [
                            {"file": "ev/c01_l0.json", "path": "pass", "op": "==", "value": True},
                            {"file": "ev/c01.json", "path": "total_checkboxes", "op": "==", "value": 15},
                        ],
                    },
                    "MC.5.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(report["phase"], "C")
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_phase_c_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_c_plan(
                root,
                ["- [ ] `MC.1.1` [MAC-HOST] not done"],
                {"MC.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["phase"], "C")
            self.assertEqual(report["unchecked_count"], 1)

    def test_phase_c_exit_1_bijection_tag_and_duplicate_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)

            # Extra registry ID
            plan_extra = _write_phase_c_plan(
                root,
                ["- [ ] `MC.1.1` [MAC-HOST] item"],
                {
                    "MC.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "MC.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan_extra),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["phase"], "C")
            self.assertFalse(report["registry_bijection_ok"])

            # Tag mismatch
            plan_tag = _write_phase_c_plan(
                root,
                ["- [ ] `MC.5.1` [MAC-HOST] wrong tag"],
                {"MC.5.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []}},
            )
            rc_tag, report_tag, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan_tag),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_tag, 1)
            self.assertFalse(report_tag["registry_bijection_ok"])

            # Duplicate ID
            plan_dup = _write_phase_c_plan(
                root,
                [
                    "- [ ] `MC.1.1` [MAC-HOST] first",
                    "- [ ] `MC.1.1` [MAC-HOST] second",
                ],
                {"MC.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc_dup, report_dup, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan_dup),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_dup, 1)
            self.assertFalse(report_dup["registry_bijection_ok"])

    def test_phase_c_exit_1_missing_evidence_and_assertion_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "c42.json").write_text(json.dumps({"fault_cases_total": 36}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_c_plan(
                root,
                [
                    "- [x] `MC.0.1` [MAC-HOST] missing file",
                    "- [x] `MC.4.2` [MAC-HOST] bad assertion",
                ],
                {
                    "MC.0.1": {"tag": "MAC-HOST", "required_files": ["ev/missing.txt"], "json_assertions": []},
                    "MC.4.2": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/c42.json"],
                        "json_assertions": [{"file": "ev/c42.json", "path": "fault_cases_total", "op": ">=", "value": 42}],
                    },
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 2)

    def test_phase_c_mc62_sha256_trigger_and_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "proof.txt"
            artifact.write_text("clean-phaseC-evidence", encoding="utf-8")
            good_sha = hashlib.sha256(b"clean-phaseC-evidence").hexdigest()
            audit_out = ev / "phaseC_audit_final.json"
            sums = ev / "sha256sums.txt"
            sums.write_text(
                f"{good_sha}  ev/proof.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phaseC_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_c_plan(
                root,
                ["- [x] `MC.6.2` [EXIT-GATE] sums"],
                {"MC.6.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "C",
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

            rc_no_out, report_no_out, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                ]
            )
            self.assertEqual(rc_no_out, 0)
            self.assertEqual(report_no_out["sha256_mismatches"], [])

            # Tamper artifact -> MC.6.2 trigger must fail with exit 1
            artifact.write_text("tampered-phaseC-evidence", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--phase", "C",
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

            # Unchecked MC.6.2 does NOT trigger sha256 verification (non-strict exits 0)
            plan_unchecked = _write_phase_c_plan(
                root,
                ["- [ ] `MC.6.2` [EXIT-GATE] sums"],
                {"MC.6.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_skip, report_skip, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(plan_unchecked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc_skip, 0)
            self.assertEqual(report_skip["sha256_mismatches"], [])

    def test_phase_c_mc63_self_assertion_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phaseC_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "MC.6.3": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phaseC_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phaseC_audit_final.json", "path": "exit_code", "op": "==", "value": 0},
                    ],
                }
            }
            plan_checked = _write_phase_c_plan(root, ["- [x] `MC.6.3` [EXIT-GATE] final audit"], registry)
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "C",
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
            self.assertEqual(report_ok["phase"], "C")
            self.assertEqual(report_ok["exit_code"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            plan_unchecked = _write_phase_c_plan(root, ["- [ ] `MC.6.3` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--phase", "C",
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

            reg_fail = dict(registry)
            reg_fail["MC.0.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_phase_c_plan(
                root,
                [
                    "- [x] `MC.0.1` [MAC-HOST] broken",
                    "- [x] `MC.6.3` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--phase", "C",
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

    def test_phase_c_exit_3_wrong_registry_block(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad_phaseC.md"
            bad_plan.write_text(
                "- [ ] `MC.0.1` [MAC-HOST] item\n\n```json phaseB-registry\n{}\n```\n",
                encoding="utf-8",
            )
            rc, _, _ = _run(
                [
                    "--phase", "C",
                    "--plan", str(bad_plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                ]
            )
            self.assertEqual(rc, 3)

    def test_real_phase_c_plan_structure(self) -> None:
        rc, report, _ = _run(
            [
                "--phase", "C",
                "--plan", str(REAL_PHASE_C_PLAN),
                "--gates", str(REAL_GATES),
                "--evidence-dir", str(REPO_ROOT / "docs" / "phases" / "evidence" / "phaseC"),
                "--repo-root", str(REPO_ROOT),
                "--scope", "ALL",
            ]
        )
        self.assertEqual(rc, 0)
        self.assertEqual(report["phase"], "C")
        self.assertTrue(report["gates_file_valid"])
        self.assertEqual(report["total_checkboxes"], 15)
        self.assertEqual(report["registry_entries"], 15)
        self.assertTrue(report["registry_bijection_ok"])
        self.assertEqual(report["invalid_checked_count"], 0)
        self.assertEqual(report["exit_code"], 0)


class TestVerifyPhaseDCompletion(unittest.TestCase):
    def test_phase_d_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "d01_l0.json").write_text(json.dumps({"pass": True}), encoding="utf-8")
            (ev / "d01.json").write_text(json.dumps({"total_checkboxes": 15}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_d_plan(
                root,
                [
                    "- [x] `MD.0.1` [MAC-HOST] register phase D gates",
                    "- [ ] `MD.5.1` [Y700-DEVICE] pending device lifecycle check",
                ],
                {
                    "MD.0.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/d01_l0.json", "ev/d01.json"],
                        "json_assertions": [
                            {"file": "ev/d01_l0.json", "path": "pass", "op": "==", "value": True},
                            {"file": "ev/d01.json", "path": "total_checkboxes", "op": "==", "value": 15},
                        ],
                    },
                    "MD.5.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(report["phase"], "D")
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_phase_d_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_d_plan(
                root,
                ["- [ ] `MD.1.1` [MAC-HOST] not done"],
                {"MD.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["phase"], "D")
            self.assertEqual(report["unchecked_count"], 1)

    def test_phase_d_exit_1_bijection_tag_and_duplicate_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)

            plan_extra = _write_phase_d_plan(
                root,
                ["- [ ] `MD.1.1` [MAC-HOST] item"],
                {
                    "MD.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "MD.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan_extra),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["phase"], "D")
            self.assertFalse(report["registry_bijection_ok"])

            plan_tag = _write_phase_d_plan(
                root,
                ["- [ ] `MD.5.1` [MAC-HOST] wrong tag"],
                {"MD.5.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []}},
            )
            rc_tag, report_tag, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan_tag),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_tag, 1)
            self.assertFalse(report_tag["registry_bijection_ok"])

            plan_dup = _write_phase_d_plan(
                root,
                [
                    "- [ ] `MD.1.1` [MAC-HOST] first",
                    "- [ ] `MD.1.1` [MAC-HOST] second",
                ],
                {"MD.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc_dup, report_dup, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan_dup),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_dup, 1)
            self.assertFalse(report_dup["registry_bijection_ok"])

    def test_phase_d_exit_1_missing_evidence_and_assertion_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "d42.json").write_text(json.dumps({"fault_cases_total": 42}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_d_plan(
                root,
                [
                    "- [x] `MD.0.1` [MAC-HOST] missing file",
                    "- [x] `MD.4.2` [MAC-HOST] bad assertion",
                ],
                {
                    "MD.0.1": {"tag": "MAC-HOST", "required_files": ["ev/missing.txt"], "json_assertions": []},
                    "MD.4.2": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/d42.json"],
                        "json_assertions": [{"file": "ev/d42.json", "path": "fault_cases_total", "op": ">=", "value": 60}],
                    },
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 2)

    def test_phase_d_md62_sha256_trigger_and_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "proof.txt"
            artifact.write_text("clean-phaseD-evidence", encoding="utf-8")
            good_sha = hashlib.sha256(b"clean-phaseD-evidence").hexdigest()
            audit_out = ev / "phaseD_audit_final.json"
            sums = ev / "sha256sums.txt"
            sums.write_text(
                f"{good_sha}  ev/proof.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phaseD_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_d_plan(
                root,
                ["- [x] `MD.6.2` [EXIT-GATE] sums"],
                {"MD.6.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "D",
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

            rc_no_out, report_no_out, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                ]
            )
            self.assertEqual(rc_no_out, 0)
            self.assertEqual(report_no_out["sha256_mismatches"], [])

            artifact.write_text("tampered-phaseD-evidence", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--phase", "D",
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

            plan_unchecked = _write_phase_d_plan(
                root,
                ["- [ ] `MD.6.2` [EXIT-GATE] sums"],
                {"MD.6.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_skip, report_skip, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(plan_unchecked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc_skip, 0)
            self.assertEqual(report_skip["sha256_mismatches"], [])

    def test_phase_d_md63_self_assertion_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phaseD_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "MD.6.3": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phaseD_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phaseD_audit_final.json", "path": "exit_code", "op": "==", "value": 0},
                    ],
                }
            }
            plan_checked = _write_phase_d_plan(root, ["- [x] `MD.6.3` [EXIT-GATE] final audit"], registry)
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "D",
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
            self.assertEqual(report_ok["phase"], "D")
            self.assertEqual(report_ok["exit_code"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            plan_unchecked = _write_phase_d_plan(root, ["- [ ] `MD.6.3` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--phase", "D",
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

            reg_fail = dict(registry)
            reg_fail["MD.0.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_phase_d_plan(
                root,
                [
                    "- [x] `MD.0.1` [MAC-HOST] broken",
                    "- [x] `MD.6.3` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--phase", "D",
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

    def test_phase_d_exit_3_wrong_registry_block(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad_phaseD.md"
            bad_plan.write_text(
                "- [ ] `MD.0.1` [MAC-HOST] item\n\n```json phaseC-registry\n{}\n```\n",
                encoding="utf-8",
            )
            rc, _, _ = _run(
                [
                    "--phase", "D",
                    "--plan", str(bad_plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                ]
            )
            self.assertEqual(rc, 3)

    def test_real_phase_d_plan_structure(self) -> None:
        rc, report, _ = _run(
            [
                "--phase", "D",
                "--plan", str(REAL_PHASE_D_PLAN),
                "--gates", str(REAL_GATES),
                "--evidence-dir", str(REPO_ROOT / "docs" / "phases" / "evidence" / "phaseD"),
                "--repo-root", str(REPO_ROOT),
                "--scope", "ALL",
            ]
        )
        self.assertEqual(rc, 0)
        self.assertEqual(report["phase"], "D")
        self.assertTrue(report["gates_file_valid"])
        self.assertEqual(report["total_checkboxes"], 15)
        self.assertEqual(report["registry_entries"], 15)
        self.assertTrue(report["registry_bijection_ok"])
        self.assertEqual(report["invalid_checked_count"], 0)
        self.assertEqual(report["exit_code"], 0)


class TestVerifyPhaseECompletion(unittest.TestCase):
    def test_phase_e_exit_0_non_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "e01_l0.json").write_text(json.dumps({"pass": True}), encoding="utf-8")
            (ev / "e01.json").write_text(json.dumps({"total_checkboxes": 17}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_e_plan(
                root,
                [
                    "- [x] `ME.0.1` [MAC-HOST] register phase E gates",
                    "- [ ] `ME.4.1` [Y700-DEVICE] pending device IC A/B check",
                ],
                {
                    "ME.0.1": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/e01_l0.json", "ev/e01.json"],
                        "json_assertions": [
                            {"file": "ev/e01_l0.json", "path": "pass", "op": "==", "value": True},
                            {"file": "ev/e01.json", "path": "total_checkboxes", "op": "==", "value": 17},
                        ],
                    },
                    "ME.4.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(report["phase"], "E")
            self.assertTrue(report["registry_bijection_ok"])
            self.assertEqual(report["checked_count"], 1)
            self.assertEqual(report["unchecked_count"], 1)
            self.assertEqual(report["invalid_checked_count"], 0)

    def test_phase_e_exit_2_strict_with_unchecked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            plan = _write_phase_e_plan(
                root,
                ["- [ ] `ME.1.1` [MAC-HOST] not done"],
                {"ME.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc, report, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "MAC-HOST",
                    "--strict",
                ]
            )
            self.assertEqual(rc, 2)
            self.assertEqual(report["phase"], "E")
            self.assertEqual(report["unchecked_count"], 1)

    def test_phase_e_exit_1_bijection_tag_and_duplicate_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)

            plan_extra = _write_phase_e_plan(
                root,
                ["- [ ] `ME.1.1` [MAC-HOST] item"],
                {
                    "ME.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                    "ME.1.2": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan_extra),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["phase"], "E")
            self.assertFalse(report["registry_bijection_ok"])

            plan_tag = _write_phase_e_plan(
                root,
                ["- [ ] `ME.4.1` [MAC-HOST] wrong tag"],
                {"ME.4.1": {"tag": "Y700-DEVICE", "required_files": [], "json_assertions": []}},
            )
            rc_tag, report_tag, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan_tag),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_tag, 1)
            self.assertFalse(report_tag["registry_bijection_ok"])

            plan_dup = _write_phase_e_plan(
                root,
                [
                    "- [ ] `ME.1.1` [MAC-HOST] first",
                    "- [ ] `ME.1.1` [MAC-HOST] second",
                ],
                {"ME.1.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []}},
            )
            rc_dup, report_dup, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan_dup),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc_dup, 1)
            self.assertFalse(report_dup["registry_bijection_ok"])

    def test_phase_e_exit_1_missing_evidence_and_assertion_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            (ev / "e52.json").write_text(json.dumps({"fault_cases_total": 60}), encoding="utf-8")
            gates = _write_valid_gates(root)
            plan = _write_phase_e_plan(
                root,
                [
                    "- [x] `ME.0.1` [MAC-HOST] missing file",
                    "- [x] `ME.5.2` [MAC-HOST] bad assertion",
                ],
                {
                    "ME.0.1": {"tag": "MAC-HOST", "required_files": ["ev/missing.txt"], "json_assertions": []},
                    "ME.5.2": {
                        "tag": "MAC-HOST",
                        "required_files": ["ev/e52.json"],
                        "json_assertions": [{"file": "ev/e52.json", "path": "fault_cases_total", "op": ">=", "value": 75}],
                    },
                },
            )
            rc, report, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                ]
            )
            self.assertEqual(rc, 1)
            self.assertEqual(report["invalid_checked_count"], 2)

    def test_phase_e_me72_sha256_trigger_and_self_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            artifact = ev / "proof.txt"
            artifact.write_text("clean-phaseE-evidence", encoding="utf-8")
            good_sha = hashlib.sha256(b"clean-phaseE-evidence").hexdigest()
            audit_out = ev / "phaseE_audit_final.json"
            sums = ev / "sha256sums.txt"
            sums.write_text(
                f"{good_sha}  ev/proof.txt\n"
                f"{'0'*64}  ev/sha256sums.txt\n"
                f"{'f'*64}  ev/phaseE_audit_final.json\n",
                encoding="utf-8",
            )
            gates = _write_valid_gates(root)
            plan = _write_phase_e_plan(
                root,
                ["- [x] `ME.7.2` [EXIT-GATE] sums"],
                {"ME.7.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "E",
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

            rc_no_out, report_no_out, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                    "--strict",
                ]
            )
            self.assertEqual(rc_no_out, 0)
            self.assertEqual(report_no_out["sha256_mismatches"], [])

            artifact.write_text("tampered-phaseE-evidence", encoding="utf-8")
            rc_bad, report_bad, _ = _run(
                [
                    "--phase", "E",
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

            plan_unchecked = _write_phase_e_plan(
                root,
                ["- [ ] `ME.7.2` [EXIT-GATE] sums"],
                {"ME.7.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}},
            )
            rc_skip, report_skip, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(plan_unchecked),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                    "--repo-root", str(root),
                    "--scope", "ALL",
                ]
            )
            self.assertEqual(rc_skip, 0)
            self.assertEqual(report_skip["sha256_mismatches"], [])

    def test_phase_e_me73_self_assertion_bootstrap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            audit_out = ev / "phaseE_audit_final.json"
            gates = _write_valid_gates(root)
            registry = {
                "ME.7.3": {
                    "tag": "EXIT-GATE",
                    "required_files": ["ev/phaseE_audit_final.json"],
                    "json_assertions": [
                        {"file": "ev/phaseE_audit_final.json", "path": "exit_code", "op": "==", "value": 0},
                    ],
                }
            }
            plan_checked = _write_phase_e_plan(root, ["- [x] `ME.7.3` [EXIT-GATE] final audit"], registry)
            rc_ok, report_ok, _ = _run(
                [
                    "--phase", "E",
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
            self.assertEqual(report_ok["phase"], "E")
            self.assertEqual(report_ok["exit_code"], 0)
            self.assertEqual(report_ok["invalid_checked_count"], 0)
            self.assertTrue(audit_out.is_file())

            plan_unchecked = _write_phase_e_plan(root, ["- [ ] `ME.7.3` [EXIT-GATE] final audit"], registry)
            rc_un, report_un, _ = _run(
                [
                    "--phase", "E",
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

            reg_fail = dict(registry)
            reg_fail["ME.0.1"] = {
                "tag": "MAC-HOST",
                "required_files": ["ev/missing.txt"],
                "json_assertions": [],
            }
            plan_fail = _write_phase_e_plan(
                root,
                [
                    "- [x] `ME.0.1` [MAC-HOST] broken",
                    "- [x] `ME.7.3` [EXIT-GATE] final audit",
                ],
                reg_fail,
            )
            rc_fail, report_fail, _ = _run(
                [
                    "--phase", "E",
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

    def test_phase_e_exit_3_wrong_registry_block(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            ev = root / "ev"
            ev.mkdir()
            gates = _write_valid_gates(root)
            bad_plan = root / "bad_phaseE.md"
            bad_plan.write_text(
                "- [ ] `ME.0.1` [MAC-HOST] item\n\n```json phaseD-registry\n{}\n```\n",
                encoding="utf-8",
            )
            rc, _, _ = _run(
                [
                    "--phase", "E",
                    "--plan", str(bad_plan),
                    "--gates", str(gates),
                    "--evidence-dir", str(ev),
                ]
            )
            self.assertEqual(rc, 3)

    def test_real_phase_e_plan_structure(self) -> None:
        rc, report, _ = _run(
            [
                "--phase", "E",
                "--plan", str(REAL_PHASE_E_PLAN),
                "--gates", str(REAL_GATES),
                "--evidence-dir", str(REPO_ROOT / "docs" / "phases" / "evidence" / "phaseE"),
                "--repo-root", str(REPO_ROOT),
                "--scope", "ALL",
            ]
        )
        self.assertEqual(rc, 0)
        self.assertEqual(report["phase"], "E")
        self.assertTrue(report["gates_file_valid"])
        self.assertEqual(report["total_checkboxes"], 17)
        self.assertEqual(report["registry_entries"], 17)
        self.assertTrue(report["registry_bijection_ok"])
        self.assertEqual(report["invalid_checked_count"], 0)
        self.assertEqual(report["exit_code"], 0)


if __name__ == "__main__":
    unittest.main()
