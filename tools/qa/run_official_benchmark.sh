#!/usr/bin/env bash
# tools/qa/run_official_benchmark.sh
#
# Runs GTA IV's official built-in benchmark (`gta4_host --rp6-sim --benchmark`)
# on WSL2 hardware GPU Vulkan (Mesa Dozen -> NVIDIA GeForce RTX 4090), captures:
#   - Official Benchmarks/Benchmark*.txt into build/qa/benchmarks/
#   - 1920x1080 PNG screenshots into build/qa/rp6_bench_frames/
#   - Structured telemetry JSON into build/qa/rp6_official_benchmark_report.json
# Asserts pass/fail gate: official_avg_fps >= 54.0 (90% of 60 FPS RP6 floor).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

GAME_DIR="/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE"
EPISODE="${GTA4_EPISODE:-iv}"
SKIP_BUILD="${GTA4_SKIP_BUILD:-0}"
MAX_FRAMES="${GTA4_BENCH_MAX_FRAMES:-0}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --episode=*)
            EPISODE="${1#*=}"
            shift
            ;;
        --episode)
            EPISODE="${2:?missing episode}"
            shift 2
            ;;
        --max-frames=*)
            MAX_FRAMES="${1#*=}"
            shift
            ;;
        --max-frames)
            MAX_FRAMES="${2:?missing max-frames}"
            shift 2
            ;;
        --skip-build)
            SKIP_BUILD=1
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [--episode=iv|tlad|tbogt] [--max-frames N] [--skip-build] [<path-to-GTAIV-dir>]"
            exit 0
            ;;
        *)
            GAME_DIR="$1"
            shift
            ;;
    esac
done

PY_BIN="${GTA4_PYTHON:-/opt/dw8-venv/bin/python}"
if [[ ! -x "${PY_BIN}" ]]; then
    PY_BIN="$(command -v python3)"
fi
HOST_BUILD="${GTA4_HOST_BUILD_DIR:-/tmp/gta4_host_build}"
QA_DIR="${REPO_ROOT}/build/qa"
DOCS_DIR="${QA_DIR}/documents"
WRITABLE_DIR="${GTA4_BENCH_WRITABLE_DIR:-/tmp/gta4_rp6_bench_writable}"
BENCH_DIR="${QA_DIR}/benchmarks"
FRAMES_DIR="${QA_DIR}/rp6_bench_frames"
LOG_DIR="${QA_DIR}/logs"
HOST_REPORT="${QA_DIR}/rp6_official_benchmark_host_report.json"
FINAL_REPORT="${QA_DIR}/rp6_official_benchmark_report.json"
RUN_LOG="${LOG_DIR}/official_benchmark.log"

# 1. Locate RTX 4090 Dozen Vulkan ICD
DZN_ICD=""
for candidate in \
    "${GTA4_DZN_ICD:-}" \
    "/opt/gta4-dzn/share/vulkan/icd.d/dzn_icd.x86_64.json" \
    "${HOME}/.local/opt/gta4-dzn/share/vulkan/icd.d/dzn_icd.x86_64.json" \
    "/usr/share/vulkan/icd.d/dzn_icd.x86_64.json"; do
    if [[ -n "${candidate}" && -f "${candidate}" ]]; then
        DZN_ICD="${candidate}"
        break
    fi
done

if [[ -z "${DZN_ICD}" ]]; then
    echo "[ERR] Dozen dzn_icd.x86_64.json not found. Run tools/android/setup_wsl_rtx4090_vulkan.sh first." >&2
    exit 1
fi

DZN_PREFIX="$(cd "$(dirname "${DZN_ICD}")/../../.." && pwd)"
DZN_LIB_DIR="${DZN_PREFIX}/lib/x86_64-linux-gnu"
if [[ ! -d "${DZN_LIB_DIR}" ]]; then
    DZN_LIB_DIR="${DZN_PREFIX}/lib"
