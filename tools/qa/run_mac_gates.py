#!/usr/bin/env python3
"""
tools/qa/run_mac_gates.py

Zero-fake-PASS L0/L1 Mac host gate runner for GTA IV Recomp Y700 (v2.1 SSOT).
Reads all thresholds strictly from docs/y700_gates_v2.json.
Supports deterministic replay overrides (--smoke-log, --smoke-rc, --elf-json,
--l0-json, --tso-json, --fpcr-json, --neon-json, --metal-boot-json,
--bolt-json, --apk-json) for fault injection testing.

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


_PHASE_VERSION_CODE: Dict[str, int] = {
    "B": 3,
    "C": 4,
    "D": 5,
    "E": 6,
}


def _expected_version_code(phase: str) -> int:
    if phase in _PHASE_VERSION_CODE:
        return _PHASE_VERSION_CODE[phase]
    if gl.phase_rank(phase) >= gl.phase_rank("E"):
        return 6
    if gl.phase_rank(phase) >= gl.phase_rank("D"):
        return 5
    return 4 if gl.phase_rank(phase) >= gl.phase_rank("C") else 3


def _is_nonbool_int(val: Any) -> bool:
    return not isinstance(val, bool) and isinstance(val, int)


def _load_json_file(path: pathlib.Path) -> Dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"JSON root must be an object: {path}")
    return data


def _resolve_android_env(repo_root: pathlib.Path) -> Dict[str, str]:
    """Read key tool paths from current env or by sourcing tools/android/_env.sh."""
    wanted = ("NDK_TOOLCHAIN_BIN", "PATH", "ANDROID_SDK_ROOT", "GTA4_BUILD_TOOLS_VER")
    result = {k: os.environ.get(k, "") for k in wanted}
    env_sh = repo_root / "tools" / "android" / "_env.sh"
    if result["NDK_TOOLCHAIN_BIN"] and result["GTA4_BUILD_TOOLS_VER"]:
        return result
    if not env_sh.is_file():
        return result
    probe = (
        'source "$1" >/dev/null 2>&1 && '
        'printf "NDK_TOOLCHAIN_BIN=%s\\nPATH=%s\\nANDROID_SDK_ROOT=%s\\nGTA4_BUILD_TOOLS_VER=%s\\n" '
        '"${NDK_TOOLCHAIN_BIN:-}" "${PATH:-}" "${ANDROID_SDK_ROOT:-}" "${GTA4_BUILD_TOOLS_VER:-}"'
    )
    proc = subprocess.run(
        ["bash", "-c", probe, "_", str(env_sh)],
        capture_output=True,
        text=True,
        timeout=15,
    )
    if proc.returncode == 0:
        for line in proc.stdout.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                if k in wanted and v:
                    result[k] = v
    return result


def _find_tool(name: str, env_info: Dict[str, str]) -> Optional[pathlib.Path]:
    sdk = env_info.get("ANDROID_SDK_ROOT", "")
    bt = env_info.get("GTA4_BUILD_TOOLS_VER", "")
    if sdk and bt:
        cand = pathlib.Path(sdk) / "build-tools" / bt / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    for entry in env_info.get("PATH", os.environ.get("PATH", "")).split(os.pathsep):
        if not entry:
            continue
        cand = pathlib.Path(entry) / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return None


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
            ["bash", str(l0_script), "--repo-root", str(repo_root), "--phase", phase if phase in ("0", "A", "B", "C", "D", "E") else "A", "--json", str(out_p)],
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


def _eval_tso_check(
    repo_root: pathlib.Path,
    tso_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if tso_json_override is not None:
        if not tso_json_override.is_file():
            return gl.make_check("tso_litmus", gl.STATUS_FAIL, "B", f"missing --tso-json: {tso_json_override}")
        try:
            data = _load_json_file(tso_json_override)
        except Exception as exc:
            return gl.make_check("tso_litmus", gl.STATUS_FAIL, "B", f"invalid --tso-json: {exc}")
        ok = (
            data.get("pass") is True
            and data.get("mac_litmus_pass") is True
            and data.get("spin_hoist_pass") is True
            and data.get("strict_tso_sb_iriw_pass") is True
        )
        detail = (
            f"pass={data.get('pass')} mac_litmus={data.get('mac_litmus_pass')} "
            f"spin_hoist={data.get('spin_hoist_pass')} strict_sb_iriw={data.get('strict_tso_sb_iriw_pass')}"
        )
        return gl.make_check("tso_litmus", gl.STATUS_PASS if ok else gl.STATUS_FAIL, "B", detail)

    script = repo_root / "tools" / "lift" / "audit_tso_hazards.py"
    if not script.is_file():
        return gl.make_check("tso_litmus", gl.STATUS_BLOCKED, "B", f"missing script: {script}")

    with tempfile.TemporaryDirectory(prefix="gta4_tso_") as td:
        out_p = pathlib.Path(td) / "tso.json"
        proc = subprocess.run(
            [sys.executable, str(script), "--verify", "--run-mac-litmus", "--json", str(out_p)],
            cwd=str(repo_root),
            capture_output=True,
            text=True,
            timeout=180,
        )
        if not out_p.is_file():
            return gl.make_check("tso_litmus", gl.STATUS_FAIL, "B", f"audit_tso_hazards.py rc={proc.returncode} (no JSON)")
        try:
            data = _load_json_file(out_p)
        except Exception as exc:
            return gl.make_check("tso_litmus", gl.STATUS_FAIL, "B", f"invalid TSO JSON: {exc}")
        ok = (
            proc.returncode == 0
            and data.get("pass") is True
            and data.get("mac_litmus_pass") is True
            and data.get("spin_hoist_pass") is True
            and data.get("strict_tso_sb_iriw_pass") is True
        )
        detail = (
            f"rc={proc.returncode} chunks={data.get('chunks_audited')} "
            f"mac_litmus={data.get('mac_litmus_pass')} spin_hoist={data.get('spin_hoist_pass')} "
            f"strict_sb_iriw={data.get('strict_tso_sb_iriw_pass')}"
        )
        return gl.make_check("tso_litmus", gl.STATUS_PASS if ok else gl.STATUS_FAIL, "B", detail)


def _eval_fpcr_check(
    repo_root: pathlib.Path,
    max_leaks: int,
    fpcr_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    def _grade(data: Dict[str, Any], rc_ok: bool) -> Dict[str, Any]:
        leaks = data.get("fpcr_host_leak_count")
        leaks_ok = _is_nonbool_int(leaks) and leaks <= max_leaks
        ok = (
            rc_ok
            and leaks_ok
            and data.get("pass") is True
            and data.get("fpcr_nested_hle_pass") is True
            and data.get("wri_rounding_pass") is True
            and data.get("seh_unwind_pass") is True
            and data.get("xmm_context_roundtrip_pass") is True
            and data.get("safeseh_invalid_rejected") is True
        )
        detail = (
            f"leaks={leaks}<={max_leaks} nested_hle={data.get('fpcr_nested_hle_pass')} "
            f"wri_round={data.get('wri_rounding_pass')} seh_unwind={data.get('seh_unwind_pass')} "
            f"xmm_ctx={data.get('xmm_context_roundtrip_pass')} safeseh_rej={data.get('safeseh_invalid_rejected')}"
        )
        return gl.make_check(
            "fpcr_host_leak",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            detail,
            value=leaks if _is_nonbool_int(leaks) else None,
            threshold=max_leaks,
        )

    if fpcr_json_override is not None:
        if not fpcr_json_override.is_file():
            return gl.make_check("fpcr_host_leak", gl.STATUS_FAIL, "B", f"missing --fpcr-json: {fpcr_json_override}")
        try:
            data = _load_json_file(fpcr_json_override)
        except Exception as exc:
            return gl.make_check("fpcr_host_leak", gl.STATUS_FAIL, "B", f"invalid --fpcr-json: {exc}")
        return _grade(data, True)

    test_c = repo_root / "tests" / "cpu_fpcr_safeseh_test.c"
    tls_c = repo_root / "runtime" / "core" / "tls_seh.c"
    mem_c = repo_root / "runtime" / "core" / "mem.c"
    if not (test_c.is_file() and tls_c.is_file() and mem_c.is_file()):
        return gl.make_check("fpcr_host_leak", gl.STATUS_BLOCKED, "B", "missing FPCR/SEH test sources")

    with tempfile.TemporaryDirectory(prefix="gta4_fpcr_") as td:
        bin_p = pathlib.Path(td) / "cpu_seh"
        out_p = pathlib.Path(td) / "fpcr.json"
        cc = os.environ.get("CC", "cc")
        c_proc = subprocess.run(
            [
                cc, "-O2", "-Wall", "-Werror", "-pthread",
                f"-I{repo_root / 'runtime'}",
                f"-I{repo_root / 'runtime' / 'core'}",
                str(test_c), str(tls_c), str(mem_c),
                "-lm", "-o", str(bin_p),
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if c_proc.returncode != 0:
            return gl.make_check("fpcr_host_leak", gl.STATUS_FAIL, "B", f"compile failed rc={c_proc.returncode}")
        r_proc = subprocess.run(
            [str(bin_p), "--json", str(out_p)],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if not out_p.is_file():
            return gl.make_check("fpcr_host_leak", gl.STATUS_FAIL, "B", f"cpu_seh rc={r_proc.returncode} (no JSON)")
        try:
            data = _load_json_file(out_p)
        except Exception as exc:
            return gl.make_check("fpcr_host_leak", gl.STATUS_FAIL, "B", f"invalid FPCR JSON: {exc}")
        return _grade(data, r_proc.returncode == 0)


def _eval_neon_check(
    repo_root: pathlib.Path,
    game_dir: str,
    neon_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if neon_json_override is not None:
        if not neon_json_override.is_file():
            return gl.make_check("neon_override_test", gl.STATUS_FAIL, "B", f"missing --neon-json: {neon_json_override}")
        try:
            data = _load_json_file(neon_json_override)
        except Exception as exc:
            return gl.make_check("neon_override_test", gl.STATUS_FAIL, "B", f"invalid --neon-json: {exc}")
        rc_ok = ("rc" not in data) or (_is_nonbool_int(data["rc"]) and data["rc"] == 0)
        ok = (data.get("pass") is True) and rc_ok
        return gl.make_check(
            "neon_override_test",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            f"replayed pass={data.get('pass')} rc={data.get('rc', 0)}",
        )

    neon_bin = repo_root / "build" / "macos_host" / "gta4_neon_override_test"
    if not neon_bin.is_file():
        return gl.make_check("neon_override_test", gl.STATUS_BLOCKED, "B", f"missing binary: {neon_bin}")
    if not game_dir or not pathlib.Path(game_dir).is_dir():
        return gl.make_check("neon_override_test", gl.STATUS_BLOCKED, "B", f"missing GTA4_GAME_DIR: {game_dir!r}")

    env = dict(os.environ)
    env["GTA4_HEADLESS_D3D9"] = "1"
    env["ALSOFT_DRIVERS"] = "null"
    proc = subprocess.run(
        [str(neon_bin), game_dir],
        capture_output=True,
        text=True,
        env=env,
        timeout=180,
    )
    combined = proc.stdout + "\n" + proc.stderr
    m = re.search(r"ALL (\d+) TEST SUITES PASSED", combined)
    has_fail = bool(re.search(r"^FAIL:", combined, re.MULTILINE))
    ok = (proc.returncode == 0) and (m is not None) and (not has_fail)
    suites = int(m.group(1)) if m else 0
    return gl.make_check(
        "neon_override_test",
        gl.STATUS_PASS if ok else gl.STATUS_FAIL,
        "B",
        f"rc={proc.returncode} suites_passed={suites} has_fail={has_fail}",
        value=suites,
    )


def _eval_metal_boot_check(
    repo_root: pathlib.Path,
    game_dir: str,
    metal_boot_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if metal_boot_json_override is not None:
        if not metal_boot_json_override.is_file():
            return gl.make_check("metal_host_boot_verify", gl.STATUS_FAIL, "B", f"missing --metal-boot-json: {metal_boot_json_override}")
        try:
            data = _load_json_file(metal_boot_json_override)
        except Exception as exc:
            return gl.make_check("metal_host_boot_verify", gl.STATUS_FAIL, "B", f"invalid --metal-boot-json: {exc}")
        rc_ok = ("rc" not in data) or (_is_nonbool_int(data["rc"]) and data["rc"] == 0)
        ok = (data.get("pass") is True) and rc_ok
        return gl.make_check(
            "metal_host_boot_verify",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            f"replayed pass={data.get('pass')} rc={data.get('rc', 0)}",
        )

    host_bin = repo_root / "build" / "macos_host" / "gta4_host"
    if not host_bin.is_file():
        return gl.make_check("metal_host_boot_verify", gl.STATUS_BLOCKED, "B", f"missing binary: {host_bin}")
    if not game_dir or not pathlib.Path(game_dir).is_dir():
        return gl.make_check("metal_host_boot_verify", gl.STATUS_BLOCKED, "B", f"missing GTA4_GAME_DIR: {game_dir!r}")

    env = dict(os.environ)
    env["ALSOFT_DRIVERS"] = "null"
    with tempfile.TemporaryDirectory(prefix="gta4_mboot_") as td:
        rep_p = pathlib.Path(td) / "metal_boot.json"
        proc = subprocess.run(
            [
                str(host_bin),
                "--backend=metal",
                "--boot-verify-only",
                "--report-json", str(rep_p),
                game_dir,
            ],
            capture_output=True,
            text=True,
            env=env,
            timeout=90,
        )
        combined = proc.stdout + "\n" + proc.stderr
        boot_ok_msg = "Boot verification complete (--boot-verify-only)" in combined
        rep_ok = False
        if rep_p.is_file():
            try:
                rep_data = _load_json_file(rep_p)
                rep_ok = bool(rep_data.get("episode"))
            except Exception:
                rep_ok = False
        ok = (proc.returncode == 0) and boot_ok_msg and rep_ok
        return gl.make_check(
            "metal_host_boot_verify",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            f"rc={proc.returncode} boot_complete={boot_ok_msg} report_ok={rep_ok}",
        )


def _eval_bolt_check(
    repo_root: pathlib.Path,
    env_info: Dict[str, str],
    bolt_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if bolt_json_override is not None:
        if not bolt_json_override.is_file():
            return gl.make_check("ndk_llvm_bolt_present", gl.STATUS_FAIL, "B", f"missing --bolt-json: {bolt_json_override}")
        try:
            data = _load_json_file(bolt_json_override)
        except Exception as exc:
            return gl.make_check("ndk_llvm_bolt_present", gl.STATUS_FAIL, "B", f"invalid --bolt-json: {exc}")
        ok = (data.get("pass") is True) and (data.get("ndk_llvm_bolt_present") is True)
        return gl.make_check(
            "ndk_llvm_bolt_present",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            f"replayed pass={data.get('pass')} present={data.get('ndk_llvm_bolt_present')}",
        )

    ndk_bin = env_info.get("NDK_TOOLCHAIN_BIN", "")
    if not ndk_bin:
        return gl.make_check("ndk_llvm_bolt_present", gl.STATUS_BLOCKED, "B", "NDK_TOOLCHAIN_BIN unset")
    bolt_p = pathlib.Path(ndk_bin) / "llvm-bolt"
    ok = bolt_p.is_file() and os.access(bolt_p, os.X_OK)
    return gl.make_check(
        "ndk_llvm_bolt_present",
        gl.STATUS_PASS if ok else gl.STATUS_FAIL,
        "B",
        f"path={bolt_p} executable={ok}",
    )


def _eval_apk_check(
    repo_root: pathlib.Path,
    env_info: Dict[str, str],
    expected_version_code: int,
    apk_json_override: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if apk_json_override is not None:
        if not apk_json_override.is_file():
            return gl.make_check("apk_packaging_ready", gl.STATUS_FAIL, "B", f"missing --apk-json: {apk_json_override}")
        try:
            data = _load_json_file(apk_json_override)
        except Exception as exc:
            return gl.make_check("apk_packaging_ready", gl.STATUS_FAIL, "B", f"invalid --apk-json: {exc}")
        vc = data.get("version_code")
        vc_ok = _is_nonbool_int(vc) and vc == expected_version_code
        ok = (
            data.get("pass") is True
            and data.get("apk_packaging_ready") is True
            and data.get("signature_verified") is True
            and vc_ok
        )
        return gl.make_check(
            "apk_packaging_ready",
            gl.STATUS_PASS if ok else gl.STATUS_FAIL,
            "B",
            f"replayed pass={data.get('pass')} sig={data.get('signature_verified')} version_code={vc}=={expected_version_code}",
            value=vc if _is_nonbool_int(vc) else None,
            threshold=expected_version_code,
        )

    apk_p = repo_root / "build" / "android_arm64" / "gta4-recomp-y700.apk"
    if not apk_p.is_file() or apk_p.stat().st_size == 0:
        return gl.make_check("apk_packaging_ready", gl.STATUS_BLOCKED, "B", f"missing APK: {apk_p}")

    apksigner = _find_tool("apksigner", env_info)
    aapt2 = _find_tool("aapt2", env_info)
    if apksigner is None or aapt2 is None:
        return gl.make_check(
            "apk_packaging_ready",
            gl.STATUS_BLOCKED,
            "B",
            f"missing build-tools (apksigner={apksigner}, aapt2={aapt2})",
        )

    sig_proc = subprocess.run(
        [str(apksigner), "verify", str(apk_p)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    sig_ok = sig_proc.returncode == 0

    badg_proc = subprocess.run(
        [str(aapt2), "dump", "badging", str(apk_p)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    m = re.search(r"versionCode='(\d+)'", badg_proc.stdout)
    vc_val = int(m.group(1)) if m else -1
    vc_ok = (badg_proc.returncode == 0) and (vc_val == expected_version_code)
    ok = sig_ok and vc_ok
    return gl.make_check(
        "apk_packaging_ready",
        gl.STATUS_PASS if ok else gl.STATUS_FAIL,
        "B",
        f"sig_verified={sig_ok} version_code={vc_val}=={expected_version_code}",
        value=vc_val,
        threshold=expected_version_code,
    )


def run_l1_section(
    repo_root: pathlib.Path,
    gates: Dict[str, Any],
    phase: str,
    game_dir: str,
    smoke_log_override: Optional[pathlib.Path],
    smoke_rc_override: Optional[int],
    elf_json_override: Optional[pathlib.Path],
    tso_json_override: Optional[pathlib.Path] = None,
    fpcr_json_override: Optional[pathlib.Path] = None,
    neon_json_override: Optional[pathlib.Path] = None,
    metal_boot_json_override: Optional[pathlib.Path] = None,
    bolt_json_override: Optional[pathlib.Path] = None,
    apk_json_override: Optional[pathlib.Path] = None,
) -> Dict[str, Any]:
    checks: List[Dict[str, Any]] = []
    smoke_expected = int(
        gl.lookup_gate(
            gates,
            "environments.l1_mac_native_and_ndk.native_macos_arm64.smoke_checks_expected_macos_metal",
        )
    )
    is_phase_b_plus = gl.phase_rank(phase) >= gl.phase_rank("B")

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
        symbols_cand = repo_root / "build" / "android_arm64" / "symbols" / "libgta4recomp.so"
        if not audit_sh.is_file():
            elf_status = gl.STATUS_FAIL
            elf_detail = f"missing ELF audit script: {audit_sh}"
        elif target is None:
            elf_status = gl.STATUS_BLOCKED
            elf_detail = "no built APK or libgta4recomp.so found for ELF audit"
        else:
            with tempfile.TemporaryDirectory(prefix="gta4_elf_") as td:
                out_p = pathlib.Path(td) / "elf.json"
                cmd = ["bash", str(audit_sh), str(target)]
                if symbols_cand.is_file():
                    cmd.extend(["--symbols", str(symbols_cand)])
                cmd.extend(["--json", str(out_p)])
                proc = subprocess.run(
                    cmd,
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

    neon_pass: Optional[bool] = None
    metal_boot_pass: Optional[bool] = None
    bolt_present: Optional[bool] = None
    apk_ready: Optional[bool] = None

    # 3. Phase B checks: PENDING in Phase A; enforced real checks in Phase >= B
    if not is_phase_b_plus:
        for cid, desc in (
            ("tso_litmus", "PENDING(B): TSO litmus test"),
            ("unresolved_weak_L_syms", "PENDING(B): weak L_* symbol audit"),
            ("aot_orig_120", "PENDING(B): 120 _orig AOT symbol count"),
            ("fpcr_host_leak", "PENDING(B): FPCR host leak check"),
        ):
            checks.append(gl.make_check(cid, gl.STATUS_PENDING, "B", desc))
    else:
        weak_max = int(
            gl.lookup_gate(
                gates,
                "environments.l1_mac_native_and_ndk.ndk_cross_compile_and_static_elf.unresolved_weak_L_syms_max",
            )
        )
        expected_aot_orig = int(
            gl.lookup_gate(
                gates,
                "environments.l1_mac_native_and_ndk.ndk_cross_compile_and_static_elf.expected_aot_orig_count",
            )
        )
        expected_crt = int(
            gl.lookup_gate(
                gates,
                "environments.l1_mac_native_and_ndk.ndk_cross_compile_and_static_elf.expected_crt_runtime_overrides",
            )
        )
        expected_rage = int(
            gl.lookup_gate(
                gates,
                "environments.l1_mac_native_and_ndk.ndk_cross_compile_and_static_elf.expected_rage_fixes_hooks",
            )
        )
        fpcr_max_leaks = int(
            gl.lookup_gate(
                gates,
                "environments.l1_mac_native_and_ndk.ndk_cross_compile_and_static_elf.fpcr_host_leak_count_max",
            )
        )

        # 3a. TSO litmus check
        checks.append(_eval_tso_check(repo_root, tso_json_override))

        # 3b. unresolved_weak_L_syms (from dual ELF report)
        if not isinstance(elf_report, dict):
            checks.append(gl.make_check("unresolved_weak_L_syms", gl.STATUS_FAIL, "B", "missing ELF report"))
        else:
            weak_val = elf_report.get("unresolved_weak_L_syms")
            weak_ok = _is_nonbool_int(weak_val) and weak_val <= weak_max
            checks.append(
                gl.make_check(
                    "unresolved_weak_L_syms",
                    gl.STATUS_PASS if weak_ok else gl.STATUS_FAIL,
                    "B",
                    f"unresolved_weak_L_syms={weak_val} <= {weak_max}",
                    value=weak_val if _is_nonbool_int(weak_val) else None,
                    threshold=weak_max,
                )
            )

        # 3c. aot_orig_120 + build-id match + CRT/RAGE symbol counts (from dual ELF report)
        if not isinstance(elf_report, dict):
            checks.append(gl.make_check("aot_orig_120", gl.STATUS_FAIL, "B", "missing ELF report"))
        else:
            aot_val = elf_report.get("aot_orig_count")
            crt_val = elf_report.get("crt_runtime_overrides")
            rage_val = elf_report.get("rage_fixes_hooks")
            bid_present = elf_report.get("build_id_present")
            bid_match = elf_report.get("build_id_match")
            ok = (
                _is_nonbool_int(aot_val)
                and aot_val == expected_aot_orig
                and _is_nonbool_int(crt_val)
                and crt_val == expected_crt
                and _is_nonbool_int(rage_val)
                and rage_val == expected_rage
                and bid_present is True
                and bid_match is True
            )
            checks.append(
                gl.make_check(
                    "aot_orig_120",
                    gl.STATUS_PASS if ok else gl.STATUS_FAIL,
                    "B",
                    (
                        f"aot_orig={aot_val}=={expected_aot_orig} crt={crt_val}=={expected_crt} "
                        f"rage={rage_val}=={expected_rage} build_id_present={bid_present} build_id_match={bid_match}"
                    ),
                    value=aot_val if _is_nonbool_int(aot_val) else None,
                    threshold=expected_aot_orig,
                )
            )

        # 3d. FPCR host leak & SafeSEH check
        checks.append(_eval_fpcr_check(repo_root, fpcr_max_leaks, fpcr_json_override))

        # 3e. Remaining l1_mac_native_and_ndk checks
        env_info: Dict[str, str] = {}
        if bolt_json_override is None or apk_json_override is None:
            env_info = _resolve_android_env(repo_root)

        neon_chk = _eval_neon_check(repo_root, game_dir, neon_json_override)
        metal_chk = _eval_metal_boot_check(repo_root, game_dir, metal_boot_json_override)
        bolt_chk = _eval_bolt_check(repo_root, env_info, bolt_json_override)
        apk_chk = _eval_apk_check(repo_root, env_info, _expected_version_code(phase), apk_json_override)
        checks.extend([neon_chk, metal_chk, bolt_chk, apk_chk])

        neon_pass = neon_chk["status"] == gl.STATUS_PASS
        metal_boot_pass = metal_chk["status"] == gl.STATUS_PASS
        bolt_present = bolt_chk["status"] == gl.STATUS_PASS
        apk_ready = apk_chk["status"] == gl.STATUS_PASS

    pending_b_count = sum(
        1 for c in checks if c["status"] == gl.STATUS_PENDING and c["owner_phase"] == "B"
    )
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
        "pending_b_count": pending_b_count,
        "neon_override_test_pass": neon_pass,
        "metal_host_boot_verify_pass": metal_boot_pass,
        "ndk_llvm_bolt_present": bolt_present,
        "apk_packaging_ready": apk_ready,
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
    parser.add_argument("--tso-json", type=pathlib.Path)
    parser.add_argument("--fpcr-json", type=pathlib.Path)
    parser.add_argument("--neon-json", type=pathlib.Path)
    parser.add_argument("--metal-boot-json", type=pathlib.Path)
    parser.add_argument("--bolt-json", type=pathlib.Path)
    parser.add_argument("--apk-json", type=pathlib.Path)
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
            tso_json_override=args.tso_json,
            fpcr_json_override=args.fpcr_json,
            neon_json_override=args.neon_json,
            metal_boot_json_override=args.metal_boot_json,
            bolt_json_override=args.bolt_json,
            apk_json_override=args.apk_json,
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
            f"l1={l1_res['status']} smoke={l1_res['smoke_passed']}/{l1_res['smoke_expected']}({l1_res['smoke_status']}) "
            f"elf={l1_res['elf_status']} pending_b={l1_res['pending_b_count']}"
        )
    print("[MAC-GATES] " + " ".join(summary_parts))
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
