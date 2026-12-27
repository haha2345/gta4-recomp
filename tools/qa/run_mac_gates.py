#!/usr/bin/env python3
"""
tools/qa/run_mac_gates.py

Zero-fake-PASS L0/L1 Mac host gate runner for GTA IV Recomp Y700 (v2.1 SSOT).
Reads all thresholds strictly from docs/y700_gates_v2.json.
Supports replay overrides (--smoke-log, --smoke-rc, --elf-json, --l0-json)
for deterministic fault injection testing.

Pure Python 3 stdlib only. Exit codes: 0=PASS, 1=FAIL, 2=BLOCKED, 3=ERROR.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import gates_lib as gl  # noqa: E402


def eval_smoke_text(text: str, rc: int, expected: int) -> Dict[str, Any]:
    pass_pat = re.compile(rf"^\[PASS\] \[\d+/{expected}\]", re.MULTILINE)
    passed = len(pass_pat.findall(text))
    summary_str = f"ALL {expected} SMOKE TESTS PASSED"
    has_summary = summary_str in text
    ok = (rc == 0) and has_summary and (passed == expected)
    return {
        "smoke_expected": expected,
        "smoke_passed": passed,
        "smoke_rc": rc,
        "smoke_summary_present": has_summary,
        "smoke_status": gl.STATUS_PASS if ok else gl.STATUS_FAIL,
        "detail": (
            f"rc={rc} pass_lines={passed}/{expected} summary={has_summary}"
        ),
    }


def run_l0_section(
    repo_root: pathlib.Path,
    phase: str,
    l0_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if l0_json_override is not None:
        if not l0_json_override.is_file():
            chk = gl.make_check("l0_static_ci", gl.STATUS_FAIL, "A", f"missing --l0-json: {l0_json_override}")
            st, rc = gl.aggregate_checks([chk], phase)
            return {"status": st, "exit_code": rc, "report": None, "checks": [chk]}
        data = json.loads(l0_json_override.read_text(encoding="utf-8"))
        ok = bool(data.get("pass", False))
        chk = gl.make_check("l0_static_ci", gl.STATUS_PASS if ok else gl.STATUS_FAIL, "A", "replayed L0 report")
        st, rc = gl.aggregate_checks([chk], phase)
        return {"status": st, "exit_code": rc, "report": data, "checks": [chk]}

    l0_script = repo_root / "tools" / "qa" / "run_l0_ci.sh"
    if not l0_script.is_file():
        chk = gl.make_check("l0_static_ci", gl.STATUS_FAIL, "A", f"missing script: {l0_script}")
        st, rc = gl.aggregate_checks([chk], phase)
        return {"status": st, "exit_code": rc, "report": None, "checks": [chk]}

    with tempfile.TemporaryDirectory(prefix="gta4_l0_") as td:
        out_p = pathlib.Path(td) / "l0.json"
        proc = subprocess.run(
            ["bash", str(l0_script), "--repo-root", str(repo_root), "--phase", phase if phase in ("0", "A", "B") else "A", "--json", str(out_p)],
            capture_output=True,
            text=True,
        )
        report = None
        if out_p.is_file():
            try:
                report = json.loads(out_p.read_text(encoding="utf-8"))
            except Exception:
                report = None
        ok = proc.returncode == 0 and isinstance(report, dict) and bool(report.get("pass", False))
        chk = gl.make_check(
            "l0_static_ci",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "A",
            f"run_l0_ci.sh rc={proc.returncode}",
        )
        st, rc = gl.aggregate_checks([chk], phase)
        return {"status": st, "exit_code": rc, "report": report, "checks": [chk]}


def run_l1_section(
    repo_root: pathlib.Path,
    gates: Dict[str, Any],
    phase: str,
    game_dir: str,
    smoke_log_override: Optional[pathlib.Path],
    smoke_rc_override: Optional[int],
    elf_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    checks: List[Dict[str, Any]] = []
    smoke_expected = int(
        gl.lookup_gate(
            gates,
            "environments.l1_mac_native_and_ndk.native_macos_arm64.smoke_checks_expected_macos_metal",
        )
    )

    # 1. macOS host smoke_test check
    smoke_info: Dict[str, Any]
    if smoke_log_override is not None:
        if not smoke_log_override.is_file():
            smoke_info = {
                "smoke_expected": smoke_expected,
                "smoke_passed": 0,
                "smoke_rc": smoke_rc_override if smoke_rc_override is not None else -1,
                "smoke_summary_present": False,
                "smoke_status": gl.STATUS_FAIL,
                "detail": f"missing smoke log: {smoke_log_override}",
            }
        else:
            log_text = smoke_log_override.read_text(encoding="utf-8", errors="replace")
            rc_val = smoke_rc_override if smoke_rc_override is not None else 0
            smoke_info = eval_smoke_text(log_text, rc_val, smoke_expected)
    else:
        smoke_bin = repo_root / "build" / "macos_host" / "smoke_test"
        if not smoke_bin.is_file():
            smoke_info = {
                "smoke_expected": smoke_expected,
                "smoke_passed": 0,
                "smoke_rc": -1,
                "smoke_summary_present": False,
                "smoke_status": gl.STATUS_BLOCKED,
                "detail": f"missing smoke_test binary: {smoke_bin}",
            }
        elif not game_dir or not pathlib.Path(game_dir).is_dir():
            smoke_info = {
                "smoke_expected": smoke_expected,
                "smoke_passed": 0,
                "smoke_rc": -1,
                "smoke_summary_present": False,
                "smoke_status": gl.STATUS_BLOCKED,
                "detail": f"missing or unset GTA4_GAME_DIR: {game_dir!r}",
            }
        else:
            env = dict(os.environ)
            env["GTA4_HEADLESS_D3D9"] = "1"
            env["ALSOFT_DRIVERS"] = "null"
            proc = subprocess.run(
                [str(smoke_bin), game_dir],
                capture_output=True,
                text=True,
                env=env,
                timeout=180,
            )
            combined = proc.stdout + "\n" + proc.stderr
            smoke_info = eval_smoke_text(combined, proc.returncode, smoke_expected)

    checks.append(
        gl.make_check(
            "l1_macos_smoke",
            smoke_info["smoke_status"],
            "A",
            smoke_info["detail"],
            value=smoke_info["smoke_passed"],
            threshold=smoke_expected,
        )
    )

    # 2. Android ARM64 ELF & ISA audit check
    elf_report: Optional[Dict[str, Any]] = None
    elf_status = gl.STATUS_FAIL
    elf_detail = ""
    if elf_json_override is not None:
        if not elf_json_override.is_file():
            elf_status = gl.STATUS_FAIL
            elf_detail = f"missing --elf-json: {elf_json_override}"
        else:
            try:
                elf_report = json.loads(elf_json_override.read_text(encoding="utf-8"))
                sve = int(elf_report.get("sve", -1))
                mops = int(elf_report.get("mops", -1))
                cssc = int(elf_report.get("cssc", -1))
                bionic = int(elf_report.get("bionic_collisions", -1))
                ok = (
                    bool(elf_report.get("pass", True))
                    and sve == 0
                    and mops == 0
                    and cssc == 0
                    and bionic == 0
                )
                elf_status = gl.STATUS_PASS if ok else gl.STATUS_FAIL
                elf_detail = f"sve={sve} mops={mops} cssc={cssc} bionic_collisions={bionic}"
            except Exception as exc:
                elf_status = gl.STATUS_FAIL
                elf_detail = f"invalid --elf-json: {exc}"
    else:
        audit_sh = repo_root / "tools" / "qa" / "audit_android_arm64_elf.sh"
        candidates = [
            repo_root / "build" / "android_arm64" / "gta4-recomp-y700.apk",
            pathlib.Path("/tmp/gta4_pa_so_build/libgta4recomp.so"),
        ]
        target = next((c for c in candidates if c.is_file()), None)
        if not audit_sh.is_file():
            elf_status = gl.STATUS_FAIL
            elf_detail = f"missing ELF audit script: {audit_sh}"
        elif target is None:
            elf_status = gl.STATUS_BLOCKED
            elf_detail = "no built APK or libgta4recomp.so found for ELF audit"
        else:
            with tempfile.TemporaryDirectory(prefix="gta4_elf_") as td:
                out_p = pathlib.Path(td) / "elf.json"
                proc = subprocess.run(
                    ["bash", str(audit_sh), str(target), "--json", str(out_p)],
                    capture_output=True,
                    text=True,
                    timeout=180,
                )
                if out_p.is_file():
                    try:
                        elf_report = json.loads(out_p.read_text(encoding="utf-8"))
                    except Exception:
                        elf_report = None
                if isinstance(elf_report, dict):
                    sve = int(elf_report.get("sve", -1))
                    mops = int(elf_report.get("mops", -1))
                    cssc = int(elf_report.get("cssc", -1))
                    bionic = int(elf_report.get("bionic_collisions", -1))
                    ok = (
                        proc.returncode == 0
                        and bool(elf_report.get("pass", False))
                        and sve == 0
                        and mops == 0
                        and cssc == 0
                        and bionic == 0
                    )
                    elf_status = gl.STATUS_PASS if ok else gl.STATUS_FAIL
                    elf_detail = f"target={target.name} sve={sve} mops={mops} cssc={cssc} bionic={bionic}"
                else:
                    elf_status = gl.STATUS_FAIL
                    elf_detail = f"audit_android_arm64_elf.sh rc={proc.returncode} (no JSON)"

    checks.append(gl.make_check("l1_android_elf_isa", elf_status, "A", elf_detail))

    # 3. Honest Phase B pending checks (never faked as PASS!)
    for cid, desc in (
        ("tso_litmus", "PENDING(B): TSO litmus test"),
        ("unresolved_weak_L_syms", "PENDING(B): weak L_* symbol audit"),
        ("aot_orig_120", "PENDING(B): 120 _orig AOT symbol count"),
        ("fpcr_host_leak", "PENDING(B): FPCR host leak check"),
    ):
        checks.append(gl.make_check(cid, gl.STATUS_PENDING, "B", desc))

    l1_status, l1_rc = gl.aggregate_checks(checks, phase)
    return {
        "status": l1_status,
        "exit_code": l1_rc,
        "smoke_expected": smoke_info["smoke_expected"],
        "smoke_passed": smoke_info["smoke_passed"],
        "smoke_rc": smoke_info["smoke_rc"],
        "smoke_summary_present": smoke_info["smoke_summary_present"],
        "smoke_status": smoke_info["smoke_status"],
        "elf_status": elf_status,
        "elf": elf_report,
        "checks": checks,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Run zero-fake-PASS L0/L1 Mac gates")
    parser.add_argument("--levels", default="L0,L1", help="Comma-separated levels: L0,L1")
    parser.add_argument("--phase", default="A", choices=tuple(gl.PHASE_ORDER.keys()))
    parser.add_argument("--gates", type=pathlib.Path, default=REPO_ROOT_DEFAULT / "docs" / "y700_gates_v2.json")
    parser.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT)
    parser.add_argument("--game-dir", default=os.environ.get("GTA4_GAME_DIR", ""))
    parser.add_argument("--json", dest="json_out", type=pathlib.Path)
    parser.add_argument("--smoke-log", type=pathlib.Path)
    parser.add_argument("--smoke-rc", type=int)
    parser.add_argument("--elf-json", type=pathlib.Path)
    parser.add_argument("--l0-json", type=pathlib.Path)
    args = parser.parse_args(argv)

    levels = [tok.strip().upper() for tok in args.levels.split(",") if tok.strip()]
    if not levels or any(lv not in ("L0", "L1") for lv in levels):
        print(f"[ERR] Invalid --levels: {args.levels!r} (expected subset of L0,L1)", file=sys.stderr)
        return gl.EXIT_ERROR

    try:
        gates = gl.load_gates(args.gates)
    except Exception as exc:
        print(f"[ERR] Failed to load gates SSOT: {exc}", file=sys.stderr)
        return gl.EXIT_ERROR

    repo_root = args.repo_root.resolve()
    l0_res: Optional[Dict[str, Any]] = None
    l1_res: Optional[Dict[str, Any]] = None
    all_checks: List[Dict[str, Any]] = []

    if "L0" in levels:
        l0_res = run_l0_section(repo_root, args.phase, args.l0_json)
        all_checks.extend(l0_res["checks"])

    if "L1" in levels:
        l1_res = run_l1_section(
            repo_root=repo_root,
            gates=gates,
            phase=args.phase,
            game_dir=args.game_dir,
            smoke_log_override=args.smoke_log,
            smoke_rc_override=args.smoke_rc,
            elf_json_override=args.elf_json,
        )
        all_checks.extend(l1_res["checks"])

    overall_status, exit_code = gl.aggregate_checks(all_checks, args.phase)
    report: Dict[str, Any] = {
        "schema_version": gl.SCHEMA_VERSION,
        "phase": args.phase,
        "levels": levels,
        "status": overall_status,
        "exit_code": exit_code,
        "l0": l0_res,
        "l1": l1_res,
    }

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(rendered + "\n", encoding="utf-8")

    summary_parts = [f"phase={args.phase}", f"levels={','.join(levels)}", f"status={overall_status}"]
    if l0_res is not None:
        summary_parts.append(f"l0={l0_res['status']}")
    if l1_res is not None:
        summary_parts.append(
            f"l1={l1_res['status']} smoke={l1_res['smoke_passed']}/{l1_res['smoke_expected']}({l1_res['smoke_status']}) elf={l1_res['elf_status']}"
        )
    print("[MAC-GATES] " + " ".join(summary_parts))
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
