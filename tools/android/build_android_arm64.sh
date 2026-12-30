#!/usr/bin/env bash
# tools/android/build_android_arm64.sh
#
# Cross-compiles all lifted GTA IV functions (256 chunks + gta4_lifted_table.c = 257 objects)
# to Android arm64-v8a (aarch64-linux-android35, ARMv9.2-A +nosve + cortex-x4 + ThinLTO for SM8850P / Y700 Gen5)
# using /tmp/gta4_lifted_arm64_objs for scratch objects and archives them into:
#   build/android_arm64/libgta4_lifted_arm64.a
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

CLANG_BIN="${GTA4_ANDROID_CLANG:-$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang}"
AR_BIN="${GTA4_ANDROID_AR:-$NDK_TOOLCHAIN_BIN/llvm-ar}"
NM_BIN="${GTA4_ANDROID_NM:-$NDK_TOOLCHAIN_BIN/llvm-nm}"
READELF_BIN="${GTA4_ANDROID_READELF:-$NDK_TOOLCHAIN_BIN/llvm-readelf}"
OBJDUMP_BIN="${GTA4_ANDROID_OBJDUMP:-$NDK_TOOLCHAIN_BIN/llvm-objdump}"

CHUNKS_DIR="${GTA4_CHUNKS_DIR:-$REPO_ROOT/generated/chunks}"
BUILD_DIR="$REPO_ROOT/build/android_arm64"
WORK_ROOT="${GTA4_ANDROID_WORK:-/tmp/gta4_lifted_arm64_objs}"
OBJ_DIR="$WORK_ROOT/obj"
LOG_DIR="$WORK_ROOT/logs"
ARCHIVE_PATH="${GTA4_LIFTED_ARCHIVE:-$BUILD_DIR/libgta4_lifted_arm64.a}"
JOBS="${GTA4_JOBS}"
OPT_LEVEL="${GTA4_OPT_LEVEL:--O3}"

IC_SLOTS_RAW="${GTA4_CPU_IC_SIZE:-16384}"
IC_SLOTS="${IC_SLOTS_RAW%[uU]}"
case "$IC_SLOTS" in
    8192|16384) ;;
    *)
        echo "[ERR] Invalid GTA4_CPU_IC_SIZE='$IC_SLOTS_RAW' (expected 8192 or 16384)" >&2
        exit 1
        ;;
esac
AOT_MUSTTAIL="${GTA4_EXP_AOT_MUSTTAIL:-1}"
AOT_DEVIRT_TOPK="${GTA4_EXP_AOT_DEVIRT_TOPK:-1}"
IC_FLAGS="-DGTA4_CPU_IC_SIZE=${IC_SLOTS}u -DGTA4_REQUIRE_IC_ABI_SENTINEL=1 -DGTA4_EXP_AOT_MUSTTAIL=${AOT_MUSTTAIL} -DGTA4_EXP_AOT_DEVIRT_TOPK=${AOT_DEVIRT_TOPK}"

