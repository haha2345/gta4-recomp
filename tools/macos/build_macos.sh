#!/usr/bin/env bash
# tools/macos/build_macos.sh
#
# Incrementally compiles generated/chunks/gta4_*.c for Apple Silicon (Apple M4, ThinLTO)
# into build/macos_arm64/libgta4_lifted_macos_arm64.a, then configures and builds
# smoke_test and gta4_host in /tmp/gta4_mac_host_build.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

CLANG_BIN="${GTA4_MAC_CLANG:-/usr/bin/clang}"
CXX_BIN="${GTA4_MAC_CXX:-/usr/bin/clang++}"
AR_BIN="${GTA4_MAC_AR:-/usr/bin/ar}"

CHUNKS_DIR="$REPO_ROOT/generated/chunks"
BUILD_DIR="$REPO_ROOT/build/macos_arm64"

DEFAULT_JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
JOBS="${GTA4_JOBS:-$DEFAULT_JOBS}"

BUILD_LIFTED=1
BUILD_HOST=1
PGO_MODE="OFF"
PGO_PROFDATA_ARG=""
for arg in "$@"; do
    case "$arg" in
        --lifted-only) BUILD_HOST=0 ;;
        --host-only)   BUILD_LIFTED=0 ;;
        --pgo-gen)     PGO_MODE="GEN" ;;
        --pgo-use)     PGO_MODE="USE" ;;
        --pgo-use=*)   PGO_MODE="USE"; PGO_PROFDATA_ARG="${arg#--pgo-use=}" ;;
        *) echo "Unknown arg: $arg" >&2; exit 2 ;;
    esac
done

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "[ERR] build_macos.sh must be run on macOS (Darwin)." >&2
    exit 1
fi

PGO_RAW_DIR="${GTA4_PGO_PROFILE_DIR:-/tmp/gta4_pgo_raw}"
PGO_PROFDATA="${PGO_PROFDATA_ARG:-${GTA4_PGO_PROFDATA:-$REPO_ROOT/build/pgo/gta4_m4.profdata}}"

if [[ "$PGO_MODE" == "GEN" ]]; then
    OBJ_DIR="${GTA4_MAC_OBJ_DIR:-/tmp/gta4_lift_obj_macos_pgo_gen}"
    ARCHIVE_PATH="$BUILD_DIR/libgta4_lifted_macos_arm64_pgo_gen.a"
    HOST_BUILD_DIR="${GTA4_MAC_HOST_BUILD:-/tmp/gta4_mac_host_pgo_gen}"
    mkdir -p "$PGO_RAW_DIR"
else
    OBJ_DIR="${GTA4_MAC_OBJ_DIR:-/tmp/gta4_lift_obj_macos_arm64}"
    ARCHIVE_PATH="$BUILD_DIR/libgta4_lifted_macos_arm64.a"
    HOST_BUILD_DIR="${GTA4_MAC_HOST_BUILD:-/tmp/gta4_mac_host_build}"
fi

LIFT_FLAGS="-O3 -std=c11 -mcpu=apple-m4 -fomit-frame-pointer -fno-math-errno -fno-trapping-math -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -flto=thin -fstrict-aliasing"
profdata_hash="none"

if [[ "$PGO_MODE" == "GEN" ]]; then
    LIFT_FLAGS="$LIFT_FLAGS -DGTA4_PGO_INSTRUMENT=1 -fprofile-generate=$PGO_RAW_DIR -fprofile-update=atomic"
elif [[ "$PGO_MODE" == "USE" ]]; then
    if [[ ! -f "$PGO_PROFDATA" ]]; then
        echo "[ERR] PGO profdata file not found: $PGO_PROFDATA" >&2
        exit 1
    fi
    profdata_hash="$(shasum -a 256 "$PGO_PROFDATA" | awk '{print $1}')"
    LIFT_FLAGS="$LIFT_FLAGS -fprofile-use=$PGO_PROFDATA -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -Wno-backend-plugin"
fi

