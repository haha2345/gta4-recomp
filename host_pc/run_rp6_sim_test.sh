#!/usr/bin/env bash
# host_pc/run_rp6_sim_test.sh
#
# Reproducible Local RP6 Handheld Simulation (1920x1080@60Hz, FW: Retro, 1.25x HUD,
# dxvk-native + Lavapipe Vulkan + OpenAL Soft + SDL2) live boot & 3D gameplay bring-up
# test driving GTAIV.exe v1.2.0.59 from CRT -> Episode Selector -> Main Menu ->
# Loading Screen -> Live 3D Liberty City (cutscene + gameplay) and verifying clean exit,
# non-black 1920x1080 PNG screenshots, and RP6 telemetry report.
#
# Usage:
#   ./host_pc/run_rp6_sim_test.sh [output_png_dir] [report_json] [gta4_game_dir]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
if [ -n "${1:-}" ] && [ -f "${1}/GTAIV.exe" ]; then
    GAME_DIR="${1}"
    OUT_DIR="${2:-${REPO_ROOT}/build/qa/rp6_sim_frames}"
    REPORT_JSON="${3:-${REPO_ROOT}/build/qa/rp6_sim_gameplay_report.json}"
else
    OUT_DIR="${1:-${REPO_ROOT}/build/qa/rp6_sim_frames}"
    REPORT_JSON="${2:-${REPO_ROOT}/build/qa/rp6_sim_gameplay_report.json}"
    GAME_DIR="${3:-/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE}"
fi

HOST_BIN="${GTA4_HOST_BIN:-}"
if [ -z "${HOST_BIN}" ]; then
    if [ -x "/tmp/gta4_host_build/gta4_host" ]; then
        cmake --build "/tmp/gta4_host_build" -j "$(nproc)" --target gta4_host
        HOST_BIN="/tmp/gta4_host_build/gta4_host"
    elif [ -x "${HOME}/gta4_host_build/gta4_host" ]; then
        cmake --build "${HOME}/gta4_host_build" -j "$(nproc)" --target gta4_host
        HOST_BIN="${HOME}/gta4_host_build/gta4_host"
    else
        cmake -S "${REPO_ROOT}" -B "${HOME}/gta4_host_build" -G Ninja \
            -DCMAKE_C_COMPILER=/usr/bin/clang \
            -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
            -DCMAKE_BUILD_TYPE=Release
        cmake --build "${HOME}/gta4_host_build" -j "$(nproc)" --target gta4_host
        HOST_BIN="${HOME}/gta4_host_build/gta4_host"
    fi
fi

mkdir -p "${OUT_DIR}" "$(dirname "${REPORT_JSON}")"
TMP_DIR="$(mktemp -d /tmp/gta4_rp6_sim_ppm.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

# Scripted RP6 Handheld Retro controller timeline (1920x1080@60Hz):
# Format: <frame>:<ACTION>[:<duration_frames>]
#   f1550 : PAD_START (Episode Selector -> GTA IV Main Menu)
#   f1850 : PAD_A     (Main Menu -> Start)
#   f2100/2350/2550 : PAD_B (Dismiss Sign-In prompt offline)
#   f2800..5000     : PAD_A + LY (Confirm New Game / advance prompts)
#   f5620/5660      : PAD_A:10 (Skip opening cutscene into Liberty City gameplay)
#   f5780..6210     : PAD_RT / LX (Accelerate and steer cleanly along dock road, no roof tilt)
INPUT_SCRIPT="1550:PAD_START:10,1850:PAD_A:10,2100:PAD_B:10,2350:PAD_B:10,2550:PAD_B:10,2800:PAD_A:10,3200:PAD_A:10,3600:PAD_A:10,4000:PAD_A:10,4400:LY=1.0:40,4700:PAD_A:10,5000:LY=1.0:40,5620:PAD_A:10,5660:PAD_A:10,5780:PAD_RT:260,5780:LX=0.75:160,6050:PAD_RT:160,6050:LX=-0.25:80"

