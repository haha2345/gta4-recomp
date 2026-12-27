#!/usr/bin/env bash
# tools/lift/build_lifted.sh
#
# Full GTAIV.exe (.text RVA 0x00001000..0x00A72EFA) static lift + dual-arch
# parallel Clang compilation into:
#   - build/lifted/libgta4_lifted_x64.a          (host x86_64)
#   - build/android_arm64/libgta4_lifted_arm64.a (arm64-v8a android-35 ARMv9.2-A +nosve cortex-x4 ThinLTO + NDK llvm-ar)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../android/_env.sh
source "$REPO_ROOT/tools/android/_env.sh"

PYTHON_BIN="${GTA4_PYTHON:-python3}"
GAME_DIR="${GTA4_GAME_DIR:-$REPO_ROOT/../Grand Theft Auto IV-TCE}"
PE_PATH="${GTA4_PE_PATH:-$GAME_DIR/GTAIV.exe}"
FUNCS_TXT="$REPO_ROOT/analysis/GTAIV_funcs.txt"
CFG_JSON="$REPO_ROOT/analysis/GTAIV_cfg.json"
RTTI_JSON="$REPO_ROOT/analysis/rtti_seeds.json"
CHUNKS_DIR="$REPO_ROOT/generated/chunks"

X64_CLANG="${GTA4_X64_CLANG:-clang}"
if command -v llvm-ar-18 >/dev/null 2>&1; then
    X64_AR="${GTA4_X64_AR:-llvm-ar-18}"
    X64_LTO_FLAG="-flto=thin"
elif command -v llvm-ar >/dev/null 2>&1; then
    X64_AR="${GTA4_X64_AR:-llvm-ar}"
    X64_LTO_FLAG="-flto=thin"
else
    X64_AR="${GTA4_X64_AR:-ar}"
    X64_LTO_FLAG=""
fi
X64_OBJ_DIR="/tmp/gta4_lift_obj_x64"
X64_BUILD_DIR="$REPO_ROOT/build/lifted"
X64_ARCHIVE="$X64_BUILD_DIR/libgta4_lifted_x64.a"

NDK_BIN="$NDK_TOOLCHAIN_BIN"
ARM64_CLANG="${GTA4_ARM64_CLANG:-$NDK_BIN/aarch64-linux-android35-clang}"
ARM64_AR="${GTA4_ARM64_AR:-$NDK_BIN/llvm-ar}"
ARM64_OBJ_DIR="/tmp/gta4_lift_obj_arm64"
ARM64_BUILD_DIR="$REPO_ROOT/build/android_arm64"
ARM64_ARCHIVE="$ARM64_BUILD_DIR/libgta4_lifted_arm64.a"

NUM_CHUNKS="${GTA4_NUM_CHUNKS:-256}"
JOBS="${GTA4_JOBS}"
SKIP_RELIFT="${GTA4_SKIP_RELIFT:-0}"
BUILD_TARGET="${GTA4_ARCH:-both}"

for arg in "$@"; do
    case "$arg" in
        --skip-relift) SKIP_RELIFT=1 ;;
        --x64-only)    BUILD_TARGET=x64 ;;
        --arm64-only)  BUILD_TARGET=arm64 ;;
        *) echo "Unknown arg: $arg" >&2; exit 2 ;;
    esac
done

if [[ "$SKIP_RELIFT" == "1" ]] && [[ -f "$CHUNKS_DIR/gta4_lifted_table.c" ]]; then
    echo "[1/5] GTA4_SKIP_RELIFT=1: reusing existing C chunks in $CHUNKS_DIR..."
else
    echo "[1/5] Exporting CFG/RTTI if missing and lifting GTAIV.exe into $NUM_CHUNKS weighted C chunks..."
    if [[ ! -f "$CFG_JSON" || ! -f "$FUNCS_TXT" ]]; then
        "$PYTHON_BIN" "$SCRIPT_DIR/export_gta4_cfg.py" --pe "$PE_PATH" --out-dir "$REPO_ROOT/analysis"
    fi
    "$PYTHON_BIN" "$SCRIPT_DIR/gta4_lift.py" \
        --pe "$PE_PATH" \
        --funcs "$FUNCS_TXT" \
        --cfg "$CFG_JSON" \
        --rtti-seeds "$RTTI_JSON" \
        --out-dir "$CHUNKS_DIR" \
        --num-chunks "$NUM_CHUNKS"
fi