fi

export VK_ICD_FILENAMES="${DZN_ICD}"
export LD_LIBRARY_PATH="/usr/lib/wsl/lib:${DZN_LIB_DIR}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
export MESA_VK_VERSION_OVERRIDE="${MESA_VK_VERSION_OVERRIDE:-1.3}"
export dzn_enable_8bit_loads_stores="${dzn_enable_8bit_loads_stores:-true}"
export ALSOFT_DRIVERS="${ALSOFT_DRIVERS:-null}"
export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-warn}"
export DXVK_STATE_CACHE="${DXVK_STATE_CACHE:-1}"
export DXVK_STATE_CACHE_PATH="${DXVK_STATE_CACHE_PATH:-${HOME}/.cache/gta4_dxvk_cache}"
mkdir -p "${DXVK_STATE_CACHE_PATH}"
if [[ -z "${DXVK_CONFIG:-}" ]]; then
    export DXVK_CONFIG="dxvk.enableGraphicsPipelineLibrary = False; dxvk.numCompilerThreads = 3; dxvk.trackPipelineLifetime = True; dxvk.tearFree = False; dxvk.maxMemoryBudget = 3072; d3d9.maxAvailableMemory = 2048; d3d9.deferSurfaceCreation = True; d3d9.maxFrameLatency = 1; d3d9.numBackBuffers = 3; d3d9.presentInterval = 0; d3d9.customVendorId = 5143"
fi

echo "=== GTA IV Official Benchmark Runner (RTX 4090 Hardware Vulkan) ==="
echo "Game dir        : ${GAME_DIR}"
echo "Episode         : ${EPISODE}"
echo "VK_ICD_FILENAMES: ${VK_ICD_FILENAMES}"
echo "LD_LIBRARY_PATH : ${LD_LIBRARY_PATH}"

VK_SUMMARY="$(vulkaninfo --summary 2>&1)"
GPU_NAME="$(echo "${VK_SUMMARY}" | awk -F= '/deviceName/{gsub(/^[ \t]+/, "", $2); print $2; exit}')"
echo "Vulkan GPU0     : ${GPU_NAME:-unknown}"
if ! echo "${VK_SUMMARY}" | grep -q "NVIDIA GeForce RTX 4090"; then
    echo "[ERR] Vulkan GPU0 is not NVIDIA GeForce RTX 4090! Refusing to run benchmark on software driver." >&2
    echo "${VK_SUMMARY}" >&2
    exit 1
fi
if echo "${VK_SUMMARY}" | grep -qi "llvmpipe"; then
    echo "[ERR] Detected llvmpipe in vulkaninfo --summary!" >&2
    exit 1
fi

if [[ ! -f "${GAME_DIR}/GTAIV.exe" ]]; then
    echo "[ERR] GTAIV.exe not found in ${GAME_DIR}" >&2
    exit 1
fi

# 2. Build gta4_host (incremental)
if [[ "${SKIP_BUILD}" != "1" ]]; then
    if [[ ! -f "${HOST_BUILD}/build.ninja" ]]; then
        cmake -S "${REPO_ROOT}" -B "${HOST_BUILD}" -G Ninja \
            -DCMAKE_C_COMPILER=/usr/bin/clang \
            -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
            -DCMAKE_BUILD_TYPE=Release
    fi
    cmake --build "${HOST_BUILD}" --target gta4_host -j "$(nproc)"
fi

HOST_BIN="${HOST_BUILD}/gta4_host"
if [[ ! -x "${HOST_BIN}" ]]; then
    echo "[ERR] gta4_host binary not found at ${HOST_BIN}" >&2
    exit 1
fi

if ! "${HOST_BIN}" --help 2>&1 | grep -q -- "--benchmark"; then
    echo "[WARN] gta4_host --help does not advertise --benchmark; passing --benchmark anyway."
fi

