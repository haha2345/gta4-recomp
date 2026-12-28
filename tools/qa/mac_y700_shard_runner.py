#!/usr/bin/env python3
"""
tools/qa/mac_y700_shard_runner.py

Pure Mac single-device ADB shard runner & §7.3 evaluator for Lenovo Y700
(TB323FU). Strictly reads thresholds from docs/y700_gates_v2.json, enforces
userdata_profile=qa isolation, and rejects synthetic telemetry via
classify_power_source() (est_watts without real CURRENT_NOW/SYSFS
watts_source, SYNTHETIC_ESTIMATE, UNFLAGGED_AVG/CURRENT_AVERAGE).

Pure Python 3 stdlib only.
Exit codes: 0=PASS (structural ok; future PENDING allowed), 1=FAIL, 2=BLOCKED, 3=ERROR.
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
import time
from typing import Any, Dict, List, Optional

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import gates_lib as gl  # noqa: E402
import img_compare as ic  # noqa: E402

FATAL_PAT = re.compile(r"\b(SIGSEGV|SIGABRT|FATAL EXCEPTION)\b|ANR in ")
CREATE_IMG_FAIL_PAT = re.compile(r"CreateImage\s*\(\s*tex\s*\)\s*failed", re.IGNORECASE)
SYNTHETIC_EST_PAT = re.compile(r"\b(SYNTHETIC_ESTIMATE|EST_SYNTHETIC)\b")
UNFLAGGED_AVG_PAT = re.compile(r"\b(UNFLAGGED_AVG|CURRENT_AVERAGE)\b")
EST_WATTS_PAT = re.compile(r"\best_watts\b")
REAL_BATT_W_PAT = re.compile(r'\breal_batt_w=[-+]?\d|"real_batt_w"\s*:\s*[-+]?\d')
REAL_WATTS_SRC_PAT = re.compile(r'\bwatts_source=(CURRENT_NOW|SYSFS)\b|"watts_source"\s*:\s*"(CURRENT_NOW|SYSFS)"')
VVL_LAYER_PAT = re.compile(r"VVL_LAYER_ACTIVE=(\d+)")
VVL_SYNC_ACT_PAT = re.compile(r"VVL_SYNC_ACTIVE=(\d+)")
VVL_ERR_PAT = re.compile(r"VVL_ERRORS=(\d+)")
VVL_SYNC_PAT = re.compile(r"VVL_SYNC_HAZARDS=(\d+)")
VVL_CB_PAT = re.compile(r"DEBUG_UTILS_CALLBACK_COUNT=(\d+)")
VVL_UNKNOWN_STRUCT_PAT = re.compile(r"VVL_UNKNOWN_STRUCTS=(\d+)")


def classify_power_source(log_text: str) -> List[str]:
    violations: List[str] = []
    for line in log_text.splitlines():
        if SYNTHETIC_EST_PAT.search(line):
            violations.append("SYNTHETIC_ESTIMATE")
        if UNFLAGGED_AVG_PAT.search(line):
            violations.append("UNFLAGGED_AVG")
        if EST_WATTS_PAT.search(line):
            if not (REAL_BATT_W_PAT.search(line) and REAL_WATTS_SRC_PAT.search(line)):
                violations.append("SYNTHETIC_ESTIMATE (est_watts without real CURRENT_NOW/SYSFS watts_source)")
    return violations


def evaluate_y700_shard(
    shard_spec: Dict[str, Any],
    gates: Dict[str, Any],
    log_path: Optional[pathlib.Path] = None,
    png_path: Optional[pathlib.Path] = None,
    golden_path: Optional[pathlib.Path] = None,
    rc: int = 0,
    timed_out: bool = False,
    vvl_variant: bool = False,
) -> Dict[str, Any]:
    errors: List[str] = []
    shard_id = str(shard_spec["id"])
    timeout_sec = int(shard_spec["timeout_sec"])
    ssim_min = float(shard_spec.get("golden_ssim_min", gl.lookup_gate(gates, "environments.l2_y700_device_audit.shard_runner.golden_ssim_min")))
    psnr_min = float(gl.lookup_gate(gates, "environments.l2_y700_device_audit.shard_runner.golden_psnr_db_min"))
    create_img_max = int(gl.lookup_gate(gates, "environments.l2_y700_device_audit.shard_runner.create_image_fail_max"))

    # --- Structural checks ---
    if rc != 0:
        errors.append(f"nonzero exit code: rc={rc}")
    if timed_out:
        errors.append(f"shard timed out after {timeout_sec}s")

    log_text = ""
    create_img_fails = 0
    if log_path is not None:
        if not log_path.is_file():
            errors.append(f"missing log file: {log_path}")
        else:
            log_text = log_path.read_text(encoding="utf-8", errors="replace")
            create_img_fails = len(CREATE_IMG_FAIL_PAT.findall(log_text))
            if create_img_fails > create_img_max:
                errors.append(f"CreateImage(tex) failed count={create_img_fails} > {create_img_max}")
            fatal_matches = FATAL_PAT.findall(log_text)
            if fatal_matches:
                errors.append(f"fatal/ANR marker detected: {fatal_matches[:3]}")
            telem_matches = classify_power_source(log_text)
            if telem_matches:
                errors.append(f"forbidden synthetic/unflagged telemetry detected: {sorted(set(telem_matches))}")

    structural_ok = len(errors) == 0

    # --- Visual checks ---
    visual_info: Optional[Dict[str, Any]] = None
    visual_status = "PENDING(F)"
    if png_path is not None:
        if not png_path.is_file():
            visual_status = gl.STATUS_FAIL
            errors.append(f"missing screenshot PNG: {png_path}")
        else:
            try:
                g_path = golden_path if (golden_path is not None and golden_path.is_file()) else None
                if golden_path is not None and not golden_path.is_file():
                    visual_status = "PENDING(F)"
                visual_info = ic.compare_images(
                    png_path,
                    golden_path=g_path,
                    ssim_min=ssim_min,
                    psnr_min=psnr_min,
                )
                if visual_info["subrect_clip"]:
                    visual_status = gl.STATUS_FAIL
                    errors.append(f"subrect clip detected: {visual_info['clip_reason']}")
                elif g_path is not None:
                    if visual_info["visual_pass"]:
                        visual_status = gl.STATUS_PASS
                    else:
                        visual_status = gl.STATUS_FAIL
                        errors.append(
                            f"visual mismatch: ssim={visual_info['ssim']} (min {ssim_min}) "
                            f"psnr={visual_info['psnr_db']} (min {psnr_min})"
                        )
                else:
                    visual_status = "PENDING(F)"
            except Exception as exc:
                visual_status = gl.STATUS_FAIL
                errors.append(f"PNG comparison error: {exc}")

    # --- VVL checks (fail-closed on missing layer/sync/callback/error/hazard fields) ---
    vvl_status = "PENDING(C)"
    vvl_layer_ms = VVL_LAYER_PAT.findall(log_text)
    vvl_sync_act_ms = VVL_SYNC_ACT_PAT.findall(log_text)
    vvl_err_ms = VVL_ERR_PAT.findall(log_text)
    vvl_sync_ms = VVL_SYNC_PAT.findall(log_text)
    vvl_cb_ms = VVL_CB_PAT.findall(log_text)
    vvl_unk_ms = VVL_UNKNOWN_STRUCT_PAT.findall(log_text)

    vvl_layer_m = bool(vvl_layer_ms)
    vvl_sync_act_m = bool(vvl_sync_act_ms)
    vvl_err_m = bool(vvl_err_ms)
    vvl_sync_m = bool(vvl_sync_ms)
    vvl_cb_m = bool(vvl_cb_ms)
    vvl_unk_m = bool(vvl_unk_ms)

    vvl_details: Optional[Dict[str, int]] = None
    if vvl_variant or vvl_layer_m or vvl_sync_act_m or vvl_err_m or vvl_sync_m or vvl_cb_m or vvl_unk_m:
        layer_active = min(int(x) for x in vvl_layer_ms) if vvl_layer_ms else 0
        sync_active = min(int(x) for x in vvl_sync_act_ms) if vvl_sync_act_ms else 0
        cb_cnt = max(int(x) for x in vvl_cb_ms) if vvl_cb_ms else 0
        err_cnt = max(int(x) for x in vvl_err_ms) if vvl_err_ms else -1
        sync_cnt = max(int(x) for x in vvl_sync_ms) if vvl_sync_ms else -1
        unk_cnt = max(int(x) for x in vvl_unk_ms) if vvl_unk_ms else 0
        vvl_details = {
            "layer_active": layer_active,
            "sync_active": sync_active,
            "callbacks": cb_cnt,
            "errors": err_cnt,
            "sync_hazards": sync_cnt,
            "unknown_structs": unk_cnt,
        }
        if (
            layer_active == 1
            and sync_active == 1
            and cb_cnt > 0
            and err_cnt == 0
            and sync_cnt == 0
            and unk_cnt == 0
        ):
            vvl_status = gl.STATUS_PASS
        else:
            vvl_status = gl.STATUS_FAIL
            errors.append(
                f"VVL gate failed: layer_active={layer_active} sync_active={sync_active} "
                f"callbacks={cb_cnt} errors={err_cnt} sync_hazards={sync_cnt} unknown_structs={unk_cnt}"
            )

    structural_status = gl.STATUS_PASS if structural_ok else gl.STATUS_FAIL
    if structural_status == gl.STATUS_FAIL or visual_status == gl.STATUS_FAIL or vvl_status == gl.STATUS_FAIL:
        overall_status = gl.STATUS_FAIL
        exit_code = gl.EXIT_FAIL
    else:
        overall_status = gl.STATUS_PASS
        exit_code = gl.EXIT_PASS

    full_l2_status = (
        gl.STATUS_PASS
        if (structural_status == gl.STATUS_PASS and visual_status == gl.STATUS_PASS and vvl_status == gl.STATUS_PASS)
        else (gl.STATUS_FAIL if overall_status == gl.STATUS_FAIL else gl.STATUS_PENDING)
    )

    return {
        "schema_version": gl.SCHEMA_VERSION,
        "shard": shard_id,
        "episode": shard_spec.get("episode", "unknown"),
        "tier": shard_spec.get("tier", "A"),
        "timeout_sec": timeout_sec,
        "ssim_min": ssim_min,
        "psnr_min": psnr_min,
        "create_image_fail_count": create_img_fails,
        "create_image_fail_max": create_img_max,
        "rc": rc,
        "timed_out": timed_out,
        "structural_status": structural_status,
        "visual_status": visual_status,
        "vvl_status": vvl_status,
        "full_l2_status": full_l2_status,
        "status": overall_status,
        "exit_code": exit_code,
        "visual": visual_info,
        "vvl": vvl_details,
        "errors": errors,
    }


def _adb_shell_bash(repo_root: pathlib.Path, serial: str, cmd_body: str, timeout: int = 60) -> subprocess.CompletedProcess[str]:
    env_sh = repo_root / "tools" / "android" / "_env.sh"
    serial_flag = f"-s '{serial}' " if serial else ""
    script = f"set -euo pipefail; source '{env_sh}'; \"$ADB\" {serial_flag}{cmd_body}"
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=timeout)


def run_device_shard(
    repo_root: pathlib.Path,
    shard_spec: Dict[str, Any],
    gates: Dict[str, Any],
    device_dir: str,
    serial: str,
    golden_path: Optional[pathlib.Path],
    vvl_variant: bool,
    collect_secs: int,
) -> Dict[str, Any]:
    shard_id = str(shard_spec["id"])
    timeout_sec = int(shard_spec["timeout_sec"])
    episode = str(shard_spec.get("episode", "iv"))
    if episode == "all":
        episode = "iv"
    qa_root = f"{device_dir.rstrip('/')}/_y700_userdata/qa_sandbox"

    # Isolate QA sandbox (NEVER touch player saves/)
    _adb_shell_bash(repo_root, serial, f"shell \"rm -rf '{qa_root}'/* && mkdir -p '{qa_root}'\"")
    _adb_shell_bash(repo_root, serial, "shell am force-stop com.gta4recomp")
    _adb_shell_bash(repo_root, serial, "logcat -c")

    # Launch with userdata_profile=qa
    launch_cmd = (
        f"shell am start -W -n com.gta4recomp/.MainActivity "
        f"--ez auto_launch true "
        f"--es episode {episode} "
        f"--es gameDir '{device_dir}' "
        f"--es userdata_profile qa"
    )
    timed_out = False
    rc = 0
    try:
        proc = _adb_shell_bash(repo_root, serial, launch_cmd, timeout=timeout_sec)
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        timed_out = True
        rc = 124

    if not timed_out and rc == 0 and collect_secs > 0:
        time.sleep(collect_secs)

    with tempfile.TemporaryDirectory(prefix=f"gta4_{shard_id}_") as td:
        log_path = pathlib.Path(td) / f"{shard_id}.log"
        png_path = pathlib.Path(td) / f"{shard_id}.png"

        lc = _adb_shell_bash(repo_root, serial, "logcat -d -v time", timeout=60)
        log_path.write_text(lc.stdout, encoding="utf-8", errors="replace")

        env_sh = repo_root / "tools" / "android" / "_env.sh"
        serial_flag = f"-s '{serial}' " if serial else ""
        sc_script = f"set -euo pipefail; source '{env_sh}'; \"$ADB\" {serial_flag}exec-out screencap -p > '{png_path}'"
        subprocess.run(["bash", "-c", sc_script], timeout=60, check=False)

        _adb_shell_bash(repo_root, serial, "shell am force-stop com.gta4recomp", timeout=30)

        return evaluate_y700_shard(
            shard_spec=shard_spec,
            gates=gates,
            log_path=log_path,
            png_path=png_path,
            golden_path=golden_path,
            rc=rc,
            timed_out=timed_out,
            vvl_variant=vvl_variant,
        )


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Single-device Mac ADB Y700 shard runner")
    parser.add_argument("--shard", required=True, help="Shard ID (S00..S35)")
    parser.add_argument("--gates", type=pathlib.Path, default=REPO_ROOT_DEFAULT / "docs" / "y700_gates_v2.json")
    parser.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="Print execution plan without touching device")
    mode.add_argument("--device", action="store_true", help="Execute shard on connected TB323FU")
    mode.add_argument("--evaluate-only", action="store_true", help="Evaluate provided log/png artifacts offline")
    parser.add_argument("--log", type=pathlib.Path)
    parser.add_argument("--png", type=pathlib.Path)
    parser.add_argument("--golden", type=pathlib.Path)
    parser.add_argument("--rc", type=int, default=0)
    parser.add_argument("--timed-out", action="store_true")
    parser.add_argument("--vvl-variant", action="store_true")
    parser.add_argument("--device-dir", default=os.environ.get("Y700_GAME_DIR", "/sdcard/Download/GTAIV"))
    parser.add_argument("--serial", default=os.environ.get("GTA4_ADB_SERIAL", ""))
    parser.add_argument("--collect-secs", type=int, default=12)
    parser.add_argument("--out", type=pathlib.Path)
    args = parser.parse_args(argv)

    try:
        gates = gl.load_gates(args.gates)
        shard_spec = gl.get_shard_spec(gates, args.shard)
    except Exception as exc:
        print(f"[ERR] {exc}", file=sys.stderr)
        return gl.EXIT_ERROR

    if args.dry_run or (not args.device and not args.evaluate_only):
        psnr_min = gl.lookup_gate(gates, "environments.l2_y700_device_audit.shard_runner.golden_psnr_db_min")
        ssim_min = shard_spec.get("golden_ssim_min", gl.lookup_gate(gates, "environments.l2_y700_device_audit.shard_runner.golden_ssim_min"))
        plan = {
            "mode": "dry-run",
            "shard": shard_spec["id"],
            "episode": shard_spec.get("episode"),
            "tier": shard_spec.get("tier"),
            "timeout_sec": shard_spec["timeout_sec"],
            "ssim_min": ssim_min,
            "psnr_min": psnr_min,
            "userdata_profile": "qa",
            "qa_sandbox": f"{args.device_dir.rstrip('/')}/_y700_userdata/qa_sandbox",
            "save_fixtures": shard_spec.get("save_fixtures", []),
        }
        rendered = json.dumps(plan, indent=2)
        if args.out is not None:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(rendered + "\n", encoding="utf-8")
        print(f"[SHARD-DRYRUN] {plan['shard']} timeout={plan['timeout_sec']}s SSIM>={ssim_min} PSNR>={psnr_min} profile=qa")
        print(rendered)
        return 0

    if args.evaluate_only:
        report = evaluate_y700_shard(
            shard_spec=shard_spec,
            gates=gates,
            log_path=args.log,
            png_path=args.png,
            golden_path=args.golden,
            rc=args.rc,
            timed_out=args.timed_out,
            vvl_variant=args.vvl_variant,
        )
    else:
        report = run_device_shard(
            repo_root=args.repo_root.resolve(),
            shard_spec=shard_spec,
            gates=gates,
            device_dir=args.device_dir,
            serial=args.serial,
            golden_path=args.golden,
            vvl_variant=args.vvl_variant,
            collect_secs=args.collect_secs,
        )

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(rendered + "\n", encoding="utf-8")
    print(
        f"[SHARD] {report['shard']} status={report['status']} "
        f"structural={report['structural_status']} visual={report['visual_status']} vvl={report['vvl_status']}"
    )
    if report["exit_code"] != 0:
        print(rendered, file=sys.stderr)
    return int(report["exit_code"])


if __name__ == "__main__":
    raise SystemExit(main())
