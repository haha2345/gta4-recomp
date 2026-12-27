#!/usr/bin/env python3
"""
tests/test_gates_lib.py

Unit tests for tools/qa/gates_lib.py covering 4-state status aggregation,
phase ordering (0 < A < B < C < D < E < F), exit code contract (0/1/2/3),
and strict schema_version=="2.1.0" loading from docs/y700_gates_v2.json.
"""

from __future__ import annotations

import json
import pathlib
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools" / "qa"))

import gates_lib as gl  # noqa: E402

REAL_GATES = REPO_ROOT / "docs" / "y700_gates_v2.json"


class TestGatesLib(unittest.TestCase):
    def test_phase_ordering(self) -> None:
        ordered = ["0", "A", "B", "C", "D", "E", "F"]
        ranks = [gl.phase_rank(p) for p in ordered]
        self.assertEqual(ranks, [0, 1, 2, 3, 4, 5, 6])
        self.assertTrue(gl.is_phase_required("0", "A"))
        self.assertTrue(gl.is_phase_required("A", "A"))
        self.assertFalse(gl.is_phase_required("B", "A"))
        self.assertFalse(gl.is_phase_required("F", "C"))
        with self.assertRaises(ValueError):
            gl.phase_rank("Z")

    def test_load_real_gates_and_lookup(self) -> None:
        gates = gl.load_gates(REAL_GATES)
        self.assertEqual(gates["schema_version"], "2.1.0")
        self.assertEqual(
            gl.lookup_gate(gates, "environments.l1_mac_native_and_ndk.native_macos_arm64.smoke_checks_expected_macos_metal"),
            86,
        )
        s00 = gl.get_shard_spec(gates, "S00")
        self.assertEqual(s00["timeout_sec"], 240)
        self.assertEqual(s00["golden_ssim_min"], 0.92)
        with self.assertRaises(KeyError):
            gl.get_shard_spec(gates, "S99")

    def test_load_gates_rejects_wrong_schema(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bad = pathlib.Path(td) / "bad.json"
            bad.write_text(json.dumps({"schema_version": "2.0.0", "environments": {}}), encoding="utf-8")
            with self.assertRaises(ValueError):
                gl.load_gates(bad)

    def test_aggregate_future_pending_allows_pass(self) -> None:
        checks = [
            gl.make_check("smoke", gl.STATUS_PASS, "A"),
            gl.make_check("tso_litmus", gl.STATUS_PENDING, "B"),
            gl.make_check("golden", gl.STATUS_PENDING, "F"),
        ]
        status, rc = gl.aggregate_checks(checks, current_phase="A")
        self.assertEqual(status, gl.STATUS_PASS)
        self.assertEqual(rc, gl.EXIT_PASS)

    def test_aggregate_current_pending_or_blocked_returns_exit_2(self) -> None:
        checks = [
            gl.make_check("smoke", gl.STATUS_PASS, "A"),
            gl.make_check("l0", gl.STATUS_PENDING, "A"),
        ]
        status, rc = gl.aggregate_checks(checks, current_phase="A")
        self.assertEqual(status, gl.STATUS_BLOCKED)
        self.assertEqual(rc, gl.EXIT_BLOCKED)

        checks_blk = [
            gl.make_check("smoke", gl.STATUS_PASS, "A"),
            gl.make_check("env", gl.STATUS_BLOCKED, "B"),
        ]
        status2, rc2 = gl.aggregate_checks(checks_blk, current_phase="A")
        self.assertEqual(status2, gl.STATUS_BLOCKED)
        self.assertEqual(rc2, gl.EXIT_BLOCKED)

    def test_aggregate_fail_overrides_blocked_and_pending(self) -> None:
        checks = [
            gl.make_check("smoke", gl.STATUS_FAIL, "A"),
            gl.make_check("env", gl.STATUS_BLOCKED, "A"),
            gl.make_check("golden", gl.STATUS_PENDING, "F"),
        ]
        status, rc = gl.aggregate_checks(checks, current_phase="A")
        self.assertEqual(status, gl.STATUS_FAIL)
        self.assertEqual(rc, gl.EXIT_FAIL)

    def test_status_to_exit_code(self) -> None:
        self.assertEqual(gl.status_to_exit_code(gl.STATUS_PASS), 0)
        self.assertEqual(gl.status_to_exit_code(gl.STATUS_FAIL), 1)
        self.assertEqual(gl.status_to_exit_code(gl.STATUS_BLOCKED), 2)
        self.assertEqual(gl.status_to_exit_code(gl.STATUS_PENDING), 2)
        with self.assertRaises(ValueError):
            gl.status_to_exit_code("UNKNOWN")

    def test_summarize_checks_shape(self) -> None:
        checks = [
            gl.make_check("a", gl.STATUS_PASS, "A", value=86, threshold=86),
            gl.make_check("b", gl.STATUS_PENDING, "B", detail="Phase B"),
        ]
        summary = gl.summarize_checks(checks, current_phase="A")
        self.assertEqual(summary["status"], "PASS")
        self.assertEqual(summary["exit_code"], 0)
        self.assertEqual(summary["counts"]["PASS"], 1)
        self.assertEqual(summary["counts"]["PENDING"], 1)


if __name__ == "__main__":
    unittest.main()
