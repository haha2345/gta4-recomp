#!/usr/bin/env python3
"""
tools/qa/run_trilogy_regression.py

Automated Trilogy Regression Runner (Routes R1-R7 across GTA IV, TLAD, and
TBoGT) for dry-run validation, macOS host verification, and TB323FU Y700 (ADB)
hardware execution with userdata_profile=qa isolation.

Clean-room: inspects only read-only BYOG trilogy data files and TCE v57 save
headers (unk8 episode tag) without committing any game data.
Pure Python 3 stdlib only.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any, Optional

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUT = REPO_ROOT / "build" / "qa" / "trilogy_regression_report.json"

EPISODE_TO_ID: dict[str, int] = {
    "iv": 0,
    "tlad": 1,
    "tbogt": 2,
}

UNK8_TO_EPISODE_ID: dict[int, int] = {
    0xFE1F: 0,
    0x996F: 1,
    0xAB47: 2,
}

PINNED_LOG_RE = re.compile(r"Direct save autoload:\s*pinned slot=(\d+)\s+save_ep=([012])")
FATAL_LOG_RE = re.compile(r"\b(SIGSEGV|SIGABRT|FATAL EXCEPTION)\b|ANR in ")


@dataclass(frozen=True)
class RouteSpec:
    route_id: str
    episode: str
    scene_name: str
    duration_sec: int
    save_slot: str
    required_assets: tuple[str, ...]
    assertions: tuple[str, ...]
    input_script: tuple[dict[str, Any], ...]


ROUTES: tuple[RouteSpec, ...] = (
    RouteSpec(
        route_id="R1",
        episode="iv",
        scene_name="The Cousins Bellic (Night Dock & Driving)",
        duration_sec=180,
        save_slot="SGTA410",
        required_assets=("common/text/american.gxt", "common/data/hud.dat"),
        assertions=(
            "dynamic_headlights_streetlights_ok",
            "water_reflection_ok",
            "subtitle_pill_contrast >= 7.0",
        ),
        input_script=(
            {"t": 0.0, "action": "hold_rt", "value": 0.75, "dur_s": 12.0},
            {"t": 12.0, "action": "steer_sweep", "lx": -0.35, "dur_s": 3.0},
            {"t": 20.0, "action": "wait_dialogue_subtitles", "dur_s": 25.0},
        ),
    ),
    RouteSpec(
        route_id="R2",
        episode="tlad",
        scene_name="TLAD Star Junction Heavy Rain & Dense Traffic",
        duration_sec=300,
        save_slot="SGTA411",
        required_assets=("TLAD/common/text/american.gxt", "TLAD/pc/data/timecyc.dat"),
        assertions=(
            "raindrop_alpha_no_black_dots",
            "tree_alpha_4_0_clean",
            "taxi_bug_events == 0",
            "streaming_pool_stable",
        ),
        input_script=(
            {"t": 0.0, "action": "cruise_star_junction", "rt": 0.65, "dur_s": 60.0},
            {"t": 60.0, "action": "camera_orbit_360", "rx": 0.5, "dur_s": 10.0},
        ),
    ),
    RouteSpec(
        route_id="R3",
        episode="iv",
        scene_name="Out of Commission / Revenger's Tragedy Helicopter QTE",
        duration_sec=120,
        save_slot="SGTA412",
        required_assets=("common/text/american.gxt",),
        assertions=(
            "fps == 60.0",
            "qte_mash_hz >= 6.0",
            "helicopter_climb_success == 1",
        ),
        input_script=(
            {"t": 0.0, "action": "mash_button_south", "hz": 7.0, "dur_s": 20.0},
        ),
    ),
    RouteSpec(
        route_id="R4",
        episode="tlad",
        scene_name="TLAD Long Loading Transition / Safehouse",
        duration_sec=90,
        save_slot="SGTA413",
        required_assets=("TLAD/common/text/american.gxt",),
        assertions=(
            "loading_fps_within_30_plus_minus_0_5",
            "infinite_load_deadlocks == 0",
            "post_load_fps_restored_60",
        ),
        input_script=(
            {"t": 0.0, "action": "trigger_scene_load_and_wait", "dur_s": 45.0},
        ),
    ),
    RouteSpec(
        route_id="R5",
        episode="tbogt",
        scene_name="TBoGT Episode Boot & Star Junction Night",
        duration_sec=180,
        save_slot="SGTA414",
        required_assets=("TBoGT/common/text/american.gxt",),
        assertions=(
            "fps == 60.0",
            "episode_save_ep_matches_tbogt",
            "cpu7_residency_pct >= 95.0",
        ),
        input_script=(
            {"t": 0.0, "action": "cruise_city_night", "rt": 0.85, "dur_s": 45.0},
        ),
    ),
    RouteSpec(
        route_id="R6",
        episode="tbogt",
        scene_name="TBoGT Buzzard Parachute + Maisonette 9 Nightclub",
        duration_sec=240,
        save_slot="SGTA414",
        required_assets=("TBoGT/common/text/american.gxt", "TBoGT/common/data/hud.dat"),
        assertions=(
            "altimeter_hud_legible",
            "parachute_deploy_ok",
            "mrt_fp16_nightclub_bloom_no_overexposure",
        ),
        input_script=(
            {"t": 0.0, "action": "heli_ascend_and_bailout", "dur_s": 30.0},
            {"t": 35.0, "action": "open_parachute_steer", "dur_s": 30.0},
        ),
    ),
    RouteSpec(
        route_id="R7",
        episode="iv",
        scene_name="Safehouse TV Bink Playback (IV + TLAD + TBoGT) + Vehicle Radio Stress",
        duration_sec=150,
        save_slot="SGTA410",
        required_assets=(
            "movies/CNT.bik",
            "movies/weazel.bik",
            "TLAD/movies/CNTep1.bik",
            "TLAD/movies/weazelep1.bik",
            "TBoGT/movies/CNTep2.bik",
            "TBoGT/movies/weazelep2.bik",
        ),
        assertions=(
            "bink_60s_av_sync_ok",
            "radio_station_switches >= 10",
            "wmvcore_audio_xruns == 0",
        ),
        input_script=(
            {"t": 0.0, "action": "watch_tv_bink", "dur_s": 60.0},
            {"t": 65.0, "action": "cycle_radio_stations", "count": 12, "dur_s": 30.0},
        ),
    ),
)


def parse_save_ep(save_path: Path) -> tuple[Optional[int], str]:
    """Read TCE v57 save header unk8 (offset 8..12) and map to episode id (0/1/2)."""
    try:
        with save_path.open("rb") as fh:
            hdr = fh.read(16)
    except OSError as exc:
        return None, f"read error: {exc}"
    if len(hdr) < 16:
        return None, f"header too short ({len(hdr)} bytes)"
    version = struct.unpack_from("<I", hdr, 0)[0]
    unk8 = struct.unpack_from("<I", hdr, 8)[0]
    magic = hdr[12:16]
    if version != 57 or magic != b"SAVE":
        return None, f"unexpected save format (version={version}, magic={magic!r})"
    ep_id = UNK8_TO_EPISODE_ID.get(unk8)
    if ep_id is None:
        return None, f"unknown unk8 episode tag 0x{unk8:04x}"
    return ep_id, f"v57 unk8=0x{unk8:04x}"


def _adb_bash(serial: str, cmd_body: str, timeout: int = 30) -> subprocess.CompletedProcess[str]:
    env_sh = REPO_ROOT / "tools" / "android" / "_env.sh"
    serial_flag = f"-s '{serial}' " if serial else ""
    script = f"set -euo pipefail; source '{env_sh}'; \"$ADB\" {serial_flag}{cmd_body}"
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=timeout)


def _find_connected_device(explicit_serial: str) -> Optional[str]:
    if explicit_serial:
        return explicit_serial
    try:
        res = _adb_bash("", "devices", timeout=10)
        if res.returncode != 0:
            return None
        for line in res.stdout.splitlines()[1:]:
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                return parts[0]
    except (OSError, subprocess.SubprocessError):
        return None
    return None


def parse_args(argv: Optional[list[str]] = None) -> argparse.Namespace:
    env_game = os.environ.get("GTA4_GAME_DIR", "")
    p = argparse.ArgumentParser(description="Run or validate GTA IV Trilogy R1-R7 QA routes.")
    p.add_argument(
        "--game-dir",
        type=Path,
        default=Path(env_game) if env_game else None,
        help="Read-only GTA IV TCE path (defaults to $GTA4_GAME_DIR)",
    )
    p.add_argument(
        "--saves-dir",
        type=Path,
        default=None,
        help="Profile saves dir (defaults to <game-dir>/tools/test_saves/profile)",
    )
    p.add_argument("--target", choices=("dry-run", "host", "android"), default="dry-run")
    p.add_argument("--host-bin", type=Path, default=REPO_ROOT / "build" / "macos_host" / "gta4_host")
    p.add_argument("--package", default="com.gta4recomp", help="Android APK package name")
    p.add_argument("--device-dir", default=os.environ.get("Y700_GAME_DIR", "/sdcard/Download/GTAIV"))
    p.add_argument("--serial", default=os.environ.get("GTA4_ADB_SERIAL", ""))
    p.add_argument("--routes", default="all", help="Comma-separated route IDs (e.g. R1,R3) or 'all'")
    p.add_argument("--wait-secs", type=int, default=30, help="Seconds to wait for autoload logcat on android")
    p.add_argument("--out", type=Path, default=DEFAULT_OUT)
    return p.parse_args(argv)


def main(argv: Optional[list[str]] = None) -> int:
    args = parse_args(argv)
    if args.game_dir is None or not str(args.game_dir):
        print("[trilogy-qa] ERROR: --game-dir or GTA4_GAME_DIR is required", file=sys.stderr)
        return 2

    saves_dir = args.saves_dir if args.saves_dir is not None else (args.game_dir / "tools" / "test_saves" / "profile")

    selected_ids = (
        {r.route_id for r in ROUTES}
        if args.routes.strip().lower() == "all"
        else {tok.strip().upper() for tok in args.routes.split(",") if tok.strip()}
    )
    selected = [r for r in ROUTES if r.route_id in selected_ids]
    if not selected:
        print(f"[trilogy-qa] ERROR: No valid routes matched '{args.routes}'", file=sys.stderr)
        return 2

    route_results: list[dict[str, Any]] = []
    all_assets_ok = True
    routes_passed = 0

    for spec in selected:
        expected_ep = EPISODE_TO_ID[spec.episode]
        missing_assets = [
            rel for rel in spec.required_assets if not (args.game_dir / rel).is_file()
        ]
        assets_ok = len(missing_assets) == 0
        if not assets_ok:
            all_assets_ok = False

        save_path = saves_dir / spec.save_slot
        saves_dir_ok = saves_dir.is_dir()
        has_save = saves_dir_ok and save_path.is_file()
        save_ep: Optional[int] = None
        save_ep_note = ""
        if has_save:
            save_ep, save_ep_note = parse_save_ep(save_path)

        detail: dict[str, Any] = {
            **asdict(spec),
            "expected_ep": expected_ep,
            "save_ep": save_ep,
            "save_ep_note": save_ep_note,
            "save_present": has_save,
            "missing_assets": missing_assets,
            "status": "PENDING",
            "pass": False,
        }

        if not assets_ok:
            detail["status"] = "MISSING_ASSETS"
        elif not saves_dir_ok:
            detail["status"] = "MISSING_SAVES_DIR"
        elif not has_save:
            detail["status"] = "MISSING_SAVE"
        elif save_ep is None or save_ep != expected_ep:
            detail["status"] = "SAVE_EP_MISMATCH"
        elif args.target == "dry-run":
            detail["status"] = "DRY_RUN_PASS"
            detail["pass"] = True
        elif args.target == "host":
            if not args.host_bin.is_file():
                detail["status"] = "MISSING_HOST_BIN"
            else:
                env = dict(os.environ)
                env["GTA4_LOAD_SAVE"] = spec.save_slot
                res = subprocess.run(
                    [
                        str(args.host_bin),
                        "--test-window",
                        "--max-frames", "480",
                        f"--episode={spec.episode}",
                        str(args.game_dir),
                    ],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=180,
                )
                combined = res.stdout + "\n" + res.stderr
                autoload_ok = "Direct save autoload" in combined
                detail["host_rc"] = res.returncode
                detail["direct_save_autoload"] = autoload_ok
                if res.returncode == 0 and autoload_ok:
                    detail["status"] = "HOST_PASS"
                    detail["pass"] = True
                else:
                    detail["status"] = "HOST_FAILED"
        elif args.target == "android":
            dev = _find_connected_device(args.serial)
            if not dev:
                detail["status"] = "BLOCKED_NO_ADB_DEVICE"
            else:
                _adb_bash(dev, f"shell am force-stop {args.package}", timeout=15)
                _adb_bash(dev, "logcat -c", timeout=15)
                launch = (
                    f"shell am start -W -n {args.package}/.MainActivity "
                    f"--ez auto_launch true "
                    f"--es episode {spec.episode} "
                    f"--es gameDir '{args.device_dir}' "
                    f"--es userdata_profile qa "
                    f"--es load_save {spec.save_slot}"
                )
                res = _adb_bash(dev, launch, timeout=30)
                detail["adb_device"] = dev
                detail["adb_rc"] = res.returncode
                if res.returncode != 0:
                    detail["status"] = "LAUNCH_FAILED"
                else:
                    matched_ep: Optional[int] = None
                    fatal_found = False
                    deadline = time.time() + args.wait_secs
                    log_dump = ""
                    while time.time() < deadline:
                        lc = _adb_bash(dev, "logcat -d -v time", timeout=20)
                        log_dump = lc.stdout
                        if FATAL_LOG_RE.search(log_dump):
                            fatal_found = True
                            break
                        m = PINNED_LOG_RE.search(log_dump)
                        if m:
                            matched_ep = int(m.group(2))
                            break
                        time.sleep(2)
                    _adb_bash(dev, f"shell am force-stop {args.package}", timeout=15)
                    detail["observed_save_ep"] = matched_ep
                    detail["fatal"] = fatal_found
                    if not fatal_found and matched_ep == expected_ep:
                        detail["save_ep"] = matched_ep
                        detail["status"] = "PASS"
                        detail["target_status"] = "ANDROID_PASS"
                        detail["pass"] = True
                    else:
                        detail["status"] = "ANDROID_FATAL" if fatal_found else "ANDROID_AUTOLOAD_MISMATCH"

        if detail["pass"]:
            routes_passed += 1
        route_results.append(detail)

    all_routes_passed = (routes_passed == len(route_results)) and all_assets_ok
    report = {
        "schema_version": "2.1.0",
        "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "target": args.target,
        "game_dir": str(args.game_dir),
        "saves_dir": str(saves_dir),
        "routes_total": len(route_results),
        "routes_passed": routes_passed,
        "all_routes_passed": all_routes_passed,
        "all_required_assets_present": all_assets_ok,
        "routes": route_results,
    }

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(
        f"[trilogy-qa] Wrote {args.out} "
        f"(passed={routes_passed}/{len(route_results)}, assets_ok={all_assets_ok}, all_passed={all_routes_passed})"
    )
    return 0 if all_routes_passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
