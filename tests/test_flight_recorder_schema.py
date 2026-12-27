#!/usr/bin/env python3
"""
tests/test_flight_recorder_schema.py

Unit and fault-injection test suite for Phase B MB.4.1 (D-B6) Flight Recorder
validator (tools/qa/verify_flight_recorder.py):
  - Valid present_stall & startup_stall hang_dump_*.json schemas
  - Missing-field & threshold/type fault injection across every required field
  - Valid 5-bucket >33.0ms jank_spike_*.jsonl schemas
  - Missing-bucket, sub-threshold, empty, and corrupt JSONL fault injection
  - Static SIGUSR2 async-signal-safety audit positive control & TLS/dladdr/lock/
    heap/stdio fault injection
  - CLI replay exit-code checks (--hang-json, --jank-jsonl, --source)
"""

from __future__ import annotations

import copy
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
from typing import Any, Dict

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
QA_DIR = REPO_ROOT / "tools" / "qa"
if str(QA_DIR) not in sys.path:
    sys.path.insert(0, str(QA_DIR))

import verify_flight_recorder as vfr  # noqa: E402

GATES_PATH = REPO_ROOT / "docs" / "y700_gates_v2.json"
FR_SOURCE_PATH = REPO_ROOT / "runtime" / "core" / "flight_recorder.c"
VALIDATOR_SCRIPT = QA_DIR / "verify_flight_recorder.py"


def _make_valid_hang_dump(kind: str = "present_stall") -> Dict[str, Any]:
    is_present = kind == "present_stall"
    return {
        "schema_version": "2.1.0",
        "timestamp_ms": 1735300000123,
        "watchdog_kind": kind,
        "stalled_duration_ms": 2150 if is_present else 30120,
        "present_frame": 144 if is_present else 0,
        "therm_stage": 1,
        "sample_wait_us": 420,
        "build_id": "bc9793605114f9dbbd502fb153fdca0f7c75b988",
        "lib_base_hex": "0x0000007a10000000",
        "lib_end_hex": "0x0000007a14000000",
        "guest_eip_va": "0x01290780",
        "threads_arm64_pc_lr_x28": [
            {
                "name": "GTA4_Main",
                "ktid": 18420,
                "is_lifted": True,
                "pc": "0x0000007a10245678",
                "lr": "0x0000007a10245610",
                "x28": "0x0000002000000000",
                "pc_rel": "0x0000000000245678",
                "lr_rel": "0x0000000000245610",
                "guest_eip_va": "0x01290780",
                "sampled_ok": True,
            },
            {
                "name": "GTA4_Telemetry",
                "ktid": 18425,
                "is_lifted": False,
                "pc": "0x0000007b00112234",
                "lr": "0x0000007a10098800",
                "x28": "0x1122334455667788",
                "pc_rel": "0x0000000000000000",
                "lr_rel": "0x0000000000098800",
                "guest_eip_va": "0x00000000",
                "sampled_ok": True,
            },
        ],
        "last_d3d9_vk_breadcrumbs": [
            {
                "seq": 10,
                "ts_mono_us": 8123456,
                "ktid": 18420,
                "tag": "vk_queue_submit",
                "arg0": 144,
                "arg1": 912,
                "arg0_hex": "0x00000090",
                "arg1_hex": "0x00000390",
            },
            {
                "seq": 11,
                "ts_mono_us": 8123890,
                "ktid": 18420,
                "tag": "vk_queue_present",
                "arg0": 144,
                "arg1": 0,
                "arg0_hex": "0x00000090",
                "arg1_hex": "0x00000000",
            },
        ],
    }


def _make_valid_jank_record(frame: int = 42, frame_ms: float = 47.25) -> Dict[str, Any]:
    return {
        "timestamp_ms": 1735300005000 + frame,
        "present_frame": frame,
        "frame_ms": frame_ms,
        "pso_compile_ms": 18.5,
        "stream_io_decompress_ms": 9.25,
        "cpu_logic_ms": 14.0,
        "gpu_present_ms": 5.5,
        "therm_stage": 1,
        "dominant_bucket": "pso_compile_ms",
    }


class FlightRecorderSchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.policy = vfr.load_flight_recorder_policy(GATES_PATH)

    def test_valid_present_and_startup_hang_dumps(self) -> None:
        for kind in ("present_stall", "startup_stall"):
            with self.subTest(kind=kind):
                errs = vfr.validate_hang_dump_dict(_make_valid_hang_dump(kind), self.policy)
                self.assertEqual(errs, [])

    def test_hang_dump_missing_each_required_field_rejected(self) -> None:
        req_fields = list(self.policy["hang_watchdog"]["required_fields"]) + [
            "watchdog_kind",
            "lib_base_hex",
        ]
        for field in req_fields:
            with self.subTest(missing_field=field):
                bad = _make_valid_hang_dump("present_stall")
                del bad[field]
                errs = vfr.validate_hang_dump_dict(bad, self.policy)
                self.assertTrue(len(errs) > 0, f"missing {field} was not caught")

    def test_hang_dump_missing_each_thread_field_rejected(self) -> None:
        thread_fields = (
            "name",
            "ktid",
            "is_lifted",
            "pc",
            "lr",
            "x28",
            "pc_rel",
            "lr_rel",
            "guest_eip_va",
            "sampled_ok",
        )
        for tfield in thread_fields:
            with self.subTest(missing_thread_field=tfield):
                bad = _make_valid_hang_dump("present_stall")
                del bad["threads_arm64_pc_lr_x28"][0][tfield]
                errs = vfr.validate_hang_dump_dict(bad, self.policy)
                self.assertTrue(len(errs) > 0, f"missing thread.{tfield} was not caught")

    def test_hang_dump_semantic_fault_injections(self) -> None:
        # 1. Stalled duration below 2000ms threshold for present_stall
        bad_short = _make_valid_hang_dump("present_stall")
        bad_short["stalled_duration_ms"] = 1999
        self.assertTrue(len(vfr.validate_hang_dump_dict(bad_short, self.policy)) > 0)

        # 2. Non-lifted thread claiming non-zero guest_eip_va
        bad_non_lifted = _make_valid_hang_dump("present_stall")
        bad_non_lifted["threads_arm64_pc_lr_x28"][1]["guest_eip_va"] = "0x00D91234"
        self.assertTrue(len(vfr.validate_hang_dump_dict(bad_non_lifted, self.policy)) > 0)

        # 3. sample_wait_us exceeding 25ms (25000us) budget
        bad_wait = _make_valid_hang_dump("present_stall")
        bad_wait["sample_wait_us"] = 26000
        self.assertTrue(len(vfr.validate_hang_dump_dict(bad_wait, self.policy)) > 0)

        # 4. Invalid non-hex build_id ("unknown")
        bad_bid = _make_valid_hang_dump("present_stall")
        bad_bid["build_id"] = "unknown"
        self.assertTrue(len(vfr.validate_hang_dump_dict(bad_bid, self.policy)) > 0)

        # 5. Breadcrumb ring overflow (> 64 entries)
        bad_bcs = _make_valid_hang_dump("present_stall")
        bad_bcs["last_d3d9_vk_breadcrumbs"] = [
            {"tag": "vk_draw", "arg0": i, "arg1": 0} for i in range(65)
        ]
        self.assertTrue(len(vfr.validate_hang_dump_dict(bad_bcs, self.policy)) > 0)

    def test_valid_jank_spike_jsonl(self) -> None:
        lines = "\n".join(
            [
                json.dumps(_make_valid_jank_record(11, 34.1)),
                json.dumps(_make_valid_jank_record(42, 52.8)),
            ]
        )
        ok, errs, recs = vfr.validate_jank_spike_jsonl_text(lines + "\n", self.policy)
        self.assertTrue(ok, f"unexpected errors: {errs}")
        self.assertEqual(len(recs), 2)

    def test_jank_spike_missing_each_attribution_bucket_rejected(self) -> None:
        buckets = list(self.policy["jank_spike_recorder"]["attribution_buckets"])
        self.assertEqual(len(buckets), 5)
        for bucket in buckets:
            with self.subTest(missing_bucket=bucket):
                bad = _make_valid_jank_record()
                del bad[bucket]
                ok, errs, _ = vfr.validate_jank_spike_jsonl_text(json.dumps(bad) + "\n", self.policy)
                self.assertFalse(ok, f"missing bucket {bucket} was not rejected")
                self.assertTrue(len(errs) > 0)

    def test_jank_spike_empty_corrupt_and_subthreshold_rejected(self) -> None:
        # Empty / whitespace JSONL
        ok_empty, errs_empty, _ = vfr.validate_jank_spike_jsonl_text("   \n\n  ", self.policy)
        self.assertFalse(ok_empty)
        self.assertTrue(any("empty" in e for e in errs_empty))

        # Corrupt / truncated JSON line
        good_line = json.dumps(_make_valid_jank_record())
        corrupt_text = good_line + "\n" + '{"timestamp_ms": 123, "frame_ms": 45.0, TRUNCATED\n'
        ok_corrupt, errs_corrupt, _ = vfr.validate_jank_spike_jsonl_text(corrupt_text, self.policy)
        self.assertFalse(ok_corrupt)
        self.assertTrue(any("corrupt JSON" in e for e in errs_corrupt))

        # Sub-threshold frame_ms (<= 33.0 ms)
        sub_rec = _make_valid_jank_record(frame_ms=33.0)
        ok_sub, errs_sub, _ = vfr.validate_jank_spike_jsonl_text(json.dumps(sub_rec) + "\n", self.policy)
        self.assertFalse(ok_sub)
        self.assertTrue(len(errs_sub) > 0)

        # Negative bucket latency
        neg_rec = copy.deepcopy(_make_valid_jank_record())
        neg_rec["cpu_logic_ms"] = -0.1
        ok_neg, _, _ = vfr.validate_jank_spike_jsonl_text(json.dumps(neg_rec) + "\n", self.policy)
        self.assertFalse(ok_neg)

    def test_sigusr2_static_async_signal_safety_audit(self) -> None:
        real_src = FR_SOURCE_PATH.read_text(encoding="utf-8")
        ok, info = vfr.audit_sigusr2_handler_source(real_src)
        self.assertTrue(ok, f"real flight_recorder.c failed static scan: {info}")

        hazards = (
            "static __thread int tls_bad = 0;",
            "static _Thread_local int c11_tls_bad = 0;",
            "void *p = pthread_getspecific(0);",
            "Dl_info dli; dladdr((void *)pc_val, &dli);",
            "pthread_mutex_lock(&g_fr_cfg_mtx);",
            "void *m = malloc(16);",
            'snprintf(buf, sizeof(buf), "%d", sig);',
        )
        marker = "if (ucontext_raw != NULL && self_os != 0u) {"
        self.assertIn(marker, real_src)
        for hz in hazards:
            with self.subTest(hazard=hz):
                mutated = real_src.replace(marker, marker + "\n        " + hz, 1)
                m_ok, m_info = vfr.audit_sigusr2_handler_source(mutated)
                self.assertFalse(m_ok, f"hazard not caught: {hz}")
                self.assertTrue(len(m_info.get("violations", [])) > 0)

    def test_cli_replay_positive_and_negative_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory(prefix="test_fr_cli_") as td:
            d = pathlib.Path(td)
            ok_hang = d / "hang_dump_100.json"
            bad_hang = d / "hang_dump_bad.json"
            ok_jank = d / "jank_spike_100.jsonl"
            bad_jank = d / "jank_spike_bad.jsonl"

            ok_hang.write_text(json.dumps(_make_valid_hang_dump()), encoding="utf-8")
            bad_h_obj = _make_valid_hang_dump()
            del bad_h_obj["build_id"]
            bad_hang.write_text(json.dumps(bad_h_obj), encoding="utf-8")

            ok_jank.write_text(json.dumps(_make_valid_jank_record()) + "\n", encoding="utf-8")
            bad_jank.write_text("", encoding="utf-8")

            p_ok = subprocess.run(
                [
                    sys.executable,
                    str(VALIDATOR_SCRIPT),
                    "--hang-json",
                    str(ok_hang),
                    "--jank-jsonl",
                    str(ok_jank),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stderr + p_ok.stdout)

            p_bad_h = subprocess.run(
                [sys.executable, str(VALIDATOR_SCRIPT), "--hang-json", str(bad_hang)],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p_bad_h.returncode, 0)

            p_bad_j = subprocess.run(
                [sys.executable, str(VALIDATOR_SCRIPT), "--jank-jsonl", str(bad_jank)],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p_bad_j.returncode, 0)


if __name__ == "__main__":
    unittest.main()