echo "[2/5] Verifying RECOMP_TODO count across generated/chunks/..."
TODO_COUNT="$((grep -c "RECOMP_TODO(" "$CHUNKS_DIR"/gta4_chunk_*.c || true) | awk -F: '{s+=$2} END{print s+0}')"
echo "      RECOMP_TODO total: $TODO_COUNT"
if [[ "$TODO_COUNT" -ne 0 ]]; then
    echo "[FAIL] Expected 0 RECOMP_TODOs, found $TODO_COUNT!" >&2
    exit 1
fi

compile_and_archive() {
    local label="$1"
    local clang_bin="$2"
    local ar_bin="$3"
    local obj_dir="$4"
    local out_dir="$5"
    local archive_path="$6"
    local extra_flags="$7"

    mkdir -p "$obj_dir" "$out_dir"

    # Remove stale .o/.hash whose .c no longer exists
    local stale_removed=0
    local obj_f base
    for obj_f in "$obj_dir"/*.o; do
        [[ -e "$obj_f" ]] || continue
        base="$(basename "$obj_f" .o)"
        if [[ ! -f "$CHUNKS_DIR/$base.c" ]]; then
            rm -f "$obj_f" "$obj_dir/$base.hash"
            stale_removed=1
        fi
    done

    local decls_prefix_hash
    decls_prefix_hash="$(grep -v '^extern void L_' "$CHUNKS_DIR/gta4_lifted_decls.h" | shasum -a 256 | awk '{print $1}')"
    local global_hash
    global_hash="$( {
        printf '%s\n%s\n%s\n' "$clang_bin" "$extra_flags" "$decls_prefix_hash"
        cat "$REPO_ROOT/runtime/core/cpu.h" "$REPO_ROOT/runtime/core/cpu_fpu_ext.h"
    } | shasum -a 256 | awk '{print $1}' )"

    echo "[$label] Incremental compile ($JOBS jobs, cache=$obj_dir)..."

    export GTA4_C_BIN="$clang_bin"
    export GTA4_I_DIR="$REPO_ROOT/runtime/core"
    export GTA4_C_INC="$CHUNKS_DIR"
    export GTA4_O_DIR="$obj_dir"
    export GTA4_FLAGS="$extra_flags"
    export GTA4_GLOBAL_HASH="$global_hash"

    local recompiled_log="$obj_dir/.recompiled_list"
    : > "$recompiled_log"
    export GTA4_RECOMPILED_LOG="$recompiled_log"

    find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' -print0 | sort -z | \
        xargs -0 -P "$JOBS" -I {} bash -c '
            src="$1"
            base="$(basename "$src" .c)"
            obj="$GTA4_O_DIR/$base.o"
            hfile="$GTA4_O_DIR/$base.hash"
            cur_hash="$( { printf "%s\n" "$GTA4_GLOBAL_HASH"; cat "$src"; } | shasum -a 256 | awk "{print \$1}" )"
            if [[ -f "$obj" && -f "$hfile" ]] && [[ "$(< "$hfile")" == "$cur_hash" ]]; then
                exit 0
            fi
            "$GTA4_C_BIN" $GTA4_FLAGS \
                -I"$GTA4_I_DIR" -I"$GTA4_C_INC" \
                -Wno-unused-label \
                -Wno-unused-variable \
                -Wno-parentheses-equality \
                -c "$src" -o "$obj.tmp"
            mv -f "$obj.tmp" "$obj"
            printf "%s\n" "$cur_hash" > "$hfile"
            printf "%s\n" "$base" >> "$GTA4_RECOMPILED_LOG"
        ' _ {}

    local obj_count recompiled_count
    obj_count="$(find "$obj_dir" -maxdepth 1 -name '*.o' | wc -l | tr -d ' ')"
    recompiled_count="$(wc -l < "$recompiled_log" | tr -d ' ')"
    echo "      Compiled $recompiled_count/$obj_count objects ($((obj_count - recompiled_count)) cached)."

    if [[ "$recompiled_count" -eq 0 && "$stale_removed" -eq 0 && -f "$archive_path" ]]; then
        local sz
        sz="$(gta4_stat_bytes "$archive_path")"
        echo "[OK] Cached $archive_path ($sz bytes, $obj_count objects)"
        return 0
    fi

    echo "[$label] Archiving into $archive_path via $ar_bin..."
    rm -f "$archive_path"
    find "$obj_dir" -maxdepth 1 -name '*.o' | sort | xargs "$ar_bin" rcs "$archive_path"

    local sz
    sz="$(gta4_stat_bytes "$archive_path")"
    echo "[OK] Built $archive_path ($sz bytes, $obj_count objects)"
}

if [[ "$BUILD_TARGET" == "both" || "$BUILD_TARGET" == "x64" ]]; then
    compile_and_archive "3/5 x86_64" \
        "$X64_CLANG" "$X64_AR" "$X64_OBJ_DIR" "$X64_BUILD_DIR" "$X64_ARCHIVE" \
        "-O3 -std=c11 -march=x86-64-v3 -fomit-frame-pointer -fno-math-errno -fno-trapping-math -fPIC -ffunction-sections -fdata-sections -fstrict-aliasing ${X64_LTO_FLAG}"
fi

if [[ "$BUILD_TARGET" == "both" || "$BUILD_TARGET" == "arm64" ]]; then
    compile_and_archive "4/5 arm64-v8a" \
        "$ARM64_CLANG" "$ARM64_AR" "$ARM64_OBJ_DIR" "$ARM64_BUILD_DIR" "$ARM64_ARCHIVE" \
        "-O3 -std=c11 -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -fomit-frame-pointer -ffixed-x28 -DGTA4_LIFTED_FIXED_X28=1 -fno-math-errno -fno-trapping-math -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -flto=thin -fstrict-aliasing"
fi

echo "[5/5] Dual-arch lifted build complete (RECOMP_TODO=$TODO_COUNT)."