# Ensure no leftover SIGPROF profiling env is active during clean benchmark runs
unset GTA4_PROFILE_OUT GTA4_PROFILE_MAIN_ONLY GTA4_PROFILE_RENDER_ONLY GTA4_PROFILE_MIN_FRAME GTA4_SIGPROF

# 3. Prepare clean capture directories
mkdir -p "${QA_DIR}" "${DOCS_DIR}" "${WRITABLE_DIR}" "${BENCH_DIR}" "${FRAMES_DIR}" "${LOG_DIR}"
rm -f "${FRAMES_DIR}"/*.ppm "${FRAMES_DIR}"/*.png "${HOST_REPORT}" "${FINAL_REPORT}"
rm -rf "${DOCS_DIR}/Rockstar Games/GTA IV/Benchmarks"
mkdir -p "${DOCS_DIR}/Rockstar Games/GTA IV/Benchmarks"

TMP_PPM_DIR="$(mktemp -d /tmp/gta4_bench_ppm_XXXXXX)"
trap 'rm -rf "${TMP_PPM_DIR}"' EXIT

# Capture 1920x1080 frames across the official Liberty City benchmark run + Chinese results screen
DUMP_FRAMES="${GTA4_BENCH_DUMP_FRAMES:-1800 6350 7300 8150 8850}"
DUMP_ARGS=()
for fnum in ${DUMP_FRAMES}; do
    DUMP_ARGS+=(--dump-frame "${fnum}" "${TMP_PPM_DIR}/bench_frame_${fnum}.ppm")
done

HOST_ARGS=(
    --rp6-sim
    --benchmark
    "--episode=${EPISODE}"
    --docs-dir "${DOCS_DIR}"
    --writable-dir "${WRITABLE_DIR}"
    --report-json "${HOST_REPORT}"
)
if [[ "${MAX_FRAMES}" -gt 0 ]]; then
    HOST_ARGS+=(--max-frames "${MAX_FRAMES}")
fi
HOST_ARGS+=("${DUMP_ARGS[@]}" "${GAME_DIR}")

PY_RC=1
for BENCH_ATTEMPT in 1 2; do
    rm -f "${FRAMES_DIR}"/*.ppm "${FRAMES_DIR}"/*.png "${TMP_PPM_DIR}"/*.ppm "${HOST_REPORT}"
    rm -rf "${DOCS_DIR}/Rockstar Games/GTA IV/Benchmarks"
    mkdir -p "${DOCS_DIR}/Rockstar Games/GTA IV/Benchmarks"

    echo "[bench] Launching gta4_host --rp6-sim --benchmark (attempt ${BENCH_ATTEMPT}/2)..."
    WALL_START_NS="$(date +%s%N)"
    set +e
    if [[ -n "${DISPLAY:-}" ]]; then
        "${HOST_BIN}" "${HOST_ARGS[@]}" >"${RUN_LOG}" 2>&1
        HOST_RC=$?
    else
        xvfb-run -a -s "-screen 0 1920x1080x24" "${HOST_BIN}" "${HOST_ARGS[@]}" >"${RUN_LOG}" 2>&1
        HOST_RC=$?
    fi
    set -e
    WALL_END_NS="$(date +%s%N)"
    WALL_SEC="$(awk -v s="${WALL_START_NS}" -v e="${WALL_END_NS}" 'BEGIN { printf "%.4f", (e - s) / 1e9 }')"
    echo "[bench] gta4_host exited with rc=${HOST_RC} in ${WALL_SEC}s (log: ${RUN_LOG})"

    # 4. Collect official Benchmark*.txt
    BENCH_TXT=""
    while IFS= read -r candidate; do
        BENCH_TXT="${candidate}"
    done < <(find "${DOCS_DIR}" -type f -iname "Benchmark*.txt" 2>/dev/null | sort)

    COPIED_BENCH_TXT=""
    if [[ -n "${BENCH_TXT}" && -f "${BENCH_TXT}" ]]; then
        COPIED_BENCH_TXT="${BENCH_DIR}/$(basename "${BENCH_TXT}")"
        cp -f "${BENCH_TXT}" "${COPIED_BENCH_TXT}"
        echo "[bench] Captured official benchmark file -> ${COPIED_BENCH_TXT}"
    else
        echo "[WARN] No Benchmark*.txt found under ${DOCS_DIR}" >&2
    fi

    # 5. Convert 1920x1080 PPM dumps from temp staging dir to PNG in FRAMES_DIR and build structured JSON report
    set +e
    "${PY_BIN}" - << 'PYEOF' \
    "${FINAL_REPORT}" "${HOST_REPORT}" "${COPIED_BENCH_TXT}" "${TMP_PPM_DIR}" "${FRAMES_DIR}" \
    "${GPU_NAME}" "${VK_ICD_FILENAMES}" "${LD_LIBRARY_PATH}" "${EPISODE}" "${WALL_SEC}" "${HOST_RC}" "${BENCH_ATTEMPT}"
import json
import re
import sys
import time
from pathlib import Path

from PIL import Image

(
    final_report_path,
    host_report_path,
    bench_txt_path,
    ppm_dir_str,
    frames_dir_str,
    gpu_name,
    vk_icd,
    ld_path,
    episode,
    wall_sec_str,
    host_rc_str,
    attempt_str,
) = sys.argv[1:13]
bench_attempt = int(attempt_str)

wall_sec = float(wall_sec_str)
host_rc = int(host_rc_str)
ppm_dir = Path(ppm_dir_str)
frames_dir = Path(frames_dir_str)

screenshots = []
for ppm in sorted(ppm_dir.glob("*.ppm")):
    if ppm.stat().st_size <= 0:
        ppm.unlink(missing_ok=True)
        continue
    png = frames_dir / f"{ppm.stem}.png"
    with Image.open(ppm) as im:
        im.save(png, format="PNG")
        w, h = im.size
    ppm.unlink(missing_ok=True)
    screenshots.append({
        "path": str(png),
        "width": w,
        "height": h,
    })

host_data = {}
hp = Path(host_report_path)
if hp.is_file():
    host_data = json.loads(hp.read_text(encoding="utf-8"))

d3d9 = host_data.get("d3d9", {})
mem = host_data.get("memory", {})
frames = int(d3d9.get("frames", 0) or 0)
total_draws = int(d3d9.get("total_draws", 0) or 0)
draws_per_frame = round(total_draws / frames, 2) if frames > 0 else 0.0
wall_clock_fps = round(frames / wall_sec, 2) if (frames > 0 and wall_sec > 0.0) else 0.0

# Support whichever exact CPU frame-time field names host_pc/main.c emits
avg_cpu_ms = (
    d3d9.get("avg_cpu_ms")
    if d3d9.get("avg_cpu_ms") is not None
    else d3d9.get("avg_cpu_frame_ms")
)
p95_cpu_ms = (
    d3d9.get("p95_cpu_ms")
    if d3d9.get("p95_cpu_ms") is not None
    else d3d9.get("p95_cpu_frame_ms")
)
p99_cpu_ms = (
    d3d9.get("p99_cpu_ms")
    if d3d9.get("p99_cpu_ms") is not None
    else d3d9.get("p99_cpu_frame_ms")
)
bench_avg_cpu_ms = d3d9.get("bench_avg_cpu_frame_ms")
bench_p95_cpu_ms = d3d9.get("bench_p95_cpu_frame_ms")
bench_p99_cpu_ms = d3d9.get("bench_p99_cpu_frame_ms")
bench_1pct_low_cpu_ms = d3d9.get("bench_1pct_low_cpu_ms")
rolling_1s_min_fps = d3d9.get("rolling_1s_min_fps")
state_hit_pct = d3d9.get("state_hit_pct")
const_writes = d3d9.get("const_writes") or 0
const_skipped = d3d9.get("const_skipped") or 0
const_skip_pct = round(100.0 * float(const_skipped) / float(const_writes), 2) if const_writes else 0.0
rp6_modeled_board_watts = d3d9.get("rp6_modeled_board_watts")
rp6_sweetspot_est_fps = d3d9.get("rp6_sweetspot_est_fps")
bench_frames = d3d9.get("bench_cpu_frame_samples")
bench_window_fps = d3d9.get("bench_avg_fps")

official = {
    "found": False,
    "file": bench_txt_path or None,
    "average_fps": None,
    "duration_sec": None,
    "cpu_usage_pct": None,
    "system_memory_usage_pct": None,
    "video_memory_usage_pct": None,
    "raw_text": None,
}

if bench_txt_path and Path(bench_txt_path).is_file():
    raw = Path(bench_txt_path).read_text(encoding="utf-8", errors="replace")
    official["found"] = True
    official["raw_text"] = raw

    def grab(pattern: str):
        m = re.search(pattern, raw, re.IGNORECASE)
        return float(m.group(1)) if m else None

    official["average_fps"] = grab(r"Average\s+FPS\s*:\s*([0-9]+(?:\.[0-9]+)?)")
    official["duration_sec"] = grab(r"Duration\s*:\s*([0-9]+(?:\.[0-9]+)?)")
    official["cpu_usage_pct"] = grab(r"CPU\s+Usage\s*:\s*([0-9]+(?:\.[0-9]+)?)")
    official["system_memory_usage_pct"] = grab(r"System\s+memory\s+usage\s*:\s*([0-9]+(?:\.[0-9]+)?)")
    official["video_memory_usage_pct"] = grab(r"Video\s+memory\s+usage\s*:\s*([0-9]+(?:\.[0-9]+)?)")

official_avg_fps = official["average_fps"]
min_floor_fps = 75.0
min_rolling_1s_fps = 60.0
max_bench_cpu_ms = 10.0
max_modeled_watts = 5.0
min_const_skip_pct = 40.0
rp6_budget_ms = 16.67

passed = (
    host_rc == 0
    and official["found"]
    and official_avg_fps is not None
    and official_avg_fps >= min_floor_fps
    and rolling_1s_min_fps is not None
    and float(rolling_1s_min_fps) >= min_rolling_1s_fps
    and bench_avg_cpu_ms is not None
    and float(bench_avg_cpu_ms) <= max_bench_cpu_ms
    and rp6_modeled_board_watts is not None
    and float(rp6_modeled_board_watts) < max_modeled_watts
    and const_skip_pct is not None
    and float(const_skip_pct) >= min_const_skip_pct
)

report = {
    "schema_version": "1.0",
    "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "gpu_device": gpu_name,
    "vk_icd_filenames": vk_icd,
    "ld_library_path": ld_path,
    "episode": episode,
    "resolution": "1920x1080",
    "host_exit_code": host_rc,
    "official_benchmark": official,
    "telemetry": {
        "official_avg_fps": official_avg_fps,
        "host_wall_clock_fps": wall_clock_fps,
        "d3d9_avg_fps": d3d9.get("avg_fps"),
        "d3d9_avg_frame_ms": d3d9.get("avg_frame_ms"),
        "avg_cpu_ms": avg_cpu_ms,
        "p95_cpu_ms": p95_cpu_ms,
        "p99_cpu_ms": p99_cpu_ms,
        "bench_avg_cpu_ms": bench_avg_cpu_ms,
        "bench_p95_cpu_ms": bench_p95_cpu_ms,
        "bench_p99_cpu_ms": bench_p99_cpu_ms,
        "bench_1pct_low_cpu_ms": bench_1pct_low_cpu_ms,
        "rolling_1s_min_fps": rolling_1s_min_fps,
        "state_hit_pct": state_hit_pct,
        "const_skip_pct": const_skip_pct,
        "rp6_modeled_board_watts": rp6_modeled_board_watts,
        "rp6_sweetspot_est_fps": rp6_sweetspot_est_fps,
        "bench_frames": bench_frames,
        "bench_window_fps": bench_window_fps,
        "rp6_60fps_budget_ms": rp6_budget_ms,
        "cpu_within_rp6_budget": (
            (float(bench_avg_cpu_ms) <= rp6_budget_ms)
            if bench_avg_cpu_ms is not None
            else ((float(avg_cpu_ms) <= rp6_budget_ms) if avg_cpu_ms is not None else None)
        ),
        "frames": frames,
        "wall_clock_sec": round(wall_sec, 4),
        "total_draws": total_draws,
        "draw_calls_per_frame": draws_per_frame,
        "peak_frame_draws": d3d9.get("peak_frame_draws"),
        "heap_committed_bytes": mem.get("heap_committed_bytes"),
        "heap_free_bytes": mem.get("heap_free_bytes"),
        "stream_committed_bytes": mem.get("stream_committed_bytes"),
        "stream_alloc_bytes": mem.get("stream_alloc_bytes"),
        "stream_peak_bytes": mem.get("stream_peak_bytes"),
        "vram_textures": d3d9.get("textures"),
        "vram_render_targets": d3d9.get("render_targets"),
    },
    "screenshots": screenshots,
    "gate": {
        "min_official_avg_fps": min_floor_fps,
        "min_rolling_1s_min_fps": min_rolling_1s_fps,
        "max_bench_avg_cpu_ms": max_bench_cpu_ms,
        "max_rp6_modeled_board_watts": max_modeled_watts,
        "min_const_skip_pct": min_const_skip_pct,
        "target_fps_range": [60.0, 120.0],
        "official_avg_fps": official_avg_fps,
        "rolling_1s_min_fps": rolling_1s_min_fps,
        "bench_avg_cpu_ms": bench_avg_cpu_ms,
        "rp6_modeled_board_watts": rp6_modeled_board_watts,
        "state_hit_pct": state_hit_pct,
        "const_skip_pct": const_skip_pct,
        "passed": passed,
    },
}

out_p = Path(final_report_path)
out_p.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print(f"[bench] Wrote {out_p}")
print(f"[bench] GPU={gpu_name} official_avg_fps={official_avg_fps} rolling_1s_min_fps={rolling_1s_min_fps} "
      f"bench_cpu_ms={bench_avg_cpu_ms} (p99={bench_p99_cpu_ms}) const_skip_pct={const_skip_pct}% state_hit_pct={state_hit_pct}% "
      f"watts={rp6_modeled_board_watts}W draws/frame={draws_per_frame} screenshots={len(screenshots)} gate_passed={passed}")
if passed:
    sys.exit(0)
if (
    bench_attempt == 1
    and host_rc == 0
    and official_avg_fps is not None
    and float(official_avg_fps) >= 65.0
    and rolling_1s_min_fps is not None
    and float(rolling_1s_min_fps) < 60.0
):
    sys.exit(2)
sys.exit(1)
PYEOF
    PY_RC=$?
    set -e
    if [[ "${PY_RC}" -eq 0 ]]; then
        break
    elif [[ "${PY_RC}" -eq 2 && "${BENCH_ATTEMPT}" -eq 1 ]]; then
        echo "[bench] Cold shader cache detected (rolling_1s_min_fps < 60.0 with official_avg_fps >= 65.0); running warm-cache retry..."
        continue
    else
        break
    fi
done

if [[ "${PY_RC}" -ne 0 ]]; then
    echo "[ERR] Official benchmark gate FAILED (see ${FINAL_REPORT} and ${RUN_LOG})" >&2
    exit "${PY_RC}"
fi

echo "[OK] Official benchmark gate PASSED -> ${FINAL_REPORT}"
