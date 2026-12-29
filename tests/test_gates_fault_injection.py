#!/usr/bin/env python3
"""
tests/test_gates_fault_injection.py

Unit test wrapper ensuring the full phase-aware fault-injection suite
(Phase E: >=75 negative + >=12 positive controls; Phase D: >=60 + >=10;
Phase C: >=42 + >=8; Phase B: >=34 + >=7)
passes end-to-end against real repository gate entrypoints.
"""

from __future__ import annotations

import pathlib
import sys
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools" / "qa"))

import run_gate_fault_injection as fi  # noqa: E402


class TestGatesFaultInjection(unittest.TestCase):
    def test_all_faults_caught_and_positive_controls_pass_phase_e(self) -> None:
        report = fi.run_suite(phase="E")
        missed = [f for f in report["faults"] if not f["caught"]]
        failed_pos = [p for p in report["positive_controls"] if not p["pass"]]
        self.assertEqual(missed, [], f"Missed faults: {missed}")
        self.assertEqual(failed_pos, [], f"Failed positive controls: {failed_pos}")
        self.assertEqual(report["phase"], "E")
        self.assertGreaterEqual(report["total"], 75)
        self.assertEqual(report["caught"], report["total"])
        self.assertTrue(report["all_caught"])
        self.assertGreaterEqual(report["positive_controls_total"], 12)
        self.assertEqual(report["positive_controls_passed"], report["positive_controls_total"])
        self.assertTrue(report["all_positive_controls_passed"])

    def test_all_faults_caught_and_positive_controls_pass_phase_d(self) -> None:
        report = fi.run_suite(phase="D")
        missed = [f for f in report["faults"] if not f["caught"]]
        failed_pos = [p for p in report["positive_controls"] if not p["pass"]]
        self.assertEqual(missed, [], f"Missed faults: {missed}")
        self.assertEqual(failed_pos, [], f"Failed positive controls: {failed_pos}")
        self.assertEqual(report["phase"], "D")
        self.assertGreaterEqual(report["total"], 60)
        self.assertEqual(report["caught"], report["total"])
        self.assertTrue(report["all_caught"])
        self.assertGreaterEqual(report["positive_controls_total"], 10)
        self.assertEqual(report["positive_controls_passed"], report["positive_controls_total"])
        self.assertTrue(report["all_positive_controls_passed"])

    def test_phase_c_compatibility(self) -> None:
        report = fi.run_suite(phase="C")
        missed = [f for f in report["faults"] if not f["caught"]]
        failed_pos = [p for p in report["positive_controls"] if not p["pass"]]
        self.assertEqual(missed, [], f"Missed faults: {missed}")
        self.assertEqual(failed_pos, [], f"Failed positive controls: {failed_pos}")
        self.assertEqual(report["phase"], "C")
        self.assertGreaterEqual(report["total"], 42)
        self.assertEqual(report["caught"], report["total"])
        self.assertTrue(report["all_caught"])
        self.assertGreaterEqual(report["positive_controls_total"], 8)
        self.assertEqual(report["positive_controls_passed"], report["positive_controls_total"])
        self.assertTrue(report["all_positive_controls_passed"])

    def test_phase_b_compatibility(self) -> None:
        report = fi.run_suite(phase="B")
        self.assertEqual(report["phase"], "B")
        self.assertGreaterEqual(report["total"], 34)
        self.assertTrue(report["all_caught"])
        self.assertGreaterEqual(report["positive_controls_total"], 7)
        self.assertTrue(report["all_positive_controls_passed"])


if __name__ == "__main__":
    unittest.main()