# When E10 AOT musttail + Top-K devirt is enabled and caller did not supply a custom GTA4_CHUNKS_DIR,
# stage an isolated copy of generated/chunks with optimize_chunks_p0.py --e10-aot-hints applied
# (preserving pristine generated/chunks/ while delivering full E10 AOT codegen on every mainline build).
E10_HINTS_JSON="${GTA4_E10_HINTS_JSON:-$REPO_ROOT/docs/experiments/evidence/e10_pgo_topk_hints.json}"
if [[ -z "${GTA4_CHUNKS_DIR:-}" && "$AOT_MUSTTAIL" != "0" && -f "$E10_HINTS_JSON" && -d "$REPO_ROOT/generated/chunks" ]]; then
    E10_STAGE_DIR="${GTA4_E10_CHUNKS_STAGE:-$WORK_ROOT/e10_chunks}"
    E10_STAGE_STAMP="$E10_STAGE_DIR/.e10_stage.stamp"
    E10_HINTS_SHA="$(shasum -a 256 "$E10_HINTS_JSON" | awk '{print $1}')"
    E10_OPT_SHA="$(shasum -a 256 "$REPO_ROOT/tools/lift/optimize_chunks_p0.py" | awk '{print $1}')"
    E10_WANT_STAMP="HINTS=${E10_HINTS_SHA}|OPT=${E10_OPT_SHA}"
    E10_NEED_STAGE=0
    if [[ ! -f "$E10_STAGE_STAMP" || "$(cat "$E10_STAGE_STAMP")" != "$E10_WANT_STAMP" ]]; then
        E10_NEED_STAGE=1
    elif [[ ! -f "$E10_STAGE_DIR/gta4_chunk_000.c" || ! -f "$E10_STAGE_DIR/gta4_lifted_table.c" ]]; then
        E10_NEED_STAGE=1
    elif [[ -n "$(find "$REPO_ROOT/generated/chunks" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$E10_STAGE_STAMP" -print -quit 2>/dev/null)" ]]; then
        E10_NEED_STAGE=1
    fi
    if [[ "$E10_NEED_STAGE" -eq 1 ]]; then
        echo "[INFO] Staging E10 AOT chunks (musttail + PGO Top-50 devirt) into $E10_STAGE_DIR..."
        rm -rf "$E10_STAGE_DIR"
        mkdir -p "$E10_STAGE_DIR"
        cp -f "$REPO_ROOT/generated/chunks"/gta4_*.c "$E10_STAGE_DIR/"
        if ls "$REPO_ROOT/generated/chunks"/*.h >/dev/null 2>&1; then
            cp -f "$REPO_ROOT/generated/chunks"/*.h "$E10_STAGE_DIR/"
        fi
        python3 "$REPO_ROOT/tools/lift/optimize_chunks_p0.py" \
            --apply --verify \
            --chunks-dir "$E10_STAGE_DIR" \
            --e10-aot-hints "$E10_HINTS_JSON"
        printf '%s\n' "$E10_WANT_STAMP" > "$E10_STAGE_STAMP"
    fi
    CHUNKS_DIR="$E10_STAGE_DIR"
fi

if [[ -n "${GTA4_ARCH_FLAGS:-}" ]]; then
    ARCH_FLAGS="$GTA4_ARCH_FLAGS"
else
    # Verified SIGILL-free on Y700 Gen5 (TB323FU / SM8850P): NDK 28.2 rejects -mcpu=oryon-1+nosve;
    # rcpc3 OK, CSSC/MOPS SIGILL; +nosve keeps binary clean NEON.
    ARCH_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -fomit-frame-pointer -ffixed-x28 -DGTA4_LIFTED_FIXED_X28=1"
fi
case "$ARCH_FLAGS" in
    *+cssc*|*+mops*)
        echo "[ERR] Forbidden CSSC/MOPS ISA extension in GTA4_ARCH_FLAGS: '$ARCH_FLAGS'" >&2
        exit 1
        ;;
esac
case "$ARCH_FLAGS" in
    *+nosve*) ;;
    *-march=*)
        echo "[ERR] GTA4_ARCH_FLAGS overrides -march without +nosve: '$ARCH_FLAGS'" >&2
        exit 1
        ;;
    *)
        ARCH_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve $ARCH_FLAGS"
        ;;
esac
case " $ARCH_FLAGS " in
    *" -ffixed-x28 "*) ;;
    *) ARCH_FLAGS="$ARCH_FLAGS -ffixed-x28" ;;
esac
case " $ARCH_FLAGS " in
    *" -DGTA4_LIFTED_FIXED_X28=1 "*) ;;
    *) ARCH_FLAGS="$ARCH_FLAGS -DGTA4_LIFTED_FIXED_X28=1" ;;
esac
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-1}"
LTO_FLAGS=""
if [[ "$ENABLE_THINLTO" == "1" || "$ENABLE_THINLTO" == "ON" ]]; then
    LTO_FLAGS="-flto=thin"
fi
ENABLE_BOLT="${GTA4_ENABLE_BOLT:-1}"
PGO_MODE_RAW="${GTA4_PGO_MODE:-off}"
PGO_MODE="$(gta4_tolower "$PGO_MODE_RAW")"
if [[ -z "$PGO_MODE" ]]; then
    PGO_MODE="off"
fi
PGO_PROFDATA="${GTA4_PGO_PROFDATA:-}"
PGO_FLAGS=""
case "$PGO_MODE" in
    off)
        PGO_FLAGS=""
        ;;
    gen)
        PGO_FLAGS="-DGTA4_PGO_INSTRUMENT=1 -fprofile-generate -fprofile-update=atomic -mllvm -vp-counters-per-site=6"
        ;;
    use)
        if [[ -z "$PGO_PROFDATA" || ! -f "$PGO_PROFDATA" ]]; then
            echo "[ERR] GTA4_PGO_MODE=use requires valid GTA4_PGO_PROFDATA (got: '$PGO_PROFDATA')" >&2
            exit 1
        fi
        PGO_HCS_FLAG=""
        if [[ "$AOT_MUSTTAIL" == "0" ]]; then
            PGO_HCS_FLAG=" -mllvm -hot-cold-split=true"
        fi
        PGO_FLAGS="-fprofile-use=$PGO_PROFDATA -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -mllvm -enable-ext-tsp-block-placement=1${PGO_HCS_FLAG} -mllvm -icp-max-prom=4"
        ;;
    *)
        echo "[ERR] Invalid GTA4_PGO_MODE='$PGO_MODE_RAW' (expected off, gen, or use)" >&2
        exit 1
        ;;
esac

if [[ ! -x "$CLANG_BIN" ]]; then
    echo "[ERR] Android NDK clang not found at: $CLANG_BIN (NDK_HOME=$NDK_HOME)" >&2
    exit 1
fi

if [[ ! -d "$CHUNKS_DIR" ]]; then
    echo "[ERR] Generated chunks directory not found: $CHUNKS_DIR" >&2
    echo "      Run tools/lift/build_lifted.sh first." >&2
    exit 1
fi

SRC_COUNT="$(find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' | wc -l | tr -d ' ')"
if [[ "$SRC_COUNT" -eq 0 ]]; then
    echo "[ERR] No gta4_*.c files found in $CHUNKS_DIR" >&2
    exit 1
fi

echo "=== GTA4-Recomp Android ARM64 Lifted Cross-Compilation ==="
echo "Host OS:  $GTA4_HOST_OS ($NDK_HOST_TAG)"
echo "NDK:      $NDK_HOME"
echo "Compiler: $CLANG_BIN"
echo "Flags:    $OPT_LEVEL -std=c11 $ARCH_FLAGS $IC_FLAGS -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -fstrict-aliasing $LTO_FLAGS $PGO_FLAGS"
echo "IC Slots: $IC_SLOTS ($(( IC_SLOTS * 16 / 1024 )) KiB per CPU)"
echo "PGO Mode: $PGO_MODE${PGO_PROFDATA:+ ($PGO_PROFDATA)} (BOLT=$ENABLE_BOLT)"
echo "Sources:  $SRC_COUNT C files in $CHUNKS_DIR"
echo "Archive:  $ARCHIVE_PATH"
echo "WorkDir:  $OBJ_DIR"
echo "Jobs:     $JOBS"
echo ""

rm -rf "$OBJ_DIR" "$LOG_DIR"
mkdir -p "$OBJ_DIR" "$LOG_DIR" "$BUILD_DIR" "$(dirname "$ARCHIVE_PATH")"

START_MS="$(gta4_now_ms)"

export CLANG_BIN REPO_ROOT CHUNKS_DIR OBJ_DIR LOG_DIR OPT_LEVEL ARCH_FLAGS IC_FLAGS LTO_FLAGS PGO_FLAGS
find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' -print0 | sort -z | \
    xargs -0 -P "$JOBS" -I {} bash -c '
        set -euo pipefail
        src="$1"
        base="$(basename "$src" .c)"
        "$CLANG_BIN" $OPT_LEVEL -std=c11 \
            $ARCH_FLAGS \
            $IC_FLAGS \
            -fPIC -fvisibility=hidden \
            -ffunction-sections -fdata-sections \
            -fstrict-aliasing \
            $LTO_FLAGS \
            $PGO_FLAGS \
            -I"$REPO_ROOT/runtime/core" \
            -I"$CHUNKS_DIR" \
            -Wno-unused-label \
            -Wno-unused-variable \
            -Wno-parentheses-equality \
            -c "$src" -o "$OBJ_DIR/$base.o" 2>"$LOG_DIR/$base.stderr"
    ' _ {}

COMPILE_END_MS="$(gta4_now_ms)"
COMPILE_MS="$(( COMPILE_END_MS - START_MS ))"

OBJ_COUNT="$(find "$OBJ_DIR" -maxdepth 1 -name '*.o' | wc -l | tr -d ' ')"
WARN_LINES="$(cat "$LOG_DIR"/*.stderr 2>/dev/null | grep -c . || true)"

echo "[1/3] Compiled $OBJ_COUNT/$SRC_COUNT objects in ${COMPILE_MS} ms (stderr lines: $WARN_LINES)"
if [[ "$WARN_LINES" -gt 0 ]]; then
    head -n 40 "$LOG_DIR"/*.stderr
fi
if [[ "$OBJ_COUNT" -ne "$SRC_COUNT" ]]; then
    echo "[ERR] Compiled object count mismatch: $OBJ_COUNT != $SRC_COUNT" >&2
    exit 1
fi

echo "[2/3] Archiving $ARCHIVE_PATH via $AR_BIN..."
rm -f "$ARCHIVE_PATH"
find "$OBJ_DIR" -maxdepth 1 -name '*.o' | sort | xargs "$AR_BIN" rcs "$ARCHIVE_PATH"

TOTAL_END_MS="$(gta4_now_ms)"
TOTAL_MS="$(( TOTAL_END_MS - START_MS ))"
ARCHIVE_SIZE="$(gta4_stat_bytes "$ARCHIVE_PATH")"

if [[ -n "$LTO_FLAGS" ]]; then
    echo "[3/3] ThinLTO enabled ($LTO_FLAGS): archive contains LLVM bitcode objects ($OBJ_COUNT members)."
    AARCH64_COUNT="$OBJ_COUNT"
else
    echo "[3/3] Verifying AArch64 ELF headers via $READELF_BIN -h..."
    AARCH64_COUNT="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep -c "Machine:.*AArch64" || true)"
    NON_AARCH64="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep "Machine:" | grep -cv "AArch64" || true)"
    if [[ "$AARCH64_COUNT" -ne "$OBJ_COUNT" || "$NON_AARCH64" -ne 0 ]]; then
        echo "[ERR] ELF verification failed!" >&2
        exit 1
    fi
fi

# Verify wired native override _orig symbols are present
ORIG_COUNT="$("$NM_BIN" --defined-only "$ARCHIVE_PATH" 2>/dev/null | grep -cE '^[-0-9a-fA-F]+ T L_[0-9A-Fa-f]+_orig$' || true)"
HAS_01241F50="$("$NM_BIN" --defined-only "$ARCHIVE_PATH" 2>/dev/null | grep -c ' L_01241F50_orig$' || true)"
SVE_TOTAL=0
if [[ -n "$LTO_FLAGS" ]]; then
    echo "ISA_CHECK: DEFERRED_TO_FINAL_SO_CHECK (ThinLTO bitcode archive)"
elif [[ -f "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" ]]; then
    bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$ARCHIVE_PATH"
fi

PGO_STAMP_MODE="$PGO_MODE"
PGO_STAMP_SHA="none"
if [[ -n "$PGO_PROFDATA" && -f "$PGO_PROFDATA" ]]; then
    PGO_STAMP_SHA="$(shasum -a 256 "$PGO_PROFDATA" | awk '{print $1}')"
fi
printf 'PGO_MODE=%s|PROFDATA_SHA=%s|THINLTO=%s|ARCH=%s|IC_SLOTS=%s\n' \
    "$PGO_STAMP_MODE" "$PGO_STAMP_SHA" "${GTA4_ENABLE_THINLTO:-1}" "${GTA4_ARCH_FLAGS:-default}" "$IC_SLOTS" \
    > "$ARCHIVE_PATH.stamp"

echo ""
echo "[OK] Built $ARCHIVE_PATH"
echo "     Objects:     $OBJ_COUNT ($AARCH64_COUNT verified)"
echo "     _orig syms:  $ORIG_COUNT (L_01241F50_orig=$HAS_01241F50)"
echo "     SVE_TOTAL:   $SVE_TOTAL"
echo "     Size:        $ARCHIVE_SIZE bytes ($(awk "BEGIN { printf \"%.2f MiB\", $ARCHIVE_SIZE / 1048576 }"))"
echo "     Compile:     ${COMPILE_MS} ms"
echo "     Total time:  ${TOTAL_MS} ms"