if [[ "$BUILD_LIFTED" -eq 1 ]]; then
    if [[ ! -d "$CHUNKS_DIR" ]]; then
        echo "[ERR] Generated chunks directory not found: $CHUNKS_DIR" >&2
        exit 1
    fi

    SRC_COUNT="$(find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' | wc -l | tr -d ' ')"
    if [[ "$SRC_COUNT" -eq 0 ]]; then
        echo "[ERR] No gta4_*.c files found in $CHUNKS_DIR" >&2
        exit 1
    fi

    echo "=== [1/2] Building macOS Apple M4 Lifted Archive (PGO=$PGO_MODE, $SRC_COUNT C files, $JOBS jobs) ==="
    mkdir -p "$OBJ_DIR" "$BUILD_DIR"

    stale_removed=0
    for obj_f in "$OBJ_DIR"/*.o; do
        [[ -e "$obj_f" ]] || continue
        base="$(basename "$obj_f" .o)"
        if [[ ! -f "$CHUNKS_DIR/$base.c" ]]; then
            rm -f "$obj_f" "$OBJ_DIR/$base.hash"
            stale_removed=1
        fi
    done

    decls_prefix_hash="$(grep -v '^extern void L_' "$CHUNKS_DIR/gta4_lifted_decls.h" | shasum -a 256 | awk '{print $1}')"
    global_hash="$( {
        printf '%s\n%s\n%s\n%s\n%s\n' "$CLANG_BIN" "$LIFT_FLAGS" "$decls_prefix_hash" "$PGO_MODE" "$profdata_hash"
        cat "$REPO_ROOT/runtime/core/cpu.h" "$REPO_ROOT/runtime/core/cpu_fpu_ext.h"
    } | shasum -a 256 | awk '{print $1}' )"

    recompiled_log="$OBJ_DIR/.recompiled_list"
    : > "$recompiled_log"

    export GTA4_C_BIN="$CLANG_BIN"
    export GTA4_I_DIR="$REPO_ROOT/runtime/core"
    export GTA4_C_INC="$CHUNKS_DIR"
    export GTA4_O_DIR="$OBJ_DIR"
    export GTA4_FLAGS="$LIFT_FLAGS"
    export GTA4_GLOBAL_HASH="$global_hash"
    export GTA4_RECOMPILED_LOG="$recompiled_log"

    find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' -print0 | sort -z | \
        xargs -0 -P "$JOBS" -I {} bash -c '
            set -euo pipefail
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

    obj_count="$(find "$OBJ_DIR" -maxdepth 1 -name '*.o' | wc -l | tr -d ' ')"
    recompiled_count="$(wc -l < "$recompiled_log" | tr -d ' ')"
    echo "      Compiled $recompiled_count/$obj_count objects ($((obj_count - recompiled_count)) cached)."

    if [[ "$recompiled_count" -eq 0 && "$stale_removed" -eq 0 && -f "$ARCHIVE_PATH" ]]; then
        sz="$(stat -f '%z' "$ARCHIVE_PATH")"
        echo "[OK] Cached $ARCHIVE_PATH ($sz bytes, $obj_count objects)"
    else
        echo "      Archiving $ARCHIVE_PATH via $AR_BIN rcs..."
        rm -f "$ARCHIVE_PATH"
        find "$OBJ_DIR" -maxdepth 1 -name '*.o' | sort | xargs "$AR_BIN" rcs "$ARCHIVE_PATH"
        sz="$(stat -f '%z' "$ARCHIVE_PATH")"
        echo "[OK] Built $ARCHIVE_PATH ($sz bytes, $obj_count objects)"
    fi
fi

if [[ "$BUILD_HOST" -eq 1 ]]; then
    BREW_PREFIX="${GTA4_BREW_PREFIX:-/opt/homebrew}"
    export PKG_CONFIG_PATH="${BREW_PREFIX}/lib/pkgconfig:${BREW_PREFIX}/opt/sdl2/lib/pkgconfig:${BREW_PREFIX}/opt/ffmpeg/lib/pkgconfig:${BREW_PREFIX}/opt/openal-soft/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

    configure_and_build_host() {
        local bdir="$1"
        shift
        cmake -G Ninja \
            -S "$REPO_ROOT" \
            -B "$bdir" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER="$CLANG_BIN" \
            -DCMAKE_CXX_COMPILER="$CXX_BIN" \
            -DGTA4_BUILD_HOST_PC=ON \
            -DGTA4_LINK_LIFTED=ON \
            -DGTA4_ENABLE_DXVK=ON \
            -DGTA4_PGO_MODE="$PGO_MODE" \
            -DGTA4_PGO_PROFILE_DIR="$PGO_RAW_DIR" \
            -DGTA4_PGO_PROFDATA="$PGO_PROFDATA" \
            -DGTA4_LIFTED_ARCHIVE="$ARCHIVE_PATH"

        cmake --build "$bdir" "$@" -j "$JOBS"
    }

    if [[ "$PGO_MODE" == "GEN" ]]; then
        echo ""
        echo "=== [2/2] Configuring & Building PGO-GEN gta4_host in $HOST_BUILD_DIR ==="
        configure_and_build_host "$HOST_BUILD_DIR" --target gta4_host
        echo "[OK] Built $HOST_BUILD_DIR/gta4_host (PGO-GEN)"
    elif [[ "$PGO_MODE" == "USE" ]]; then
        echo ""
        echo "=== [2/2] Configuring & Building ALL PGO-USE targets in build/macos_host and /tmp/gta4_mac_host_build ==="
        configure_and_build_host "$REPO_ROOT/build/macos_host"
        configure_and_build_host "/tmp/gta4_mac_host_build"
        if [[ "$HOST_BUILD_DIR" != "$REPO_ROOT/build/macos_host" && "$HOST_BUILD_DIR" != "/tmp/gta4_mac_host_build" ]]; then
            configure_and_build_host "$HOST_BUILD_DIR"
        fi
        echo "[OK] Built all PGO-USE targets in $REPO_ROOT/build/macos_host and /tmp/gta4_mac_host_build"
    else
        echo ""
        echo "=== [2/2] Configuring & Building smoke_test + gta4_host in $HOST_BUILD_DIR ==="
        configure_and_build_host "$HOST_BUILD_DIR" --target smoke_test gta4_host
        echo "[OK] Built $HOST_BUILD_DIR/smoke_test and $HOST_BUILD_DIR/gta4_host"
    fi
fi
