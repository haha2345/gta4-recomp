#!/usr/bin/env python3
"""
tools/qa/analyze_ablation.py

Pure Python 3 stdlib analyzer for Y700 (TB323FU) efficiency & ablation experiments.
Computes:
  - Partitioned 3D center and native-resolution 3K HUD SSIM / PSNR vs B0 reference PNGs
    (plus 3D edge-sharpness Laplacian variance & subrect clip check)
  - Steady-state 1 Hz telemetry summaries (native_fps, output_fps, dt_p99_ms, dt_p99_9_ms,
    gpu_ms, gbuf_ms, upscale_ms, fg_ms, npu_ms, render_cpu_ms, suboptimal_count,
    vk_tile_demote, crash/anr/create_image_fail/vvl_errors)
  - Cold-start thermal rise (delta_soc_c, delta_skin_c, peak temps) under plugged-in bypass
  - simpleperf PMU metrics (cpu_cycles, instructions, ipc, branch_mpki, l1d_refill_mpki)
  - Per-scene and aggregate deltas vs B0 baseline + hard-redline verdict adjudication
  - Writes docs/experiments/evidence/exp_<ID>.json

Zero third-party pip dependencies (reuses tools/qa/img_compare.py).
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import re
import statistics
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import img_compare  # noqa: E402

HUD_SSIM_REDLINE = 0.995
# Normalized crop boxes (x0, y0, x1, y1) for 3040x1904 landscape GTA IV HUD/3D split:
#   - 3D center avoids minimap (bottom-left), touch controls, and subtitles.
#   - HUD core targets the inscribed opaque square of the native 3K Vulkan minimap
#     (0% 3D transparency bleed-through, 0% Android touch view overlap), while
#     hud_ring checks the full circular minimap + health/armor arc + 'N' glyph.
BOX_3D_CENTER = (0.24, 0.14, 0.74, 0.72)
BOX_HUD_RADAR_CORE = (0.080, 0.785, 0.160, 0.918)
BOX_HUD_RADAR_RING = (0.055, 0.745, 0.185, 0.955)


def crop_rgb(
    width: int,
    height: int,
    rgb: bytes,
    norm_box: Tuple[float, float, float, float],
) -> Tuple[int, int, bytes]:
    x0 = max(0, min(width - 1, int(round(norm_box[0] * width))))
    y0 = max(0, min(height - 1, int(round(norm_box[1] * height))))
    x1 = max(x0 + 1, min(width, int(round(norm_box[2] * width))))
    y1 = max(y0 + 1, min(height, int(round(norm_box[3] * height))))
    cw = x1 - x0
    ch = y1 - y0
    out = bytearray(cw * ch * 3)
    src = memoryview(rgb)
    row_stride = width * 3
    dst_stride = cw * 3
    for ry in range(ch):
        s_off = (y0 + ry) * row_stride + x0 * 3
        d_off = ry * dst_stride
        out[d_off : d_off + dst_stride] = src[s_off : s_off + dst_stride]
    return cw, ch, bytes(out)


def compute_laplacian_sharpness(width: int, height: int, luma: List[float]) -> float:
    """Mean squared 4-neighbor Laplacian energy (higher = sharper edges)."""
    if width < 3 or height < 3:
        return 0.0
    total = 0.0
    cnt = 0
    for y in range(1, height - 1):
        row = y * width
        up = row - width
        dn = row + width
        for x in range(1, width - 1):
            c = luma[row + x]
            lap = luma[up + x] + luma[dn + x] + luma[row + x - 1] + luma[row + x + 1] - 4.0 * c
            total += lap * lap
            cnt += 1
    return total / float(max(1, cnt))


def compute_opaque_radar_ring_ssim(
    width: int,
    height: int,
    argb: bytes,
    grgb: bytes,
) -> Tuple[float, float]:
    """Sample 16 x 10-degree sectors along the opaque Vulkan 3K minimap left health arc
    (100..260 deg, r=170..188 around (366, 1618.5) on 3040x1904).
    Returning the 3rd-highest of 16 sectors (30+ deg of pure opaque border+health arc) is
    immune to moving compass blips and 3D world alpha bleed, while failing any global HUD
    downscale (<3K), blur, rotation, shift, or frame-generation warp across all sectors."""
    sx = width / 3040.0
    sy = height / 1904.0
    cx = 366.0 * sx
    cy = 1618.5 * sy
    r0 = 170.0 * sx
    rh = max(10, int(round(18.0 * sx)))
    rw = 10
    stride = width * 3
    mv_a = memoryview(argb)
    mv_g = memoryview(grgb)
    secs: List[Tuple[float, float]] = []
    for k in range(16):
        la: List[float] = []
        lg: List[float] = []
        ba = bytearray(rw * rh * 3)
        bg = bytearray(rw * rh * 3)
        dst_off = 0
        for j in range(rh):
            rad = r0 + float(j)
            for i in range(rw):
                ang = math.radians(100.0 + k * 10.0 + float(i))
                px = max(0, min(width - 1, int(round(cx + rad * math.cos(ang)))))
                py = max(0, min(height - 1, int(round(cy + rad * math.sin(ang)))))
                off = py * stride + px * 3
                ra, ga, bla = mv_a[off], mv_a[off + 1], mv_a[off + 2]
                rg, gg, blg = mv_g[off], mv_g[off + 1], mv_g[off + 2]
                la.append(0.299 * ra + 0.587 * ga + 0.114 * bla)
                lg.append(0.299 * rg + 0.587 * gg + 0.114 * blg)
                ba[dst_off : dst_off + 3] = mv_a[off : off + 3]
                bg[dst_off : dst_off + 3] = mv_g[off : off + 3]
                dst_off += 3
        s = img_compare.compute_ssim_wang(rw, rh, la, lg)
        p = img_compare.compute_psnr_rgb(bytes(ba), bytes(bg))
        secs.append((s, p))
    secs.sort(key=lambda t: t[0])
    return secs[-3]


def compare_partitioned_screenshots(
    actual_path: pathlib.Path,
    ref_path: Optional[pathlib.Path] = None,
    hud_box_override: Optional[Dict[str, Tuple[float, float, float, float]]] = None,
) -> Dict[str, Any]:
    aw, ah, argb = img_compare.decode_png_rgb(actual_path)
    aw_s, ah_s, argb_s = img_compare.downsample_rgb(aw, ah, argb, max_width=760)
    clipped, clip_reason, actual_bbox = img_compare.detect_subrect_clip(aw_s, ah_s, argb_s)

    c3_w, c3_h, c3_rgb = crop_rgb(aw, ah, argb, BOX_3D_CENTER)
    c3_sw, c3_sh, c3_srgb = img_compare.downsample_rgb(c3_w, c3_h, c3_rgb, max_width=640)
    c3_luma = img_compare.rgb_to_luma_bt601(c3_sw, c3_sh, c3_srgb)
    sharpness_3d = round(compute_laplacian_sharpness(c3_sw, c3_sh, c3_luma), 3)

    res: Dict[str, Any] = {
        "actual_path": str(actual_path),
        "ref_path": str(ref_path) if ref_path else None,
        "size": [aw, ah],
        "active_bbox": list(actual_bbox),
        "subrect_clip": clipped,
        "clip_reason": clip_reason,
        "sharpness_3d": sharpness_3d,
        "ssim_3d_vs_b0": None,
        "psnr_3d_vs_b0": None,
        "hud_radar_ssim": None,
        "hud_topright_ssim": None,
        "hud_ssim_vs_b0": None,
        "hud_psnr_vs_b0": None,
        "hud_pass": None,
    }

    if ref_path is None or not ref_path.is_file():
        return res

    gw, gh, grgb = img_compare.decode_png_rgb(ref_path)
    if (aw, ah) != (gw, gh):
        res["dimension_mismatch"] = f"actual={aw}x{ah} vs ref={gw}x{gh}"
        res["hud_pass"] = False
        return res

    # 3D Center SSIM/PSNR
    g3_w, g3_h, g3_rgb = crop_rgb(gw, gh, grgb, BOX_3D_CENTER)
    g3_sw, g3_sh, g3_srgb = img_compare.downsample_rgb(g3_w, g3_h, g3_rgb, max_width=640)
    g3_luma = img_compare.rgb_to_luma_bt601(g3_sw, g3_sh, g3_srgb)
    res["ref_sharpness_3d"] = round(compute_laplacian_sharpness(g3_sw, g3_sh, g3_luma), 3)
    res["ssim_3d_vs_b0"] = round(img_compare.compute_ssim_wang(c3_sw, c3_sh, c3_luma, g3_luma), 6)
    res["psnr_3d_vs_b0"] = round(img_compare.compute_psnr_rgb(c3_srgb, g3_srgb), 4)

    # 3K Native Vulkan HUD SSIM/PSNR (no downsampling: catches 1px font blur / HUD warp)
    core_box = (hud_box_override or {}).get("radar_core", BOX_HUD_RADAR_CORE)
    ring_box = (hud_box_override or {}).get("radar_ring", BOX_HUD_RADAR_RING)

    hr_w, hr_h, hr_a = crop_rgb(aw, ah, argb, core_box)
    _, _, hr_g = crop_rgb(gw, gh, grgb, core_box)
    hr_ssim = img_compare.compute_ssim_wang(
        hr_w, hr_h,
        img_compare.rgb_to_luma_bt601(hr_w, hr_h, hr_a),
        img_compare.rgb_to_luma_bt601(hr_w, hr_h, hr_g),
    )
    hr_psnr = img_compare.compute_psnr_rgb(hr_a, hr_g)

    ht_w, ht_h, ht_a = crop_rgb(aw, ah, argb, ring_box)
    _, _, ht_g = crop_rgb(gw, gh, grgb, ring_box)
    ht_ssim = img_compare.compute_ssim_wang(
        ht_w, ht_h,
        img_compare.rgb_to_luma_bt601(ht_w, ht_h, ht_a),
        img_compare.rgb_to_luma_bt601(ht_w, ht_h, ht_g),
    )
    ht_psnr = img_compare.compute_psnr_rgb(ht_a, ht_g)

    # On full-res Y700 frames (aw >= 1500), gate hud_ssim_vs_b0 on the 100% opaque
    # Vulkan 3K minimap left health-ring annulus (0% 3D alpha bleed, immune to moving
    # compass blips, yet catches 70%/50% downscaling, 1px blur, 1px shift, and FG warp).
    if aw >= 1500 and ah >= 1000 and hud_box_override is None:
        ring_arc_ssim, ring_arc_psnr = compute_opaque_radar_ring_ssim(aw, ah, argb, grgb)
        hud_ssim = ring_arc_ssim
        hud_psnr = ring_arc_psnr
        res["hud_ring_arc_ssim"] = round(ring_arc_ssim, 6)
    else:
        hud_ssim = hr_ssim
        hud_psnr = hr_psnr

    res["hud_radar_ssim"] = round(hr_ssim, 6)
    res["hud_topright_ssim"] = round(ht_ssim, 6)
    res["hud_ring_ssim"] = round(ht_ssim, 6)
    res["hud_ssim_vs_b0"] = round(hud_ssim, 6)
    res["hud_psnr_vs_b0"] = round(hud_psnr, 4)
    res["hud_pass"] = (hud_ssim >= HUD_SSIM_REDLINE) and (not clipped)
    return res


def parse_simpleperf_stat(path: Optional[pathlib.Path]) -> Optional[Dict[str, Any]]:
    if path is None or not path.is_file():
        return None
    text = path.read_text(encoding="utf-8", errors="replace")
    counters: Dict[str, int] = {}
    duration_s: Optional[float] = None
    for line in text.splitlines():
        m_dur = re.search(r"Total test time:\s*([0-9.]+)\s*seconds", line)
        if m_dur:
            duration_s = float(m_dur.group(1))
            continue
        m_cnt = re.match(r"^\s*([0-9,]+)\s+([A-Za-z0-9_.:-]+)", line)
        if m_cnt:
            val = int(m_cnt.group(1).replace(",", ""))
            name = m_cnt.group(2)
            counters[name] = val
    if not counters:
        return None
    cycles = counters.get("cpu-cycles", 0)
    insns = counters.get("instructions", 0)
    br_miss = counters.get("branch-misses", 0)
    l1d = counters.get("raw-l1d-cache", 0)
    l1d_refill = counters.get("raw-l1d-cache-refill", 0)
    ipc = (insns / float(cycles)) if cycles > 0 else 0.0
    br_mpki = (br_miss * 1000.0 / float(insns)) if insns > 0 else 0.0
    l1d_mpki = (l1d_refill * 1000.0 / float(insns)) if insns > 0 else 0.0
    return {
        "duration_s": round(duration_s, 3) if duration_s is not None else None,
        "cpu_cycles": cycles,
        "instructions": insns,
        "ipc": round(ipc, 4),
        "branch_misses": br_miss,
        "branch_mpki": round(br_mpki, 4),
        "l1d_cache": l1d,
        "l1d_cache_refill": l1d_refill,
        "l1d_refill_mpki": round(l1d_mpki, 4),
    }


def parse_logcat_diagnostics(log_path: Optional[pathlib.Path]) -> Dict[str, Any]:
    out: Dict[str, Any] = {
        "exp_config": None,
        "crash_count": 0,
        "anr_count": 0,
        "vk_tile_demote_log": 0,
        "create_image_fail_count": 0,
        "vvl_error_count": 0,
        "vvl_sync_hazard_count": 0,
        "suboptimal_log_hits": 0,
        "watchdog_exit": False,
        "outdoor_steady_seen": False,
    }
    if log_path is None or not log_path.is_file():
        return out

    txt = log_path.read_text(encoding="utf-8", errors="replace")
    for line in txt.splitlines():
        if "[EXP_CONFIG]" in line:
            idx = line.find("{")
            if idx >= 0:
                try:
                    out["exp_config"] = json.loads(line[idx:])
                except json.JSONDecodeError:
                    pass
        if (
            "Fatal signal " in line
            or "SIGSEGV" in line
            or "SIGABRT" in line
            or "SIGILL" in line
            or "FATAL EXCEPTION" in line
        ):
            out["crash_count"] += 1
        if "ANR in com.gta4recomp" in line or "Input dispatching timed out" in line:
            out["anr_count"] += 1
        if "[VK_TILE_DEMOTE]" in line:
            out["vk_tile_demote_log"] += 1
        if "vkCreateImage failed" in line or "CreateImage failed" in line or "CreateImage_fail" in line:
            out["create_image_fail_count"] += 1
        if "Validation Error:" in line or "VUID-" in line:
            out["vvl_error_count"] += 1
            if "SYNC-" in line or "Hazard" in line or "SYNCHRONIZATION" in line:
                out["vvl_sync_hazard_count"] += 1
        if "[THERM_GUARD] Reached max_run_secs" in line:
            out["watchdog_exit"] = True
        if "[rgsc/QA] Outdoor steady confirmed" in line:
            out["outdoor_steady_seen"] = True
    return out


def _safe_mean(vals: List[float]) -> float:
    return round(statistics.mean(vals), 4) if vals else 0.0


def _safe_median(vals: List[float]) -> float:
    return round(statistics.median(vals), 4) if vals else 0.0


def _percentile(vals: List[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(math.ceil((p / 100.0) * len(s))) - 1))
    return round(s[idx], 4)


def parse_jsonl_telemetry(
    jsonl_path: pathlib.Path,
    cooldown_json: Optional[pathlib.Path] = None,
    scene_id: str = "",
) -> Dict[str, Any]:
    raw_lines = [ln.strip() for ln in jsonl_path.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip()]
    recs: List[Dict[str, Any]] = []
    for ln in raw_lines:
        try:
            obj = json.loads(ln)
            if isinstance(obj, dict):
                recs.append(obj)
        except json.JSONDecodeError:
            continue

    if not recs:
        raise ValueError(f"Empty or unreadable JSONL telemetry: {jsonl_path}")

    # Filter steady-state 3D records:
    # - Active 3D rendering: frame > 0, fps > 0, is_loading == 0, fdraws > 200 (when field present)
    # - If qa_outdoor_steady ever reaches 1, keep only post-steady records for fps/gpu/cpu stats
    has_outdoor_flag = any(int(r.get("qa_outdoor_steady", 0)) == 1 for r in recs)
    steady: List[Dict[str, Any]] = []
    for r in recs:
        frame = int(r.get("frame", 0))
        fps = float(r.get("native_fps", r.get("fps", 0.0)))
        is_load = int(r.get("is_loading", 0))
        fdraws = int(r.get("fdraws", 999))
        outdoor = int(r.get("qa_outdoor_steady", 1))
        if frame <= 0 or fps <= 0.5 or is_load != 0 or fdraws <= 200:
            continue
        if has_outdoor_flag and outdoor == 0:
            continue
        steady.append(r)

    # Drop first 2 warmup ticks of steady 3D if enough samples exist
    if len(steady) > 10:
        steady_eval = steady[2:]
    elif steady:
        steady_eval = steady
    else:
        steady_eval = [r for r in recs if float(r.get("fps", 0.0)) > 0.5]

    native_fps_vals = [float(r.get("native_fps", r.get("fps", 0.0))) for r in steady_eval]
    output_fps_vals = [float(r.get("output_fps", r.get("fps", 0.0))) for r in steady_eval]
    p99_window_vals = [float(r.get("p99_ms", 0.0)) for r in steady_eval if float(r.get("p99_ms", 0.0)) > 0.0]
    gpu_vals = [float(r.get("gpu_ms", 0.0)) for r in steady_eval if float(r.get("gpu_ms", 0.0)) > 0.0]
    gbuf_vals = [float(r.get("gbuf_ms", 0.0)) for r in steady_eval if float(r.get("gbuf_ms", 0.0)) > 0.0]
    upscale_vals = [float(r.get("upscale_ms", 0.0)) for r in steady_eval if float(r.get("upscale_ms", 0.0)) >= 0.0]
    fg_vals = [float(r.get("fg_ms", 0.0)) for r in steady_eval if float(r.get("fg_ms", 0.0)) >= 0.0]
    npu_vals = [float(r.get("npu_ms", 0.0)) for r in steady_eval if float(r.get("npu_ms", 0.0)) >= 0.0]
    rcpu_vals = [float(r.get("render_cpu_ms", 0.0)) for r in steady_eval if float(r.get("render_cpu_ms", 0.0)) > 0.0]
    drs_vals = [float(r.get("drs_pct", 0.0)) for r in steady_eval if float(r.get("drs_pct", 0.0)) > 0.0]
    kgsl_mhz_vals = [float(r.get("kgsl_mhz", 0.0)) for r in steady_eval if float(r.get("kgsl_mhz", 0.0)) > 0.0]
    kgsl_busy_vals = [float(r.get("kgsl_busy", 0.0)) for r in steady_eval]

    # Display timing (prefer final exact_sorted==1 snapshot with samples > 0, else last record with dt_samples > 0)
    dt_exact = [r for r in recs if int(r.get("dt_exact_sorted", 0)) == 1 and int(r.get("dt_samples", 0)) > 0]
    dt_any = [r for r in recs if int(r.get("dt_samples", 0)) > 0]
    dt_rec = dt_exact[-1] if dt_exact else (dt_any[-1] if dt_any else None)
    if dt_rec is not None:
        dt_p99_ms = round(float(dt_rec.get("dt_p99_ms", 0.0)), 3)
        dt_p99_9_ms = round(float(dt_rec.get("dt_p99_9_ms", 0.0)), 3)
        dt_max_ms = round(float(dt_rec.get("dt_max_ms", 0.0)), 3)
        dt_jank25 = round(float(dt_rec.get("dt_jank_25ms_per_min", 0.0)), 3)
        dt_jank18 = round(float(dt_rec.get("dt_jank_18ms_per_min", 0.0)), 3)
        dt_samples = int(dt_rec.get("dt_samples", 0))
        dt_exact_flag = int(dt_rec.get("dt_exact_sorted", 0)) == 1
    else:
        dt_p99_ms = round(_safe_mean(p99_window_vals), 3)
        dt_p99_9_ms = round(_percentile(p99_window_vals, 99.0), 3)
        dt_max_ms = round(max(p99_window_vals) if p99_window_vals else 0.0, 3)
        dt_jank25 = 0.0
        dt_jank18 = 0.0
        dt_samples = 0
        dt_exact_flag = False

    # Suboptimal count across steady run (delta from first steady sample to last steady sample)
    subopt_start = int(steady_eval[0].get("suboptimal_count", 0)) if steady_eval else 0
    subopt_end = int(steady_eval[-1].get("suboptimal_count", 0)) if steady_eval else 0
    subopt_total = int(recs[-1].get("suboptimal_count", 0))
    subopt_steady_delta = max(0, subopt_end - subopt_start)
    tile_demote_max = max(int(r.get("vk_tile_demote", 0)) for r in recs)

    # Thermal rise across entire run from cold start
    cd_soc = None
    cd_batt = None
    if cooldown_json is not None and cooldown_json.is_file():
        try:
            cd = json.loads(cooldown_json.read_text(encoding="utf-8"))
            cd_soc = cd.get("soc_c")
            cd_batt = cd.get("batt_c")
        except Exception:
            pass

    soc_series = [float(r["soc_c"]) for r in recs if float(r.get("soc_c", 0.0)) > 0.0]
    skin_series = [float(r["skin_c"]) for r in recs if float(r.get("skin_c", 0.0)) > 0.0]
    batt_series = [float(r["batt_c"]) for r in recs if float(r.get("batt_c", 0.0)) > 0.0]

    soc_start = float(cd_soc) if cd_soc is not None else (soc_series[0] if soc_series else 0.0)
    soc_end = soc_series[-1] if soc_series else 0.0
    soc_peak = max(soc_series) if soc_series else 0.0

    skin_start = skin_series[0] if skin_series else 0.0
    skin_end = skin_series[-1] if skin_series else 0.0
    skin_peak = max(skin_series) if skin_series else 0.0

    batt_start = float(cd_batt) if cd_batt is not None else (batt_series[0] if batt_series else 0.0)
    batt_end = batt_series[-1] if batt_series else 0.0
    batt_peak = max(batt_series) if batt_series else 0.0

    # Plugged-in bypass verification (0 unplugs: plugged != 0 and batt_status in {4=NOT_CHARGING, 5=FULL}).
    # Note: on a single 5V Mac USB-C data port without a second PD charger, peak >7W 3D load may draw
    # supplemental battery current while bypass mode (status=4) stays active; we track mean_abs_current_ma too.
    plugged_ok_n = sum(1 for r in recs if int(r.get("plugged", 0)) != 0)
    bypass_status_n = sum(
        1 for r in recs
        if int(r.get("plugged", 0)) != 0 and int(r.get("batt_status", 0)) in (4, 5)
    )
    quiet_bypass_n = sum(
        1 for r in recs
        if int(r.get("plugged", 0)) != 0
        and abs(float(r.get("current_ma", 999.0))) < 50.0
        and int(r.get("batt_status", 0)) in (4, 5)
    )
    abs_cur_vals = [abs(float(r.get("current_ma", 0.0))) for r in steady_eval]
    bypass_verified = (len(recs) > 0) and (plugged_ok_n == len(recs)) and (bypass_status_n >= int(0.95 * len(recs)))

    return {
        "scene_id": scene_id,
        "total_samples": len(recs),
        "steady_samples": len(steady_eval),
        "duration_s": int(recs[-1].get("elapsed_s", len(recs))),
        "frame_start": int(steady_eval[0].get("frame", 0)) if steady_eval else 0,
        "frame_end": int(steady_eval[-1].get("frame", 0)) if steady_eval else 0,
        "native_fps_mean": round(_safe_mean(native_fps_vals), 2),
        "output_fps_mean": round(_safe_mean(output_fps_vals), 2),
        "window_p99_ms_mean": round(_safe_mean(p99_window_vals), 3),
        "dt_p99_ms": dt_p99_ms,
        "dt_p99_9_ms": dt_p99_9_ms,
        "dt_max_ms": dt_max_ms,
        "dt_jank_25ms_per_min": dt_jank25,
        "dt_jank_18ms_per_min": dt_jank18,
        "dt_samples": dt_samples,
        "dt_exact_sorted": dt_exact_flag,
        "gpu_ms_mean": round(_safe_mean(gpu_vals), 3),
        "gpu_ms_median": round(_safe_median(gpu_vals), 3),
        "gbuf_ms_mean": round(_safe_mean(gbuf_vals), 3),
        "upscale_ms_mean": round(_safe_mean(upscale_vals), 3),
        "fg_ms_mean": round(_safe_mean(fg_vals), 3),
        "npu_ms_mean": round(_safe_mean(npu_vals), 3),
        "render_cpu_ms_mean": round(_safe_mean(rcpu_vals), 3),
        "drs_pct_mean": round(_safe_mean(drs_vals), 1),
        "kgsl_mhz_mean": round(_safe_mean(kgsl_mhz_vals), 1),
        "kgsl_busy_mean": round(_safe_mean(kgsl_busy_vals), 1),
        "suboptimal_steady_delta": subopt_steady_delta,
        "suboptimal_total": subopt_total,
        "vk_tile_demote": tile_demote_max,
        "thermal": {
            "soc_c_start": round(soc_start, 2),
            "soc_c_end": round(soc_end, 2),
            "soc_c_peak": round(soc_peak, 2),
            "delta_soc_c": round(soc_end - soc_start, 2),
            "delta_soc_peak_c": round(soc_peak - soc_start, 2),
            "skin_c_start": round(skin_start, 2),
            "skin_c_end": round(skin_end, 2),
            "skin_c_peak": round(skin_peak, 2),
            "delta_skin_c": round(skin_end - skin_start, 2),
            "delta_skin_peak_c": round(skin_peak - skin_start, 2),
            "batt_c_start": round(batt_start, 2),
            "batt_c_end": round(batt_end, 2),
            "batt_c_peak": round(batt_peak, 2),
        },
        "bypass_verified": bypass_verified,
        "plugged_ratio": round(plugged_ok_n / float(len(recs)), 4),
        "bypass_status_ratio": round(bypass_status_n / float(len(recs)), 4),
        "quiet_bypass_ratio": round(quiet_bypass_n / float(len(recs)), 4),
        "mean_abs_current_ma": round(_safe_mean(abs_cur_vals), 1),
    }


def compute_delta_vs_baseline(cur: Dict[str, Any], base: Dict[str, Any]) -> Dict[str, Any]:
    def _pct(c: float, b: float) -> Optional[float]:
        if abs(b) < 1e-6:
            return None
        return round(((c - b) / b) * 100.0, 2)

    ct = cur.get("thermal", {})
    bt = base.get("thermal", {})
    out: Dict[str, Any] = {
        "native_fps_delta": round(cur["native_fps_mean"] - base["native_fps_mean"], 2),
        "output_fps_delta": round(cur["output_fps_mean"] - base["output_fps_mean"], 2),
        "dt_p99_ms_delta": round(cur["dt_p99_ms"] - base["dt_p99_ms"], 3),
        "dt_p99_ms_pct": _pct(cur["dt_p99_ms"], base["dt_p99_ms"]),
        "dt_p99_9_ms_delta": round(cur["dt_p99_9_ms"] - base["dt_p99_9_ms"], 3),
        "gpu_ms_delta": round(cur["gpu_ms_mean"] - base["gpu_ms_mean"], 3),
        "gpu_ms_pct": _pct(cur["gpu_ms_mean"], base["gpu_ms_mean"]),
        "gbuf_ms_pct": _pct(cur["gbuf_ms_mean"], base["gbuf_ms_mean"]),
        "upscale_ms_delta": round(cur["upscale_ms_mean"] - base["upscale_ms_mean"], 3),
        "render_cpu_ms_delta": round(cur["render_cpu_ms_mean"] - base["render_cpu_ms_mean"], 3),
        "render_cpu_ms_pct": _pct(cur["render_cpu_ms_mean"], base["render_cpu_ms_mean"]),
        "delta_soc_c_diff": round(ct.get("delta_soc_c", 0.0) - bt.get("delta_soc_c", 0.0), 2),
        "delta_skin_c_diff": round(ct.get("delta_skin_c", 0.0) - bt.get("delta_skin_c", 0.0), 2),
        "suboptimal_delta": cur["suboptimal_steady_delta"] - base["suboptimal_steady_delta"],
    }
    if cur.get("simpleperf") and base.get("simpleperf"):
        out["cpu_cycles_pct"] = _pct(cur["simpleperf"]["cpu_cycles"], base["simpleperf"]["cpu_cycles"])
        out["ipc_pct"] = _pct(cur["simpleperf"]["ipc"], base["simpleperf"]["ipc"])
    return out


def aggregate_scenes(scenes: Dict[str, Dict[str, Any]]) -> Dict[str, Any]:
    if not scenes:
        return {}
    vals = list(scenes.values())
    # Only gate HUD SSIM on fixed-camera minimap scenes (SC2_DRIVE -benchmark has no minimap & moving camera)
    hud_ssims = [
        s["image"]["hud_ssim_vs_b0"]
        for sid, s in scenes.items()
        if sid != "SC2_DRIVE" and s.get("image") and s["image"].get("hud_ssim_vs_b0") is not None
    ]
    s3d_ssims = [
        s["image"]["ssim_3d_vs_b0"]
        for sid, s in scenes.items()
        if sid != "SC2_DRIVE" and s.get("image") and s["image"].get("ssim_3d_vs_b0") is not None
    ]
    s3d_psnrs = [
        s["image"]["psnr_3d_vs_b0"]
        for sid, s in scenes.items()
        if sid != "SC2_DRIVE" and s.get("image") and s["image"].get("psnr_3d_vs_b0") is not None
    ]
    return {
        "scene_count": len(vals),
        "native_fps_mean": round(_safe_mean([s["native_fps_mean"] for s in vals]), 2),
        "output_fps_mean": round(_safe_mean([s["output_fps_mean"] for s in vals]), 2),
        "dt_p99_ms_mean": round(_safe_mean([s["dt_p99_ms"] for s in vals]), 3),
        "dt_p99_9_ms_mean": round(_safe_mean([s["dt_p99_9_ms"] for s in vals]), 3),
        "gpu_ms_mean": round(_safe_mean([s["gpu_ms_mean"] for s in vals]), 3),
        "gbuf_ms_mean": round(_safe_mean([s["gbuf_ms_mean"] for s in vals]), 3),
        "upscale_ms_mean": round(_safe_mean([s["upscale_ms_mean"] for s in vals]), 3),
        "fg_ms_mean": round(_safe_mean([s["fg_ms_mean"] for s in vals]), 3),
        "npu_ms_mean": round(_safe_mean([s["npu_ms_mean"] for s in vals]), 3),
        "render_cpu_ms_mean": round(_safe_mean([s["render_cpu_ms_mean"] for s in vals]), 3),
        "delta_soc_c_mean": round(_safe_mean([s["thermal"]["delta_soc_c"] for s in vals]), 2),
        "delta_skin_c_mean": round(_safe_mean([s["thermal"]["delta_skin_c"] for s in vals]), 2),
        "suboptimal_steady_total": sum(int(s["suboptimal_steady_delta"]) for s in vals),
        "vk_tile_demote_total": sum(int(s["vk_tile_demote"]) for s in vals),
        "crash_count_total": sum(int(s["log_diag"]["crash_count"]) for s in vals),
        "anr_count_total": sum(int(s["log_diag"]["anr_count"]) for s in vals),
        "create_image_fail_total": sum(int(s["log_diag"]["create_image_fail_count"]) for s in vals),
        "vvl_error_total": sum(int(s["log_diag"]["vvl_error_count"]) for s in vals),
        "vvl_sync_hazard_total": sum(int(s["log_diag"]["vvl_sync_hazard_count"]) for s in vals),
        "hud_ssim_min": round(min(hud_ssims), 6) if hud_ssims else None,
        "hud_ssim_mean": round(_safe_mean(hud_ssims), 6) if hud_ssims else None,
        "ssim_3d_mean": round(_safe_mean(s3d_ssims), 6) if s3d_ssims else None,
        "psnr_3d_mean": round(_safe_mean(s3d_psnrs), 4) if s3d_psnrs else None,
        "all_bypass_verified": all(bool(s["bypass_verified"]) for s in vals),
        "any_subrect_clip": any(bool((s.get("image") or {}).get("subrect_clip", False)) for s in vals),
    }


def evaluate_redlines_and_verdict(
    exp_id: str,
    agg: Dict[str, Any],
    agg_delta: Optional[Dict[str, Any]],
    player_untouched: bool,
    require_vvl: bool = False,
) -> Tuple[bool, List[str], str]:
    failed: List[str] = []
    if not player_untouched:
        failed.append("player_untouched!=true")
    if agg.get("crash_count_total", 0) != 0:
        failed.append(f"crash_count={agg.get('crash_count_total')}")
    if agg.get("anr_count_total", 0) != 0:
        failed.append(f"anr_count={agg.get('anr_count_total')}")
    if agg.get("vk_tile_demote_total", 0) != 0:
        failed.append(f"vk_tile_demote={agg.get('vk_tile_demote_total')}")
    if agg.get("create_image_fail_total", 0) != 0:
        failed.append(f"create_image_fail={agg.get('create_image_fail_total')}")
    if not agg.get("all_bypass_verified", False):
        failed.append("bypass_not_verified")
    if agg.get("any_subrect_clip", False):
        failed.append("subrect_clip_detected")
    hud_min = agg.get("hud_ssim_min")
    if hud_min is not None and hud_min < HUD_SSIM_REDLINE:
        failed.append(f"hud_ssim_min={hud_min:.6f}<{HUD_SSIM_REDLINE}")
    if require_vvl and (agg.get("vvl_error_total", 0) != 0 or agg.get("vvl_sync_hazard_total", 0) != 0):
        failed.append(f"vvl_errors={agg.get('vvl_error_total')}/sync={agg.get('vvl_sync_hazard_total')}")

    passed = len(failed) == 0
    if exp_id.upper() == "B0" or exp_id.upper().startswith("B0_"):
        verdict = "BASE" if passed else "FAIL"
        return passed, failed, verdict

    if not passed:
        return False, failed, "DROP"

    if not agg_delta:
        return True, failed, "CONDITIONAL"

    gpu_pct = agg_delta.get("gpu_ms_pct") or 0.0
    rcpu_pct = agg_delta.get("render_cpu_ms_pct") or 0.0
    p99_pct = agg_delta.get("dt_p99_ms_pct") or 0.0
    dsoc = agg_delta.get("delta_soc_c_diff") or 0.0
    dskin = agg_delta.get("delta_skin_c_diff") or 0.0
    out_fps_ratio = (
        agg["output_fps_mean"] / max(1.0, agg["native_fps_mean"])
        if agg.get("native_fps_mean", 0.0) > 1.0 else 1.0
    )

    strong_gain = (
        gpu_pct <= -5.0
        or rcpu_pct <= -5.0
        or p99_pct <= -5.0
        or dsoc <= -1.0
        or dskin <= -1.0
        or (out_fps_ratio >= 1.8 and (gpu_pct <= -10.0 or dsoc <= -0.8))
    )
    minor_gain = (
        gpu_pct <= -1.5
        or rcpu_pct <= -1.5
        or p99_pct <= -1.5
        or dsoc <= -0.4
        or dskin <= -0.4
        or (agg_delta.get("suboptimal_delta", 0) < 0 and agg.get("suboptimal_steady_total", 1) == 0)
    )
    if strong_gain:
        verdict = "KEEP"
    elif minor_gain:
        verdict = "CONDITIONAL"
    else:
        verdict = "DROP"
    return True, failed, verdict


def _make_synthetic_png(path: pathlib.Path, w: int, h: int, alter_hud: bool = False, alter_3d: bool = False) -> None:
    rgb = bytearray(w * h * 3)
    for y in range(h):
        for x in range(w):
            idx = (y * w + x) * 3
            r = (x * 255 // max(1, w - 1)) & 0xFF
            g = (y * 255 // max(1, h - 1)) & 0xFF
            b = ((x + y) * 127 // max(1, w + h)) & 0xFF
            if alter_3d and (0.24 * w <= x <= 0.76 * w) and (0.18 * h <= y <= 0.76 * h):
                r = min(255, r + 40)
            if alter_hud and (0.08 * w <= x <= 0.16 * w) and (0.785 * h <= y <= 0.918 * h):
                r, g, b = 255 - r, 255 - g, 255 - b
            rgb[idx] = r
            rgb[idx + 1] = g
            rgb[idx + 2] = b
    path.write_bytes(img_compare.encode_png_rgb(w, h, bytes(rgb)))


def _write_synthetic_jsonl(
    path: pathlib.Path,
    gpu_ms: float = 8.5,
    subopt_step: int = 60,
    demote: int = 0,
    soc_end: float = 48.0,
) -> None:
    lines = []
    for i in range(1, 21):
        rec = {
            "ts_mono_ns": i * 1_000_000_000,
            "elapsed_s": i,
            "frame": i * 60,
            "fdraws": 850,
            "native_fps": 60.0,
            "output_fps": 60.0,
            "fps": 60.0,
            "p99_ms": 16.8,
            "dt_p99_ms": 16.7,
            "dt_p99_9_ms": 17.5,
            "dt_max_ms": 19.2,
            "dt_jank_25ms_per_min": 0.0,
            "dt_jank_18ms_per_min": 0.2,
            "dt_consecutive_missed_vsyncs": 0,
            "dt_samples": i * 60,
            "dt_exact_sorted": 1 if i == 20 else 0,
            "gpu_ms": gpu_ms,
            "gbuf_ms": 3.2,
            "upscale_ms": 1.4,
            "fg_ms": 0.0,
            "npu_ms": 0.0,
            "render_cpu_ms": 2.1,
            "suboptimal_count": i * subopt_step,
            "vk_tile_demote": demote,
            "drs_pct": 56,
            "soc_c": 36.0 + (soc_end - 36.0) * (i / 20.0),
            "skin_c": 26.0 + 4.0 * (i / 20.0),
            "batt_c": 25.0,
            "kgsl_mhz": 680,
            "kgsl_busy": 72,
            "cpu7_mhz": 2400,
            "cpu6_mhz": 2200,
            "cpu0_mhz": 1800,
            "headroom": 0.2,
            "plugged": 1,
            "batt_status": 4,
            "current_ma": -2.0,
            "voltage_v": 3.98,
            "power_class": "BYPASS_ACTIVE",
            "bypass": 1,
            "therm_stage": 0,
            "eff_mode": "balanced",
            "disp_fps": 60,
            "is_loading": 0,
            "is_cutscene": 0,
            "qa_outdoor_steady": 1,
        }
        lines.append(json.dumps(rec))
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="gta4_ablation_selftest_") as td:
        d = pathlib.Path(td)
        ref_png = d / "b0.png"
        ok_png = d / "e01_ok.png"
        bad_hud_png = d / "e01_bad_hud.png"
        _make_synthetic_png(ref_png, 320, 200, alter_hud=False, alter_3d=False)
        _make_synthetic_png(ok_png, 320, 200, alter_hud=False, alter_3d=False)
        _make_synthetic_png(bad_hud_png, 320, 200, alter_hud=True, alter_3d=False)

        img_ok = compare_partitioned_screenshots(ok_png, ref_png)
        assert img_ok["hud_pass"] is True and img_ok["hud_ssim_vs_b0"] >= 0.999, f"positive image failed: {img_ok}"
        img_bad = compare_partitioned_screenshots(bad_hud_png, ref_png)
        assert img_bad["hud_pass"] is False and img_bad["hud_ssim_vs_b0"] < 0.995, f"HUD fault not caught: {img_bad}"

        b0_jsonl = d / "b0.jsonl"
        e01_jsonl = d / "e01.jsonl"
        bad_demote_jsonl = d / "bad_demote.jsonl"
        _write_synthetic_jsonl(b0_jsonl, gpu_ms=10.0, subopt_step=60, demote=0, soc_end=50.0)
        _write_synthetic_jsonl(e01_jsonl, gpu_ms=8.8, subopt_step=0, demote=0, soc_end=47.5)
        _write_synthetic_jsonl(bad_demote_jsonl, gpu_ms=8.8, subopt_step=0, demote=1, soc_end=47.5)

        sp_file = d / "sp.txt"
        sp_file.write_text(
            "Performance counter statistics:\n"
            "   90,000,000,000  cpu-cycles\n"
            "  180,000,000,000  instructions\n"
            "      450,000,000  branch-misses\n"
            "   70,000,000,000  raw-l1d-cache\n"
            "      700,000,000  raw-l1d-cache-refill\n"
            "Total test time: 30.005 seconds.\n",
            encoding="utf-8",
        )
        sp = parse_simpleperf_stat(sp_file)
        assert sp is not None and abs(sp["ipc"] - 2.0) < 0.01, f"simpleperf parse failed: {sp}"

        b0_sc = parse_jsonl_telemetry(b0_jsonl, scene_id="SC1_SJ_DAY")
        b0_sc["log_diag"] = parse_logcat_diagnostics(None)
        b0_sc["image"] = img_ok
        e01_sc = parse_jsonl_telemetry(e01_jsonl, scene_id="SC1_SJ_DAY")
        e01_sc["log_diag"] = parse_logcat_diagnostics(None)
        e01_sc["image"] = img_ok
        delta = compute_delta_vs_baseline(e01_sc, b0_sc)
        assert delta["gpu_ms_pct"] == -12.0, f"unexpected gpu delta: {delta}"
        passed, failed, verdict = evaluate_redlines_and_verdict(
            "E01", aggregate_scenes({"SC1_SJ_DAY": e01_sc}), delta, player_untouched=True
        )
        assert passed and not failed and verdict == "KEEP", f"expected KEEP, got {(passed, failed, verdict)}"

        # Fault injection 1: vk_tile_demote == 1 must fail -> DROP
        bad_sc = parse_jsonl_telemetry(bad_demote_jsonl, scene_id="SC1_SJ_DAY")
        bad_sc["log_diag"] = parse_logcat_diagnostics(None)
        bad_sc["image"] = img_ok
        p1, f1, v1 = evaluate_redlines_and_verdict(
            "E01", aggregate_scenes({"SC1_SJ_DAY": bad_sc}), delta, player_untouched=True
        )
        assert (not p1) and v1 == "DROP" and any("vk_tile_demote" in x for x in f1), f"demote fault missed: {(p1, f1, v1)}"

        # Fault injection 2: HUD corruption must fail -> DROP
        bad_hud_sc = dict(e01_sc)
        bad_hud_sc["image"] = img_bad
        p2, f2, v2 = evaluate_redlines_and_verdict(
            "E01", aggregate_scenes({"SC1_SJ_DAY": bad_hud_sc}), delta, player_untouched=True
        )
        assert (not p2) and v2 == "DROP" and any("hud_ssim" in x for x in f2), f"HUD fault missed: {(p2, f2, v2)}"

        # Fault injection 3: player_untouched == False must fail -> DROP
        p3, f3, v3 = evaluate_redlines_and_verdict(
            "E01", aggregate_scenes({"SC1_SJ_DAY": e01_sc}), delta, player_untouched=False
        )
        assert (not p3) and v3 == "DROP" and any("player_untouched" in x for x in f3), f"vault fault missed: {(p3, f3, v3)}"

    print("[PASS] analyze_ablation.py self-test: positive control + 3 fault injections (demote, HUD SSIM, vault) verified.")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Analyze Y700 efficiency & ablation experiment run")
    parser.add_argument("--self-test", action="store_true", help="Run positive & fault-injection self-tests")
    parser.add_argument("--exp", type=str, help="Experiment ID (e.g. B0, E01, S1)")
    parser.add_argument("--artifacts-dir", type=pathlib.Path, help="Directory holding per-scene JSONL, PNG, log, simpleperf")
    parser.add_argument("--scenes", type=str, default="SC1_SJ_DAY,SC2_DRIVE,SC3_RAIN_WATER,SC4_TBOGT_NIGHT")
    parser.add_argument("--baseline", type=pathlib.Path, help="Path to baseline exp_B0.json for delta & SSIM comparison")
    parser.add_argument("--player-untouched", type=str, default="true", help="true|false from vault SHA-256 check")
    parser.add_argument("--profile", type=str, default="bal60")
    parser.add_argument("--extra-env", type=str, default="")
    parser.add_argument("--require-vvl", action="store_true")
    parser.add_argument("--out", type=pathlib.Path, help="Output evidence JSON path")
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.exp or not args.artifacts_dir or not args.out:
        parser.error("--exp, --artifacts-dir, and --out are required unless --self-test is set")

    player_untouched = args.player_untouched.strip().lower() in ("1", "true", "yes")
    baseline_data: Optional[Dict[str, Any]] = None
    if args.baseline and args.baseline.is_file():
        baseline_data = json.loads(args.baseline.read_text(encoding="utf-8"))

    scene_ids = [s.strip() for s in args.scenes.split(",") if s.strip()]
    scenes_out: Dict[str, Dict[str, Any]] = {}

    for sid in scene_ids:
        jsonl_p = args.artifacts_dir / f"{sid}.jsonl"
        log_p = args.artifacts_dir / f"{sid}.log"
        png_p = args.artifacts_dir / f"{sid}.png"
        cd_p = args.artifacts_dir / f"{sid}_cooldown.json"
        sp_p = args.artifacts_dir / f"{sid}_simpleperf.txt"

        if not jsonl_p.is_file():
            raise FileNotFoundError(f"Missing telemetry JSONL for scene {sid}: {jsonl_p}")

        sc = parse_jsonl_telemetry(jsonl_p, cooldown_json=cd_p if cd_p.is_file() else None, scene_id=sid)
        sc["log_diag"] = parse_logcat_diagnostics(log_p if log_p.is_file() else None)
        sc["vk_tile_demote"] = max(int(sc["vk_tile_demote"]), int(sc["log_diag"]["vk_tile_demote_log"]))
        sc["simpleperf"] = parse_simpleperf_stat(sp_p if sp_p.is_file() else None)

        ref_png: Optional[pathlib.Path] = None
        if baseline_data and sid in baseline_data.get("scenes", {}):
            cand = (baseline_data["scenes"][sid].get("image") or {}).get("actual_path")
            if cand and pathlib.Path(cand).is_file():
                ref_png = pathlib.Path(cand)

        if png_p.is_file():
            sc["image"] = compare_partitioned_screenshots(png_p.resolve(), ref_png)
        else:
            sc["image"] = None

        if baseline_data and sid in baseline_data.get("scenes", {}):
            sc["delta_vs_b0"] = compute_delta_vs_baseline(sc, baseline_data["scenes"][sid])

        scenes_out[sid] = sc

    agg = aggregate_scenes(scenes_out)
    agg_delta: Optional[Dict[str, Any]] = None
    if baseline_data and "aggregate" in baseline_data:
        ba = baseline_data["aggregate"]
        def _pct(c: float, b: float) -> Optional[float]:
            if abs(b) < 1e-6:
                return None
            return round(((c - b) / b) * 100.0, 2)
        agg_delta = {
            "native_fps_delta": round(agg["native_fps_mean"] - ba["native_fps_mean"], 2),
            "output_fps_delta": round(agg["output_fps_mean"] - ba["output_fps_mean"], 2),
            "dt_p99_ms_delta": round(agg["dt_p99_ms_mean"] - ba["dt_p99_ms_mean"], 3),
            "dt_p99_ms_pct": _pct(agg["dt_p99_ms_mean"], ba["dt_p99_ms_mean"]),
            "dt_p99_9_ms_delta": round(agg["dt_p99_9_ms_mean"] - ba["dt_p99_9_ms_mean"], 3),
            "gpu_ms_delta": round(agg["gpu_ms_mean"] - ba["gpu_ms_mean"], 3),
            "gpu_ms_pct": _pct(agg["gpu_ms_mean"], ba["gpu_ms_mean"]),
            "gbuf_ms_pct": _pct(agg["gbuf_ms_mean"], ba["gbuf_ms_mean"]),
            "upscale_ms_delta": round(agg["upscale_ms_mean"] - ba["upscale_ms_mean"], 3),
            "render_cpu_ms_delta": round(agg["render_cpu_ms_mean"] - ba["render_cpu_ms_mean"], 3),
            "render_cpu_ms_pct": _pct(agg["render_cpu_ms_mean"], ba["render_cpu_ms_mean"]),
            "delta_soc_c_diff": round(agg["delta_soc_c_mean"] - ba["delta_soc_c_mean"], 2),
            "delta_skin_c_diff": round(agg["delta_skin_c_mean"] - ba["delta_skin_c_mean"], 2),
            "suboptimal_delta": agg["suboptimal_steady_total"] - ba["suboptimal_steady_total"],
        }

    redlines_ok, failed_redlines, verdict = evaluate_redlines_and_verdict(
        args.exp, agg, agg_delta, player_untouched=player_untouched, require_vvl=args.require_vvl
    )

    report = {
        "schema_version": "2.1.0",
        "exp_id": args.exp,
        "profile": args.profile,
        "extra_env": args.extra_env,
        "player_untouched": player_untouched,
        "redlines_passed": redlines_ok,
        "failed_redlines": failed_redlines,
        "verdict": verdict,
        "baseline_path": str(args.baseline) if args.baseline else None,
        "aggregate": agg,
        "delta_vs_b0": agg_delta,
        "scenes": scenes_out,
    }

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"[ABLATION:{args.exp}] verdict={verdict} redlines_passed={redlines_ok} "
        f"fps={agg['native_fps_mean']}/{agg['output_fps_mean']} "
        f"dt_p99={agg['dt_p99_ms_mean']}ms gpu={agg['gpu_ms_mean']}ms "
        f"gbuf={agg['gbuf_ms_mean']}ms up={agg['upscale_ms_mean']}ms "
        f"fg={agg['fg_ms_mean']}ms npu={agg['npu_ms_mean']}ms "
        f"rcpu={agg['render_cpu_ms_mean']}ms "
        f"dSoc={agg['delta_soc_c_mean']}C dSkin={agg['delta_skin_c_mean']}C "
        f"subopt={agg['suboptimal_steady_total']} demote={agg['vk_tile_demote_total']} "
        f"hud_ssim_min={agg['hud_ssim_min']} failed={failed_redlines}"
    )
    return 0 if redlines_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
