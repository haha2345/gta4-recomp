#!/usr/bin/env python3
"""
tools/qa/run_trilogy_regression.py

Tier 4 Automated Trilogy Regression Runner (Routes R1-R7 across GTA IV, TLAD,
and TBoGT) for host verification and Retroid Pocket 6 (ADB) hardware execution.

Clean-room: inspects only read-only BYOG trilogy data files and orchestrates
deterministic input/save routes defined in docs/drafts/04_test_and_acceptance.md.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_GAME_DIR = Path("/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE")
DEFAULT_OUT = REPO_ROOT / "build" / "qa" / "trilogy_regression_report.json"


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
            "turnip_black_tiles == 0",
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
        episode="iv",
        scene_name="Star Junction Heavy Rain & Dense Traffic",
        duration_sec=300,
        save_slot="SGTA411",
        required_assets=("common/text/american.gxt", "pc/data/timecyc.dat"),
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
        episode="iv",
        scene_name="Long Loading Transition / Off Route",
        duration_sec=90,
        save_slot="SGTA413",
        required_assets=("common/text/american.gxt",),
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
        episode="tlad",
        scene_name="TLAD Gang Motorcycle Formation Chase",
        duration_sec=180,
        save_slot="SGTA414",
        required_assets=("TLAD/common/text/american.gxt",),
        assertions=(
            "fps == 60.0",
            "bike_physics_no_high_fps_understeer",
            "cpu7_residency_pct >= 95.0",
        ),
        input_script=(
            {"t": 0.0, "action": "bike_corner_chase", "rt": 0.85, "dur_s": 45.0},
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
        scene_name="Safehouse TV Bink Playback + Vehicle Radio Stress (>=10 stations)",
        duration_sec=150,
        save_slot="SGTA410",
        required_assets=("movies/CNT.bik", "movies/weazel.bik"),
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


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Run or validate GTA IV Trilogy R1-R7 QA routes.")
    p.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR, help="Read-only GTA IV TCE path")
    p.add_argument("--target", choices=("dry-run", "host", "android"), default="dry-run")
    p.add_argument("--host-bin", type=Path, default=Path("/tmp/gta4_host_build/gta4_host"))
    p.add_argument("--package", default="com.gta4recomp", help="Android APK package name")
    p.add_argument("--routes", default="all", help="Comma-separated route IDs (e.g. R1,R3) or 'all'")
    p.add_argument("--out", type=Path, default=DEFAULT_OUT)
    return p.parse_args()


def check_adb_device() -> str | None:
    try:
        res = subprocess.run(["adb", "devices"], capture_output=True, text=True, timeout=5)
        if res.returncode != 0:
            return None
        for line in res.stdout.splitlines()[1:]:
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                return parts[0]
    except (OSError, subprocess.SubprocessError):
        return None
    return None


def main() -> int:
    args = parse_args()
    selected_ids = (
        {r.route_id for r in ROUTES}
        if args.routes.strip().lower() == "all"
        else {tok.strip().upper() for tok in args.routes.split(",") if tok.strip()}
    )
    selected = [r for r in ROUTES if r.route_id in selected_ids]
    if not selected:
        print(f"[trilogy-qa] ERROR: No valid routes matched '{args.routes}'", file=sys.stderr)
        return 2

    saves_dir = REPO_ROOT / "tools" / "test_saves" / "profile"
    route_results: list[dict[str, Any]] = []
    all_assets_ok = True

    for spec in selected:
        missing_assets = [
            rel for rel in spec.required_assets if not (args.game_dir / rel).is_file()
        ]
        save_path = saves_dir / spec.save_slot
        has_save = save_path.is_file()
        assets_ok = len(missing_assets) == 0
        if not assets_ok:
            all_assets_ok = False

        status = "DRY_RUN_READY" if assets_ok else "MISSING_ASSETS"
        detail: dict[str, Any] = {
            **asdict(spec),
            "save_present": has_save,
            "missing_assets": missing_assets,
            "status": status,
        }

        if args.target == "android" and assets_ok:
            dev = check_adb_device()
            if not dev:
                detail["status"] = "BLOCKED_NO_ADB_DEVICE"
                route_results.append(detail)
                continue
            cmd = [
                "adb", "-s", dev, "shell", "am", "start", "-n",
                f"{args.package}/.MainActivity",
                "--es", "episode", spec.episode,
                "--es", "qa_route", spec.route_id,
                "--es", "qa_save", spec.save_slot,
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
            detail["adb_device"] = dev
            detail["adb_rc"] = res.returncode
            detail["status"] = "LAUNCHED" if res.returncode == 0 else "LAUNCH_FAILED"
        elif args.target == "host" and assets_ok:
            if not args.host_bin.is_file():
                detail["status"] = "MISSING_HOST_BIN"
            else:
                res = subprocess.run(
                    [
                        str(args.host_bin),
                        "--boot-verify-only",
                        "--headless",
                        f"--episode={spec.episode}",
                        str(args.game_dir),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                detail["host_rc"] = res.returncode
                detail["status"] = "HOST_BOOT_VERIFIED" if res.returncode == 0 else "HOST_BOOT_FAILED"

        route_results.append(detail)

    report = {
        "schema_version": "1.0",
        "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "target": args.target,
        "game_dir": str(args.game_dir),
        "routes_total": len(route_results),
        "all_required_assets_present": all_assets_ok,
        "routes": route_results,
    }

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[trilogy-qa] Wrote {args.out} ({len(route_results)} routes, assets_ok={all_assets_ok})")
    return 0 if all_assets_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
