#!/usr/bin/env bash
# tools/macos/pgo_train.sh
#
# Runs non-intrusive LLVM IR PGO training workloads against the instrumented
# /tmp/gta4_mac_host_pgo_gen/gta4_host binary (strictly ALSOFT_DRIVERS=null and
# --test-window) and merges all .profraw dumps into build/pgo/gta4_m4.profdata.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

DEFAULT_GAME_DIR="$(cd "$REPO_ROOT/.." && pwd)/Grand Theft Auto IV-TCE"
GAME_DIR="${1:-${GTA4_GAME_DIR:-$DEFAULT_GAME_DIR}}"
HOST_BIN="${GTA4_PGO_HOST_BIN:-/tmp/gta4_mac_host_pgo_gen/gta4_host}"
RAW_DIR="${GTA4_PGO_PROFILE_DIR:-/tmp/gta4_pgo_raw}"
TRAIN_TMP="${GTA4_PGO_TRAIN_TMP:-/tmp/gta4_pgo_train}"
OUT_PROFDATA="${GTA4_PGO_PROFDATA:-$REPO_ROOT/build/pgo/gta4_m4.profdata}"

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "[ERR] pgo_train.sh must be run on macOS (Darwin)." >&2
    exit 1
fi

if [[ ! -x "$HOST_BIN" ]]; then
    echo "[ERR] Instrumented host binary not found/executable: $HOST_BIN" >&2
    echo "      Run ./tools/macos/build_macos.sh --pgo-gen first." >&2
    exit 1
fi

if [[ ! -f "$GAME_DIR/GTAIV.exe" ]]; then
    echo "[ERR] GTAIV.exe not found in game dir: $GAME_DIR" >&2
    exit 1
fi

rm -rf "$RAW_DIR" "$TRAIN_TMP"
mkdir -p "$RAW_DIR" "$TRAIN_TMP/writable" "$TRAIN_TMP/docs" "$(dirname "$OUT_PROFDATA")"

echo "=== [1/3] PGO Training Workload 1: Algonquin --benchmark (--max-frames 8000) ==="
LLVM_PROFILE_FILE="$RAW_DIR/gta4_%m_%p.profraw" \
ALSOFT_DRIVERS=null \
GTA4_TEST_WINDOW=1 \
"$HOST_BIN" \
    --backend=metal \
    --upscaler=metalfx \
    --hud-native-res=1 \
    --drs=auto \
    --async-encode=on \
    --async-pso=on \
    --benchmark \
    --test-window \
    --max-frames 8000 \
    --writable-dir "$TRAIN_TMP/writable" \
    --docs-dir "$TRAIN_TMP/docs" \
    "$GAME_DIR"

echo "=== [2/3] PGO Training Workload 2: Live 3D Gameplay (--max-frames 5700) ==="
INPUT_SCRIPT="1550:PAD_START:10,1850:PAD_A:10,2100:PAD_B:10,2350:PAD_B:10,2550:PAD_B:10,2800:PAD_A:10,3200:PAD_A:10,3600:PAD_A:10,4000:PAD_A:10,4400:LY=1.0:40,4700:PAD_A:10,5000:LY=1.0:40,5620:PAD_A:10"

LLVM_PROFILE_FILE="$RAW_DIR/gta4_%m_%p.profraw" \
ALSOFT_DRIVERS=null \
GTA4_TEST_WINDOW=1 \
"$HOST_BIN" \
    --backend=metal \
    --upscaler=metalfx \
    --hud-native-res=1 \
    --drs=auto \
    --async-encode=on \
    --async-pso=on \
    --test-window \
    --max-frames 5700 \
    --input-script "$INPUT_SCRIPT" \
    --writable-dir "$TRAIN_TMP/writable" \
    --docs-dir "$TRAIN_TMP/docs" \
    "$GAME_DIR"

shopt -s nullglob
PROFRAW_FILES=("$RAW_DIR"/*.profraw)
shopt -u nullglob

if [[ "${#PROFRAW_FILES[@]}" -eq 0 ]]; then
    echo "[ERR] No .profraw files generated in $RAW_DIR" >&2
    exit 1
fi

NONZERO_RAW=()
for f in "${PROFRAW_FILES[@]}"; do
    sz="$(stat -f '%z' "$f")"
    echo "      profraw: $f ($sz bytes)"
    if [[ "$sz" -gt 0 ]]; then
        NONZERO_RAW+=("$f")
    fi
done

if [[ "${#NONZERO_RAW[@]}" -eq 0 ]]; then
    echo "[ERR] All .profraw files in $RAW_DIR are 0 bytes!" >&2
    exit 1
fi

echo "=== [3/3] Merging ${#NONZERO_RAW[@]} .profraw files -> $OUT_PROFDATA ==="
xcrun llvm-profdata merge -output="$OUT_PROFDATA" "${NONZERO_RAW[@]}"

PROFDATA_SZ="$(stat -f '%z' "$OUT_PROFDATA")"
if [[ "$PROFDATA_SZ" -le 0 ]]; then
    echo "[ERR] Merged profdata is empty: $OUT_PROFDATA" >&2
    exit 1
fi

echo "[OK] Merged $OUT_PROFDATA ($PROFDATA_SZ bytes)"
