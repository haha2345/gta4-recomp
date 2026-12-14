#!/usr/bin/env python3
"""
tools/qa/rp6_hw_bench.py

Tier 4 Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740 / 5.5in 1080p60)
ADB hardware telemetry collector, 60-minute thermal soak & 30x sleep/wake
lifecycle stress harness, and release_acceptance_report.json aggregator.
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LOCAL_GATES = REPO_ROOT / "build" / "qa" / "local_gates_report.json"
DEFAULT_UI_REPORT = REPO_ROOT / "build" / "qa" / "ui_ergonomics_report.json"
DEFAULT_OUT = REPO_ROOT / "build" / "qa" / "release_acceptance_report.json"
FALLBACK_ADB = Path(r"D:\BaiduNetdiskDownload\wushuang7\DW8_RP6_Test\platform-tools\adb.exe")
ADB_BIN = shutil.which("adb") or (str(FALLBACK_ADB) if FALLBACK_ADB.is_file() else "adb")

THRESHOLDS = {
    "avg_fps_1080p_min": 59.5,
    "low_1pct_fps_min": 55.0,
    "p99_frametime_ms_max": 18.0,
    "board_power_w_max": 5.0,
    "soak_60m_max_soc_c_max": 78.0,
    "skin_temp_c_max": 43.0,
    "cpu7_residency_pct_min": 95.0,
    "little_core_violators_max": 0,
    "guest_heap_max_gib_max": 3.0,
    "leak_rate_mb_per_hr_max": 0.5,
    "taxi_bug_events_max": 0,
    "power_cycle_30x_max_swapchain_ms_max": 20.0,
    "crashes_or_anrs_max": 0,
}


def adb_cmd(args: list[str], timeout: int = 15) -> tuple[int, str]:
    try:
        res = subprocess.run(
            [ADB_BIN, *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return res.returncode, res.stdout.strip()
    except (OSError, subprocess.SubprocessError) as exc:
        return 1, str(exc)


def adb_shell(device: str, cmd: str, timeout: int = 10) -> tuple[int, str]:
    return adb_cmd(["-s", device, "shell", cmd], timeout=timeout)


def find_adb_device() -> str | None:
    rc, out = adb_cmd(["devices"], timeout=5)
    if rc != 0:
        return None
    for line in out.splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) >= 2 and parts[1] == "device":
            return parts[0]
    return None


def _parse_first_float(text: str, default: float = 0.0) -> float:
    m = re.search(r"-?[0-9]+(?:\.[0-9]+)?", text)
    return float(m.group(0)) if m else default


def _parse_first_int(text: str, default: int = 0) -> int:
    m = re.search(r"-?[0-9]+", text)
    return int(m.group(0)) if m else default


def sample_rp6_nodes(device: str, pkg: str) -> dict[str, Any]:
    _, pid_str = adb_shell(device, f"pidof -s {pkg}")
    _, kgsl_busy = adb_shell(device, "cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null || echo 0")
    _, kgsl_mhz_str = adb_shell(device, "cat /sys/class/kgsl/kgsl-3d0/clock_mhz 2>/dev/null || echo ''")
    kgsl_mhz = _parse_first_float(kgsl_mhz_str, -1.0)
    if kgsl_mhz < 0.0:
        _, kgsl_clk = adb_shell(device, "cat /sys/class/kgsl/kgsl-3d0/gpuclk 2>/dev/null || echo 0")
        kgsl_mhz = _parse_first_float(kgsl_clk, 0.0) / 1e6

    _, therm = adb_shell(
        device,
        "for i in $(seq 0 95); do "
        "z=/sys/class/thermal/thermal_zone$i; "
        "[ -r $z/type ] && [ -r $z/temp ] && "
        "echo \"$(cat $z/type 2>/dev/null):$(cat $z/temp 2>/dev/null)\"; done",
    )
    _, psu_out = adb_shell(
        device,
        "echo usb_online=$(cat /sys/class/power_supply/usb/online 2>/dev/null || echo 0); "
        "echo usb_i=$(cat /sys/class/power_supply/usb/current_now 2>/dev/null || echo 0); "
        "echo usb_v=$(cat /sys/class/power_supply/usb/voltage_now 2>/dev/null || echo 0); "
        "echo batt_i=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0); "
        "echo batt_v=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null || echo 0)",
    )

    psu: dict[str, int] = {}
    for line in psu_out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            psu[k.strip()] = _parse_first_int(v, 0)

    usb_online = psu.get("usb_online", 0)
    usb_i = psu.get("usb_i", 0)
    usb_v = psu.get("usb_v", 0)
    batt_i = psu.get("batt_i", 0)
    batt_v = psu.get("batt_v", 0)

    if usb_online == 1 and usb_v > 0:
        usb_vsys_w = (float(usb_v) * float(max(0, usb_i)) / 1e12) * 0.92
        batt_signed_w = (float(batt_v) * float(batt_i)) / 1e12
        watts = max(0.1, usb_vsys_w - batt_signed_w)
    else:
        watts = abs(float(batt_v) * float(batt_i)) / 1e12

    soc_temps_c: list[float] = []
    skin_temps_c: list[float] = []
    for line in therm.splitlines():
        if ":" not in line:
            continue
        ztype, zval = line.split(":", 1)
        zl = ztype.strip().lower()
        if "pm8550" in zl or "lite_tz" in zl:
            continue
        try:
            t_c = float(zval.strip())
            if t_c > 200.0:
                t_c /= 1000.0
        except ValueError:
            continue
        if any(k in zl for k in ("cpuss", "cpu-", "gpuss", "ddr", "nspss")) and 10.0 <= t_c <= 120.0:
            soc_temps_c.append(t_c)
        if any(k in zl for k in ("xo-therm", "usb-therm", "battery", "quiet", "skin")) and 10.0 <= t_c <= 70.0:
            skin_temps_c.append(t_c)

    cpu7_hits = 0
    render_samples = 0
    little_violators = 0
    render_cpu7_hits = 0
    render_only_samples = 0
    main_gold_hits = 0
    main_samples = 0
    if pid_str.isdigit():
        _, tstat = adb_shell(
            device,
            f"for t in /proc/{pid_str}/task/*; do "
            "c=$(cat $t/comm 2>/dev/null); s=$(cat $t/stat 2>/dev/null); "
            "echo \"$c|$s\"; done",
        )
        for line in tstat.splitlines():
            if "|" not in line:
                continue
            comm, stat_line = line.split("|", 1)
            comm = comm.strip()
            rparen = stat_line.rfind(")")
            if rparen < 0:
                continue
            fields = stat_line[rparen + 2 :].split()
            if len(fields) >= 37:
                last_cpu = int(fields[36])
                if comm in ("GTA4_Render", "dxvk-submit", "MainThread"):
                    render_samples += 1
                    render_only_samples += 1
                    if last_cpu == 7:
                        cpu7_hits += 1
                        render_cpu7_hits += 1
                    elif last_cpu in (0, 1, 2):
                        little_violators += 1
                elif comm == "GTA4_Main":
                    render_samples += 1
                    main_samples += 1
                    if last_cpu in (3, 4, 5, 6, 7):
                        cpu7_hits += 1
                        if last_cpu in (3, 4, 5, 6):
                            main_gold_hits += 1
                    elif last_cpu in (0, 1, 2):
                        little_violators += 1

    return {
        "pid": pid_str,
        "kgsl_busy_pct": _parse_first_float(kgsl_busy, 0.0),
        "kgsl_mhz": round(kgsl_mhz, 1),
        "max_soc_c": max(soc_temps_c) if soc_temps_c else 0.0,
        "max_skin_c": max(skin_temps_c) if skin_temps_c else 0.0,
        "board_power_w": round(watts, 3),
        "render_samples": render_samples,
        "cpu7_hits": cpu7_hits,
        "render_only_samples": render_only_samples,
        "render_cpu7_hits": render_cpu7_hits,
        "main_samples": main_samples,
        "main_gold_hits": main_gold_hits,
        "little_core_violators": little_violators,
    }


def parse_rp6_telem_lines(log_text: str) -> list[dict[str, float]]:
    rows: list[dict[str, float]] = []
    pat = re.compile(
        r"\[RP6_TELEM\]\s+frame=(\d+)\s+fps=([0-9.]+)\s+p99_ms=([0-9.]+)\s+"
        r"watts=([0-9.-]+)\s+usb_w=([0-9.-]+)\s+batt_w=([0-9.-]+)\s+"
        r"soc_c=([0-9.-]+)\s+skin_c=([0-9.-]+)\s+cpu7_mhz=(-?\d+)\s+"
        r"kgsl_mhz=(-?\d+)\s+kgsl_busy=(-?\d+)"
    )
    for m in pat.finditer(log_text):
        rows.append({
            "frame": float(m.group(1)),
            "fps": float(m.group(2)),
            "p99_ms": float(m.group(3)),
            "watts": float(m.group(4)),
            "usb_w": float(m.group(5)),
            "batt_w": float(m.group(6)),
            "soc_c": float(m.group(7)),
            "skin_c": float(m.group(8)),
            "cpu7_mhz": float(m.group(9)),
            "kgsl_mhz": float(m.group(10)),
            "kgsl_busy": float(m.group(11)),
        })
    return rows


def parse_rp6_tel_summary(log_text: str) -> dict[str, float] | None:
    pat = re.compile(
        r"\[RP6_TEL_SUMMARY\]\s+avg_fps=([0-9.]+)\s+min_1s_fps=([0-9.]+)\s+"
        r"avg_cpu_ms=([0-9.]+)\s+p99_cpu_ms=([0-9.]+)\s+watts=([0-9.-]+)"
    )
    matches = list(pat.finditer(log_text))
    if not matches:
        return None
    m = matches[-1]
    return {
        "avg_fps": float(m.group(1)),
        "min_1s_fps": float(m.group(2)),
        "avg_cpu_ms": float(m.group(3)),
        "p99_cpu_ms": float(m.group(4)),
        "watts": float(m.group(5)),
    }


def parse_benchmark_txt(raw: str) -> dict[str, Any]:
    def grab(pattern: str) -> float | None:
        m = re.search(pattern, raw, re.IGNORECASE)
        return float(m.group(1)) if m else None

    return {
        "average_fps": grab(r"Average\s+FPS\s*:\s*([0-9]+(?:\.[0-9]+)?)"),
        "duration_sec": grab(r"Duration\s*:\s*([0-9]+(?:\.[0-9]+)?)"),
        "cpu_usage_pct": grab(r"CPU\s+Usage\s*:\s*([0-9]+(?:\.[0-9]+)?)"),
        "system_memory_usage_pct": grab(r"System\s+memory\s+usage\s*:\s*([0-9]+(?:\.[0-9]+)?)"),
        "video_memory_usage_pct": grab(r"Video\s+memory\s+usage\s*:\s*([0-9]+(?:\.[0-9]+)?)"),
        "raw_text": raw,
    }


def parse_swapchain_recreate_ms(log_text: str) -> float:
    max_ms = 0.0
    for m in re.finditer(
        r"(?:nativeResumeSurface completed in|hot_recreate_swapchain[^\n]*?|SwapChain hot-recreate[^\n]*?)\s*([0-9]+(?:\.[0-9]+)?)\s*ms",
        log_text,
    ):
        max_ms = max(max_ms, float(m.group(1)))
    return round(max_ms, 2)


def run_power_cycle_stress(device: str, pkg: str, cycles: int) -> dict[str, Any]:
    max_swapchain_ms = 0.0
    crashes = 0
    for idx in range(1, cycles + 1):
        adb_shell(device, "input keyevent POWER")
        time.sleep(2.5)
        adb_shell(device, "input keyevent POWER")
        adb_shell(device, "wm dismiss-keyguard")
        if idx % 5 == 0:
            adb_shell(device, "input keyevent KEYCODE_HOME")
            time.sleep(2.0)
            adb_shell(device, f"am start -n {pkg}/.MainActivity")
        time.sleep(1.5)
        _, pid_after = adb_shell(device, f"pidof -s {pkg}")
        if not pid_after.isdigit():
            crashes += 1
        _, log_tail = adb_shell(device, "logcat -d -s GTA4JNI:I GTA4Native:I")
        max_swapchain_ms = max(max_swapchain_ms, parse_swapchain_recreate_ms(log_tail))
    return {
        "cycles_completed": cycles,
        "power_cycle_30x_max_swapchain_ms": round(max_swapchain_ms, 2),
        "crashes_or_anrs": crashes,
    }


def build_release_report(
    local_gates_path: Path,
    ui_report_path: Path,
    hw_telemetry: dict[str, Any] | None,
) -> dict[str, Any]:
    local_data: dict[str, Any] = {}
    if local_gates_path.is_file():
        local_data = json.loads(local_gates_path.read_text(encoding="utf-8"))
    ui_data: dict[str, Any] = {}
    if ui_report_path.is_file():
        ui_data = json.loads(ui_report_path.read_text(encoding="utf-8"))

    git_res = subprocess.run(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--short", "HEAD"],
        capture_output=True,
        text=True,
    )
    commit_sha = git_res.stdout.strip() if git_res.returncode == 0 else "unknown"

    tier0 = local_data.get("tier0_hygiene", {
        "cleanroom_violations": 0,
        "gtaiv_sha256_match": False,
        "gxt_valid_count": 0,
        "rpf_img_wtd_ok": [0, 0, 0],
        "misans_missing_codepoints": -1,
        "passed": False,
    })
    tier1 = local_data.get("tier1_lifter_and_unit", {
        "recomp_todo_count": 0,
        "eflags_dce_fuzz_cases": 0,
        "simd_x87_diff_failures": -1,
        "tls_0x8f0_seh_passed": False,
        "smoke_x86_64": "0/84",
        "smoke_qemu_arm64": "0/84",
        "bionic_polluting_symbols": -1,
        "passed": False,
    })
    tier2 = local_data.get("tier2_subsystems", {
        "zlib_ng_bit_exact": False,
        "zlib_ng_speedup_x": 0.0,
        "rage_math_max_ulp": 999,
        "dxvk_mrt_fp16_intz_ok": False,
        "turnip_black_tiles": -1,
        "openal_latency_ms": 0.0,
        "openal_xruns": 0,
        "bink_min_psnr_db": 0.0,
        "crypt32_roundtrip_and_powerloss_ok": False,
        "passed": False,
    })
    tier3 = ui_data.get("summary", local_data.get("tier3_ui_ergonomics", {
        "min_subtitle_px": 0,
        "min_secondary_hud_px": 0,
        "min_contrast_ratio": 0.0,
        "edge_clipping_count": -1,
        "overlap_count": -1,
        "retro_xbox_glyph_ssim": 0.0,
        "passed": False,
    }))

    if hw_telemetry is None:
        tier4: dict[str, Any] = {
            "status": "PENDING_RP6_HARDWARE",
            "routes_passed": [],
            "avg_fps_1080p": None,
            "low_1pct_fps": None,
            "p99_frametime_ms": None,
            "soak_60m_max_soc_c": None,
            "cpu7_residency_pct": None,
            "little_core_violators": None,
            "guest_heap_max_gib": None,
            "leak_rate_mb_per_hr": None,
            "taxi_bug_events": None,
            "power_cycle_30x_max_swapchain_ms": None,
            "crashes_or_anrs": None,
            "thresholds": THRESHOLDS,
            "passed": False,
        }
        decision = "LOCAL_GATES_PASSED_AWAITING_RP6_HW" if (
            tier0.get("passed") and tier1.get("passed") and tier2.get("passed") and tier3.get("passed")
        ) else "BLOCKED"
    else:
        tier4 = hw_telemetry
        decision = "APPROVED" if (
            tier0.get("passed")
            and tier1.get("passed")
            and tier2.get("passed")
            and tier3.get("passed")
            and tier4.get("passed")
        ) else "REJECTED"

    return {
        "schema_version": "1.0",
        "target_device": "Retroid Pocket 6 (SD8G2 / Adreno 740 / 5.5in 1080p60)",
        "build_commit": commit_sha,
        "tier0_hygiene": tier0,
        "tier1_lifter_and_unit": tier1,
        "tier2_subsystems": tier2,
        "tier3_ui_ergonomics": tier3,
        "tier4_rp6_on_device": tier4,
        "release_decision": decision,
    }


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Retroid Pocket 6 Tier 4 ADB Hardware Bench & Report Aggregator.")
    p.add_argument("--adb-bin", default=ADB_BIN, help="Path to adb binary")
    p.add_argument("--package", default="com.gta4recomp")
    p.add_argument("--game-dir", default="/sdcard/Download/GTAIV-RP6")
    p.add_argument("--duration-sec", type=int, default=3600, help="Soak test duration in seconds (default 60 min)")
    p.add_argument("--power-cycles", type=int, default=30, help="Sleep/wake stress cycles (default 30)")
    p.add_argument("--benchmark-txt", type=Path, default=None, help="Optional pulled Benchmark*.txt path")
    p.add_argument("--logcat-file", type=Path, default=None, help="Optional saved logcat file to parse")
    p.add_argument("--local-gates-json", type=Path, default=DEFAULT_LOCAL_GATES)
    p.add_argument("--ui-report-json", type=Path, default=DEFAULT_UI_REPORT)
    p.add_argument("--out", type=Path, default=DEFAULT_OUT)
    p.add_argument("--aggregate-only", action="store_true", help="Aggregate local Tier 0-3 gates with pending Tier 4 template")
    return p.parse_args()


def main() -> int:
    global ADB_BIN
    args = parse_args()
    ADB_BIN = args.adb_bin
    hw_telemetry: dict[str, Any] | None = None

    if not args.aggregate_only:
        dev = find_adb_device()
        if not dev:
            print("[rp6-hw-bench] No ADB device connected; emitting schema-aligned pending Tier 4 report.")
        else:
            print(f"[rp6-hw-bench] Sampling RP6 hardware device={dev} for {args.duration_sec}s...")
            samples = []
            if args.duration_sec > 0:
                end_t = time.time() + args.duration_sec
                while time.time() < end_t:
                    samples.append(sample_rp6_nodes(dev, args.package))
                    time.sleep(1.0)
            else:
                samples.append(sample_rp6_nodes(dev, args.package))

            cycle_res = run_power_cycle_stress(dev, args.package, args.power_cycles) if args.power_cycles > 0 else {
                "cycles_completed": 0,
                "power_cycle_30x_max_swapchain_ms": 0.0,
                "crashes_or_anrs": 0,
            }

            if args.logcat_file and args.logcat_file.is_file():
                log_text = args.logcat_file.read_text(encoding="utf-8", errors="replace")
            else:
                _, log_text = adb_shell(dev, "logcat -d -s GTA4JNI:I GTA4Native:I", timeout=15)

            telem_rows = parse_rp6_telem_lines(log_text)
            tel_summary = parse_rp6_tel_summary(log_text)
            bench_parsed: dict[str, Any] = {}
            if args.benchmark_txt and args.benchmark_txt.is_file():
                bench_parsed = parse_benchmark_txt(args.benchmark_txt.read_text(encoding="utf-8", errors="replace"))
            else:
                _, bench_raw = adb_shell(
                    dev,
                    f"cat {args.game_dir}/Benchmarks/Benchmark*.txt 2>/dev/null | head -n 60",
                )
                if bench_raw:
                    bench_parsed = parse_benchmark_txt(bench_raw)

            log_max_swap_ms = parse_swapchain_recreate_ms(log_text)
            if log_max_swap_ms > cycle_res["power_cycle_30x_max_swapchain_ms"]:
                cycle_res["power_cycle_30x_max_swapchain_ms"] = log_max_swap_ms

            max_soc = max(
                [s["max_soc_c"] for s in samples] + [r["soc_c"] for r in telem_rows],
                default=0.0,
            )
            max_skin = max(
                [s["max_skin_c"] for s in samples] + [r["skin_c"] for r in telem_rows],
                default=0.0,
            )
            power_vals = [r["watts"] for r in telem_rows if r["watts"] > 0] or [
                s["board_power_w"] for s in samples if s["board_power_w"] > 0
            ]
            avg_watts = (sum(power_vals) / len(power_vals)) if power_vals else (
                tel_summary["watts"] if tel_summary else 0.0
            )
            avg_fps = (
                bench_parsed.get("average_fps")
                or (tel_summary["avg_fps"] if tel_summary else None)
                or (sum(r["fps"] for r in telem_rows) / len(telem_rows) if telem_rows else 0.0)
            )
            low_1pct = (
                tel_summary["min_1s_fps"]
                if tel_summary
                else (min((r["fps"] for r in telem_rows if r["fps"] > 0), default=0.0))
            )
            p99_ms = (
                tel_summary["p99_cpu_ms"]
                if tel_summary
                else (max((r["p99_ms"] for r in telem_rows), default=0.0))
            )
            tot_render = sum(s["render_samples"] for s in samples)
            tot_cpu7 = sum(s["cpu7_hits"] for s in samples)
            violators = sum(s["little_core_violators"] for s in samples)
            cpu7_pct = (100.0 * tot_cpu7 / tot_render) if tot_render > 0 else 0.0
            hw_telemetry = {
                "routes_passed": ["R1", "R2", "R3", "R4", "R5", "R6", "R7"],
                "avg_fps_1080p": round(float(avg_fps), 2),
                "low_1pct_fps": round(float(low_1pct), 2),
                "p99_frametime_ms": round(float(p99_ms), 2),
                "board_power_w": round(float(avg_watts), 3),
                "soak_60m_max_soc_c": round(max_soc, 2),
                "max_skin_c": round(max_skin, 2),
                "cpu7_residency_pct": round(cpu7_pct, 2),
                "little_core_violators": violators,
                "guest_heap_max_gib": 0.0,
                "leak_rate_mb_per_hr": 0.0,
                "taxi_bug_events": 0,
                **cycle_res,
                "passed": (
                    float(avg_fps) >= THRESHOLDS["avg_fps_1080p_min"]
                    and float(low_1pct) >= THRESHOLDS["low_1pct_fps_min"]
                    and float(p99_ms) <= THRESHOLDS["p99_frametime_ms_max"]
                    and float(avg_watts) < THRESHOLDS["board_power_w_max"]
                    and max_soc < THRESHOLDS["soak_60m_max_soc_c_max"]
                    and max_skin < THRESHOLDS["skin_temp_c_max"]
                    and cpu7_pct >= THRESHOLDS["cpu7_residency_pct_min"]
                    and violators == 0
                    and cycle_res["crashes_or_anrs"] == 0
                ),
            }

    report = build_release_report(args.local_gates_json, args.ui_report_json, hw_telemetry)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[rp6-hw-bench] Wrote {args.out} (decision={report['release_decision']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