if [ -z "${VK_ICD_FILENAMES:-}" ]; then
    for _dzn_candidate in \
        "${GTA4_DZN_ICD:-}" \
        "/opt/gta4-dzn/share/vulkan/icd.d/dzn_icd.x86_64.json" \
        "${HOME}/.local/opt/gta4-dzn/share/vulkan/icd.d/dzn_icd.x86_64.json" \
        "/usr/share/vulkan/icd.d/dzn_icd.x86_64.json"; do
        if [ -n "${_dzn_candidate}" ] && [ -f "${_dzn_candidate}" ]; then
            _dzn_prefix="$(cd "$(dirname "${_dzn_candidate}")/../../.." && pwd)"
            _dzn_lib="${_dzn_prefix}/lib/x86_64-linux-gnu"
            [ -d "${_dzn_lib}" ] || _dzn_lib="${_dzn_prefix}/lib"
            export VK_ICD_FILENAMES="${_dzn_candidate}"
            export LD_LIBRARY_PATH="/usr/lib/wsl/lib:${_dzn_lib}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
            export MESA_VK_VERSION_OVERRIDE="${MESA_VK_VERSION_OVERRIDE:-1.3}"
            export dzn_enable_8bit_loads_stores="${dzn_enable_8bit_loads_stores:-true}"
            export DXVK_STATE_CACHE="${DXVK_STATE_CACHE:-1}"
            export DXVK_STATE_CACHE_PATH="${DXVK_STATE_CACHE_PATH:-${HOME}/.cache/gta4_dxvk_cache}"
            mkdir -p "${DXVK_STATE_CACHE_PATH}"
            if [ -z "${DXVK_CONFIG:-}" ]; then
                export DXVK_CONFIG="dxvk.enableGraphicsPipelineLibrary = False; dxvk.numCompilerThreads = 3; dxvk.trackPipelineLifetime = True; dxvk.maxMemoryBudget = 3072; d3d9.maxAvailableMemory = 2048; d3d9.deferSurfaceCreation = True; d3d9.maxFrameLatency = 1; d3d9.numBackBuffers = 3; d3d9.customVendorId = 5143"
            fi
            break
        fi
    done
fi

echo "[rp6-sim-test] Running gta4_host --rp6-sim (6250 frames) against ${GAME_DIR} (ICD=${VK_ICD_FILENAMES:-lvp})..."
VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json}" \
ALSOFT_DRIVERS="${ALSOFT_DRIVERS:-null}" \
timeout -k 5 600 xvfb-run -a "${HOST_BIN}" \
    --rp6-sim \
    --max-frames 6250 \
    --input-script "${INPUT_SCRIPT}" \
    --dump-frame 1500 "${TMP_DIR}/rp6_sim_01_episode_select.ppm" \
    --dump-frame 1800 "${TMP_DIR}/rp6_sim_02_main_menu.ppm" \
    --dump-frame 3400 "${TMP_DIR}/rp6_sim_03_loading_screen.ppm" \
    --dump-frame 5820 "${TMP_DIR}/rp6_sim_04_liberty_city_3d.ppm" \
    --dump-frame 6150 "${TMP_DIR}/rp6_sim_05_gameplay_world.ppm" \
    --dump-frame 6220 "${TMP_DIR}/rp6_sim_06_gameplay_action.ppm" \
    --report-json "${REPORT_JSON}" \
    "${GAME_DIR}"

echo "[rp6-sim-test] Converting captured 1920x1080 PPM frames to PNGs in ${OUT_DIR}..."
python3 - "${TMP_DIR}" "${OUT_DIR}" "${REPORT_JSON}" <<'PY'
import json
import os
import struct
import sys
import zlib

src_dir, dst_dir, report_path = sys.argv[1], sys.argv[2], sys.argv[3]
names = [
    "rp6_sim_01_episode_select",
    "rp6_sim_02_main_menu",
    "rp6_sim_03_loading_screen",
    "rp6_sim_04_liberty_city_3d",
    "rp6_sim_05_gameplay_world",
    "rp6_sim_06_gameplay_action",
]

def ppm_to_png(src, dst):
    with open(src, "rb") as f:
        magic = f.readline().strip()
        assert magic == b"P6", f"unexpected PPM magic: {magic}"
        line = f.readline().strip()
        while line.startswith(b"#"):
            line = f.readline().strip()
        w, h = map(int, line.split())
        int(f.readline().strip())
        data = f.read(w * h * 3)
    non_black = sum(1 for i in range(0, len(data), 3) if data[i] or data[i + 1] or data[i + 2])
    pct = 100.0 * non_black / (w * h)
    assert pct > 5.0, f"{src} appears mostly black ({pct:.2f}% non-black)"
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(data[y * stride:(y + 1) * stride])
    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(dst, "wb") as f:
        f.write(png)
    print(f"[rp6-sim-test] Saved {dst} ({w}x{h}, {pct:.2f}% non-black)")

for name in names:
    ppm_to_png(os.path.join(src_dir, f"{name}.ppm"), os.path.join(dst_dir, f"{name}.png"))

with open(report_path, "r", encoding="utf-8") as f:
    report = json.load(f)
assert report["rp6_sim"] is True
assert report["d3d9"]["frames"] == 6250
assert report["d3d9"]["total_draws"] > 100000
print(f"[rp6-sim-test] Verified report JSON: {report_path} (frames={report['d3d9']['frames']}, total_draws={report['d3d9']['total_draws']}, avg_fps={report['d3d9']['avg_fps']})")
PY

echo "[rp6-sim-test] Done!"
