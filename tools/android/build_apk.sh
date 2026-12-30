#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# End-to-end reproducible offline Android ARM64 APK builder for gta4-recomp
# (Lenovo Legion Y700 Gen5: SM8850P / Adreno 840 / arm64-v8a / Android 16 / API 29+).
# Pure macOS (/bin/bash 3.2 + BSD userland) compatible.
#
# Usage:
#   ./tools/android/build_apk.sh [--variant <y700Prod|y700VvlAudit>] [--tag <tag>]
#                                [--ic-slots <8192|16384>] [--pgo-mode <off|gen|use>]
#                                [--profdata <path>] [--require-bolt] [--skip-native]
#                                [--deploy] [--push-byog] [--debug|--release]
#                                [--out <apk_path>] [--no-tail]
#
# Output:
#   build/android_arm64/gta4-recomp-y700.apk            (y700Prod release, default)
#   build/android_arm64/gta4-recomp-y700-vvl-audit.apk  (y700VvlAudit: Release .so + Khronos VVL .so + debuggable=true + release keystore)
#   build/android_arm64/gta4-recomp-y700-<tag>.apk      (tagged Stage-1/2 build: ic256k, ic128k, pgo-gen, etc.)
#   build/android_arm64/gta4-recomp-y700-debug.apk      (when --debug / GTA4_BUILD_TYPE=debug)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

APK_VERSION_CODE=6
APK_VERSION_NAME="2.1-phaseE-pgo-bolt-90hz-sop"

BUILD_TYPE="${GTA4_BUILD_TYPE:-release}"
APK_VARIANT="${GTA4_APK_VARIANT:-y700Prod}"
APK_TAG="${GTA4_APK_TAG:-}"
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-ON}"
IC_SLOTS_RAW="${GTA4_CPU_IC_SIZE:-16384}"
PGO_MODE_RAW="${GTA4_PGO_MODE:-${PGO_MODE:-off}}"
PGO_PROFDATA="${GTA4_PGO_PROFDATA:-}"
REQUIRE_BOLT=0
if [[ "${GTA4_REQUIRE_BOLT:-0}" == "1" || "${GTA4_REQUIRE_BOLT:-0}" == "true" || "${GTA4_REQUIRE_BOLT:-0}" == "ON" ]]; then
    REQUIRE_BOLT=1
fi

if [[ "${GTA4_USE_TURNIP:-0}" == "1" ]]; then
    echo "[ERR] --turnip is retired under DEC-11 (TB323FU uses stock Adreno 840 system driver)" >&2
    exit 2
fi
OUT_APK_OVERRIDE=""
DO_DEPLOY=0
SKIP_NATIVE=0
DEPLOY_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --variant)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --variant requires y700Prod or y700VvlAudit" >&2
                exit 2
            fi
            APK_VARIANT="$2"
            shift 2 ;;
        --tag)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --tag requires a variant tag (e.g. ic256k, ic128k, pgo-gen)" >&2
                exit 2
            fi
            APK_TAG="$2"
            shift 2 ;;
        --ic-slots)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --ic-slots requires 8192 or 16384" >&2
                exit 2
            fi
            IC_SLOTS_RAW="$2"
            shift 2 ;;
        --pgo-mode)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --pgo-mode requires off, gen, or use" >&2
                exit 2
            fi
            PGO_MODE_RAW="$2"
            shift 2 ;;
        --profdata)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --profdata requires a file path" >&2
                exit 2
            fi
            PGO_PROFDATA="$2"
            shift 2 ;;
        --require-bolt)
            REQUIRE_BOLT=1
            shift ;;
        --skip-native) SKIP_NATIVE=1; shift ;;
        --deploy)    DO_DEPLOY=1; shift ;;
        --debug)     BUILD_TYPE="debug"; shift ;;
        --release)   BUILD_TYPE="release"; shift ;;
        --turnip)
            echo "[ERR] --turnip is retired under DEC-11 (TB323FU uses stock Adreno 840 system driver)" >&2
            exit 2 ;;
        --no-turnip) shift ;;
        --out)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --out requires an APK output path argument" >&2
                exit 2
            fi
            OUT_APK_OVERRIDE="$2"; shift 2 ;;
        --serial|-s)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] $1 requires a device serial argument" >&2
                exit 2
            fi
            DEPLOY_ARGS+=("$1" "$2"); shift 2 ;;
        --push-byog|--skip-launch|--no-tail|--tail)
            DEPLOY_ARGS+=("$1"); shift ;;
        -h|--help)
            echo "Usage: $0 [--variant <y700Prod|y700VvlAudit>] [--tag <tag>] [--ic-slots <8192|16384>] [--pgo-mode <off|gen|use>] [--profdata <path>] [--require-bolt] [--skip-native] [--deploy] [--serial <id>] [--debug|--release] [--out <apk_path>] [--push-byog] [--skip-launch] [--no-tail]"
            exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            exit 2 ;;
    esac
done

case "$APK_VARIANT" in
    y700Prod|y700VvlAudit) ;;
    *)
        echo "[ERR] Unsupported --variant '$APK_VARIANT' (expected y700Prod or y700VvlAudit)" >&2
        exit 2 ;;
esac

if [[ -n "$APK_TAG" ]]; then
    case "$APK_TAG" in
        *[!A-Za-z0-9._-]*|.*)
            echo "[ERR] Invalid --tag / GTA4_APK_TAG '$APK_TAG' (allowed: [A-Za-z0-9_-])" >&2
            exit 2 ;;
    esac
fi

IC_SLOTS="${IC_SLOTS_RAW%[uU]}"
case "$IC_SLOTS" in
    8192|16384) ;;
    *)
        echo "[ERR] Invalid GTA4_CPU_IC_SIZE='$IC_SLOTS_RAW' (expected 8192 or 16384)" >&2
        exit 2 ;;
esac

PGO_MODE_CUR="$(gta4_tolower "$PGO_MODE_RAW")"
if [[ -z "$PGO_MODE_CUR" ]]; then
    PGO_MODE_CUR="off"
fi
case "$PGO_MODE_CUR" in
    off|gen|use) ;;
    *)
        echo "[ERR] Invalid GTA4_PGO_MODE='$PGO_MODE_RAW' (expected off, gen, or use)" >&2
        exit 2 ;;
esac

if [[ "$PGO_MODE_CUR" == "use" ]]; then
    if [[ -z "$PGO_PROFDATA" || ! -f "$PGO_PROFDATA" ]]; then
        echo "[ERR] GTA4_PGO_MODE=use requires an existing GTA4_PGO_PROFDATA file (got: '${PGO_PROFDATA:-}')" >&2
        exit 1
    fi
fi

CMAKE_ENABLE_BOLT="ON"
if [[ "${GTA4_ENABLE_BOLT:-1}" == "0" || "${GTA4_ENABLE_BOLT:-1}" == "OFF" || "${GTA4_ENABLE_BOLT:-1}" == "off" ]]; then
    CMAKE_ENABLE_BOLT="OFF"
fi

if [[ "$REQUIRE_BOLT" -eq 1 ]]; then
    if [[ "$BUILD_TYPE" != "release" ]]; then
        echo "[ERR] GTA4_REQUIRE_BOLT=1 strictly requires Release build (got BUILD_TYPE=$BUILD_TYPE)." >&2
        exit 1
    fi
    if [[ "$CMAKE_ENABLE_BOLT" != "ON" ]]; then
        echo "[ERR] GTA4_REQUIRE_BOLT=1 conflicts with GTA4_ENABLE_BOLT=0/OFF." >&2
        exit 1
    fi
    if [[ "$SKIP_NATIVE" -eq 0 ]]; then
        if [[ "$PGO_MODE_CUR" != "use" ]]; then
            echo "[ERR] GTA4_REQUIRE_BOLT=1 requires GTA4_PGO_MODE=use when building native code (got PGO_MODE=$PGO_MODE_CUR)." >&2
            exit 1
        fi
        if [[ -z "$PGO_PROFDATA" || ! -s "$PGO_PROFDATA" ]]; then
            echo "[ERR] GTA4_REQUIRE_BOLT=1 requires a non-empty GTA4_PGO_PROFDATA file." >&2
            exit 1
        fi
    fi
fi

if [[ "$APK_VARIANT" == "y700VvlAudit" && "$BUILD_TYPE" != "release" ]]; then
    echo "[ERR] --variant y700VvlAudit strictly requires Release build + release signing keystore (D-C1 forbids --debug)." >&2
    exit 2
fi

VVL_PREBUILT_SO="$REPO_ROOT/build/third_party/khronos_vvl/arm64-v8a/libVkLayer_khronos_validation.so"
if [[ "$APK_VARIANT" == "y700VvlAudit" && ! -s "$VVL_PREBUILT_SO" ]]; then
    echo "[ERR] Missing prebuilt Khronos VVL library for y700VvlAudit: $VVL_PREBUILT_SO" >&2
    echo "      Run: bash tools/android/fetch_khronos_vvl_android.sh --fetch" >&2
    exit 1
fi

KEYSTORE=""
KEY_ALIAS=""
if [[ "$BUILD_TYPE" == "release" ]]; then
    DEFAULT_EXT_KS="$HOME/.gta4recomp/keystore/gta4_y700_local.jks"
    KEYSTORE="${GTA4_KEYSTORE_PATH:-}"
    if [[ -z "$KEYSTORE" && "${GTA4_DISABLE_KEYCHAIN:-0}" != "1" && -f "$DEFAULT_EXT_KS" ]]; then
        KEYSTORE="$DEFAULT_EXT_KS"
    fi
    if [[ -z "$KEYSTORE" || ! -f "$KEYSTORE" ]]; then
        echo "[ERR] Release signing keystore missing or unset (set GTA4_KEYSTORE_PATH)." >&2
        exit 4
    fi
    KEY_ALIAS="${GTA4_KEY_ALIAS:-}"
    KEYSTORE_PASS="${GTA4_KEYSTORE_PASS:-}"
    if [[ "${GTA4_DISABLE_KEYCHAIN:-0}" != "1" ]] && command -v security >/dev/null 2>&1; then
        if [[ -z "$KEYSTORE_PASS" ]]; then
            KEYSTORE_PASS="$(security find-generic-password -s "gta4recomp.y700.keystore" -w 2>/dev/null || true)"
        fi
        if [[ -z "$KEY_ALIAS" ]]; then
            KC_INFO="$(security find-generic-password -s "gta4recomp.y700.keystore" 2>/dev/null || true)"
            if [[ -n "$KC_INFO" ]]; then
                KC_ACCT="$(printf '%s\n' "$KC_INFO" | awk -F'"' '/"acct"<blob>=/{print $4; exit}')"
                KEY_ALIAS="${KC_ACCT:-gta4y700}"
            fi
        fi
    fi
    if [[ -z "$KEY_ALIAS" || -z "$KEYSTORE_PASS" ]]; then
        echo "[ERR] Release signing credentials missing (set GTA4_KEY_ALIAS and GTA4_KEYSTORE_PASS, or populate Keychain service gta4recomp.y700.keystore)." >&2
        exit 4
    fi
    export GTA4_KEYSTORE_PASS="$KEYSTORE_PASS"
    export GTA4_KEY_PASS="${GTA4_KEY_PASS:-$GTA4_KEYSTORE_PASS}"
else
    echo "[WARN] DEBUG-SIGNED APK (not for release/player vault deployment)"
fi

BUILD_TOOLS="$SDK_HOME/build-tools/$GTA4_BUILD_TOOLS_VER"
ANDROID_JAR="$SDK_HOME/platforms/android-$GTA4_ANDROID_API/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

NDK_BIN="$NDK_TOOLCHAIN_BIN"
READELF_BIN="$NDK_BIN/llvm-readelf"
STRIP_BIN="$NDK_BIN/llvm-strip"

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
DEPS_DIR="$BUILD_ROOT/deps"
ASSETS_DIR="$REPO_ROOT/build/assets"

# Isolate WORK_ROOT, CMAKE_DIR, and lifted scratch objects per tag/profile so
# concurrent or sequential Stage-1/Stage-2 variants never pollute each other.
PROFILE_CACHE_KEY="${APK_TAG:-ic${IC_SLOTS}_pgo-${PGO_MODE_CUR}}"
if [[ -n "${GTA4_ANDROID_WORK:-}" ]]; then
    WORK_ROOT="$GTA4_ANDROID_WORK"
elif [[ -n "$APK_TAG" ]]; then
    WORK_ROOT="/tmp/gta4_android_build_${APK_TAG}"
else
    WORK_ROOT="/tmp/gta4_android_build_${PROFILE_CACHE_KEY}"
fi

# Never allow WORK_ROOT inside build/android_arm64/ so intermediate .fdata/.bin/.data
# artifacts stay strictly outside the repository clean-room build tree.
case "$WORK_ROOT" in
    "$BUILD_ROOT"|"$BUILD_ROOT"/*)
        echo "[ERR] GTA4_ANDROID_WORK ('$WORK_ROOT') must live outside '$BUILD_ROOT' (e.g. /tmp/...)." >&2
        exit 2 ;;
esac

CMAKE_DIR="${GTA4_CMAKE_DIR:-$WORK_ROOT/cmake_arm64}"
LIFTED_WORK_DIR="$WORK_ROOT/lifted_objs"
APK_WORK="$WORK_ROOT/apk_work"

if [[ "$BUILD_TYPE" == "release" ]]; then
    if [[ -n "$APK_TAG" ]]; then
        case "$APK_TAG" in
            bolt-prod|prod)
                OUT_APK="$BUILD_ROOT/gta4-recomp-y700.apk" ;;
            bolt-vvl|vvl-audit)
                OUT_APK="$BUILD_ROOT/gta4-recomp-y700-vvl-audit.apk" ;;
            vvl)
                OUT_APK="$BUILD_ROOT/gta4-recomp-y700-vvl.apk" ;;
            *)
                OUT_APK="$BUILD_ROOT/gta4-recomp-y700-${APK_TAG}.apk" ;;
        esac
    elif [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700-vvl-audit.apk"
    else
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700.apk"
    fi
    CMAKE_BUILD_TYPE="Release"
else
    if [[ -n "$APK_TAG" ]]; then
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700-${APK_TAG}-debug.apk"
    else
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700-debug.apk"
    fi
    CMAKE_BUILD_TYPE="RelWithDebInfo"
fi
if [[ -n "$OUT_APK_OVERRIDE" ]]; then
    OUT_APK="$OUT_APK_OVERRIDE"
fi

# Enforce flat APK placement when writing inside build/android_arm64/ (ALLOWED_ANDROID_APK_RE)
case "$OUT_APK" in
    "$BUILD_ROOT"/*/*)
        echo "[ERR] Output APK under $BUILD_ROOT must be flat ($BUILD_ROOT/gta4-recomp-*.apk), got nested path: $OUT_APK" >&2
        exit 2 ;;
    "$BUILD_ROOT"/*)
        OUT_BASE="$(basename "$OUT_APK")"
        case "$OUT_BASE" in
            gta4-recomp-*.apk) ;;
            *)
                echo "[ERR] Output APK under $BUILD_ROOT must match gta4-recomp-*.apk (ALLOWED_ANDROID_APK_RE), got: $OUT_BASE" >&2
                exit 2 ;;
        esac ;;
esac

mkdir -p "$(dirname "$OUT_APK")"
JOBS="${GTA4_JOBS}"

for req in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR" "$READELF_BIN"; do
    if [[ ! -e "$req" ]]; then
        echo "[ERR] Required Android SDK/NDK tool missing: $req" >&2
        exit 1
    fi
done
if [[ "$REQUIRE_BOLT" -eq 1 && ! -x "$NDK_BIN/llvm-bolt" ]]; then
    echo "[ERR] GTA4_REQUIRE_BOLT=1 requires executable NDK llvm-bolt at: $NDK_BIN/llvm-bolt" >&2
    exit 1
fi
if [[ -z "${JAVA_HOME:-}" || ! -x "$JAVA_HOME/bin/java" || ! -x "$JAVA_HOME/bin/javac" ]]; then
    echo "[ERR] Valid JDK (java + javac) not found; set JAVA_HOME." >&2
    exit 1
fi
if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    echo "[ERR] Kotlin compiler / stdlib JARs not found (checked Studio kotlinc, Homebrew kotlin, Gradle cache)." >&2
    exit 1
fi

echo "=== gta4-recomp Android ARM64 Full-Stack APK Build ==="
echo "Variant:      $APK_VARIANT ($BUILD_TYPE)${APK_TAG:+ [tag=$APK_TAG]}"
echo "Version:      vc=$APK_VERSION_CODE ($APK_VERSION_NAME)"
echo "IC Slots:     $IC_SLOTS ($(( IC_SLOTS * 16 / 1024 )) KiB)"
echo "PGO / BOLT:   mode=$PGO_MODE_CUR bolt=$CMAKE_ENABLE_BOLT require_bolt=$REQUIRE_BOLT"
echo "Host OS:      $GTA4_HOST_OS ($NDK_HOST_TAG)"
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME (API $GTA4_ANDROID_API, build-tools $GTA4_BUILD_TOOLS_VER)"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $KOTLIN_COMPILER_JAR"
echo "GPU Driver:   stock Adreno 840 Vulkan 1.4 (Turnip retired under DEC-11)"
echo "WorkDir:      $WORK_ROOT (CMake: $CMAKE_DIR)"
echo "Output APK:   $OUT_APK"
echo "Jobs:         $JOBS"
echo ""

# 1. Verify prebuilt ARM64 dependencies and baked clean-room assets
if [[ -n "${GTA4_LIFTED_ARCHIVE:-}" ]]; then
    LIFTED_ARCHIVE="$GTA4_LIFTED_ARCHIVE"
elif [[ -n "$APK_TAG" && "$APK_TAG" != "bolt-prod" && "$APK_TAG" != "bolt-vvl" && "$APK_TAG" != "prod" ]]; then
    LIFTED_ARCHIVE="$WORK_ROOT/libgta4_lifted_arm64.a"
else
    LIFTED_ARCHIVE="$BUILD_ROOT/libgta4_lifted_arm64.a"
fi
LIFTED_STAMP="${LIFTED_ARCHIVE}.stamp"

PGO_DATA_SHA="none"
if [[ -n "$PGO_PROFDATA" && -f "$PGO_PROFDATA" ]]; then
    PGO_DATA_SHA="$(shasum -a 256 "$PGO_PROFDATA" | awk '{print $1}')"
fi
AOT_MUSTTAIL="${GTA4_EXP_AOT_MUSTTAIL:-0}"
AOT_DEVIRT_TOPK="${GTA4_EXP_AOT_DEVIRT_TOPK:-0}"
WANT_STAMP="PGO_MODE=${PGO_MODE_CUR}|PROFDATA_SHA=${PGO_DATA_SHA}|THINLTO=${GTA4_ENABLE_THINLTO:-1}|ARCH=${GTA4_ARCH_FLAGS:-default}|IC_SLOTS=${IC_SLOTS}|AOT_MT=${AOT_MUSTTAIL}|AOT_DV=${AOT_DEVIRT_TOPK}"
CUR_STAMP=""
if [[ -f "$LIFTED_STAMP" ]]; then
    CUR_STAMP="$(cat "$LIFTED_STAMP")"
fi
LIFTED_STALE=0
if [[ -f "$LIFTED_ARCHIVE" ]]; then
    if [[ "$SCRIPT_DIR/build_android_arm64.sh" -nt "$LIFTED_ARCHIVE" ]]; then
        LIFTED_STALE=1
    elif [[ -n "$(find "$REPO_ROOT/generated/chunks" "$REPO_ROOT/runtime/core" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$LIFTED_ARCHIVE" -print -quit 2>/dev/null)" ]]; then
        LIFTED_STALE=1
    fi
fi
if [[ "$SKIP_NATIVE" -eq 0 ]]; then
    # Fast clean reuse when isolated archive doesn't exist yet, but canonical archive has exact matching stamp and is fresh
    CANONICAL_ARCHIVE="$BUILD_ROOT/libgta4_lifted_arm64.a"
    CANONICAL_STAMP="${CANONICAL_ARCHIVE}.stamp"
    if [[ ! -f "$LIFTED_ARCHIVE" && "$LIFTED_ARCHIVE" != "$CANONICAL_ARCHIVE" && -f "$CANONICAL_ARCHIVE" && -f "$CANONICAL_STAMP" ]]; then
        CANONICAL_STAMP_VAL="$(cat "$CANONICAL_STAMP")"
        CANONICAL_STALE=0
        if [[ "$SCRIPT_DIR/build_android_arm64.sh" -nt "$CANONICAL_ARCHIVE" ]] || \
           [[ -n "$(find "$REPO_ROOT/generated/chunks" "$REPO_ROOT/runtime/core" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$CANONICAL_ARCHIVE" -print -quit 2>/dev/null)" ]]; then
            CANONICAL_STALE=1
        fi
        if [[ "$CANONICAL_STAMP_VAL" == "$WANT_STAMP" && "$CANONICAL_STALE" -eq 0 ]]; then
            mkdir -p "$(dirname "$LIFTED_ARCHIVE")"
            cp -f "$CANONICAL_ARCHIVE" "$LIFTED_ARCHIVE"
            printf '%s\n' "$WANT_STAMP" > "$LIFTED_STAMP"
            CUR_STAMP="$WANT_STAMP"
            LIFTED_STALE=0
            echo "[INFO] Seeded isolated lifted archive $LIFTED_ARCHIVE from matching canonical stamp ($WANT_STAMP)."
        fi
    fi

    if [[ ! -f "$LIFTED_ARCHIVE" || "$CUR_STAMP" != "$WANT_STAMP" || "$LIFTED_STALE" -eq 1 ]]; then
        echo "[INFO] Rebuilding $LIFTED_ARCHIVE (stamp='${CUR_STAMP:-none}' -> '$WANT_STAMP', stale=$LIFTED_STALE)..."
        mkdir -p "$LIFTED_WORK_DIR" "$(dirname "$LIFTED_ARCHIVE")"
        GTA4_CPU_IC_SIZE="$IC_SLOTS" \
        GTA4_EXP_AOT_MUSTTAIL="$AOT_MUSTTAIL" \
        GTA4_EXP_AOT_DEVIRT_TOPK="$AOT_DEVIRT_TOPK" \
        GTA4_CHUNKS_DIR="${GTA4_CHUNKS_DIR:-$REPO_ROOT/generated/chunks}" \
        GTA4_PGO_MODE="$PGO_MODE_CUR" \
        GTA4_PGO_PROFDATA="$PGO_PROFDATA" \
        GTA4_ENABLE_BOLT="${GTA4_ENABLE_BOLT:-1}" \
        GTA4_ANDROID_WORK="$LIFTED_WORK_DIR" \
        GTA4_LIFTED_ARCHIVE="$LIFTED_ARCHIVE" \
        bash "$SCRIPT_DIR/build_android_arm64.sh"
        printf '%s\n' "$WANT_STAMP" > "$LIFTED_STAMP"
    fi
fi

REQ_DEPS=(
    "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so"
    "$DEPS_DIR/sdl2/lib/libSDL2.so"
    "$DEPS_DIR/openal-soft/lib/libopenal.so"
    "$DEPS_DIR/ffmpeg/lib/libavcodec.a"
    "$DEPS_DIR/zlib-ng/lib/libz.a"
    "$ASSETS_DIR/rp6_fonts.pak"
    "$ASSETS_DIR/rp6_font_metrics.bin"
    "$ASSETS_DIR/rp6_buttons.pak"
    "$REPO_ROOT/THIRD_PARTY_NOTICES.md"
)
for dep in "${REQ_DEPS[@]}"; do
    if [[ ! -f "$dep" ]]; then
        echo "[ERR] Missing required ARM64 dependency or baked asset: $dep" >&2
        exit 1
    fi
done

# 2. Build libgta4recomp.so via NDK CMake+Ninja (or reuse archived Release .so when --skip-native)
SYMBOLS_DIR="${GTA4_SYMBOLS_DIR:-$BUILD_ROOT/symbols}"
mkdir -p "$WORK_ROOT" "$SYMBOLS_DIR"

if [[ -n "$APK_TAG" && "$APK_TAG" != "bolt-prod" && "$APK_TAG" != "bolt-vvl" && "$APK_TAG" != "prod" && "$APK_TAG" != "vvl-audit" ]]; then
    PRIMARY_SYMBOLS_SO="$SYMBOLS_DIR/libgta4recomp-${APK_TAG}.so"
else
    PRIMARY_SYMBOLS_SO="$SYMBOLS_DIR/libgta4recomp.so"
fi

if [[ "$SKIP_NATIVE" -eq 1 ]]; then
    if [[ ! -s "$PRIMARY_SYMBOLS_SO" && ! -s "$SYMBOLS_DIR/libgta4recomp.so" && ! -s "$CMAKE_DIR/libgta4recomp.so" ]]; then
        echo "[ERR] --skip-native requested, but no archived libgta4recomp.so exists in $SYMBOLS_DIR or $CMAKE_DIR!" >&2
        exit 1
    fi
    echo "[1/6] Skipping native CMake rebuild (--skip-native; reusing archived Release libgta4recomp.so)..."
else
    echo "[1/6] Building libgta4recomp.so (IC=$IC_SLOTS, PGO=$PGO_MODE_CUR, ThinLTO=$ENABLE_THINLTO, type=$CMAKE_BUILD_TYPE)..."
    if [[ -f "$CMAKE_DIR/CMakeCache.txt" ]]; then
        if ! grep -q '^ANDROID_PLATFORM:.*=android-35$' "$CMAKE_DIR/CMakeCache.txt"; then
            echo "    [CMake] Refreshing stale ANDROID_PLATFORM cache in $CMAKE_DIR (-> android-35)..."
            rm -rf "$CMAKE_DIR"
        elif ! grep -q "^GTA4_CPU_IC_SIZE:.*=${IC_SLOTS}$" "$CMAKE_DIR/CMakeCache.txt"; then
            echo "    [CMake] Refreshing CMake cache in $CMAKE_DIR for GTA4_CPU_IC_SIZE=${IC_SLOTS}..."
            rm -rf "$CMAKE_DIR"
        elif ! grep -q "^GTA4_EXP_AOT_MUSTTAIL:.*=${AOT_MUSTTAIL}$" "$CMAKE_DIR/CMakeCache.txt" \
          || ! grep -q "^GTA4_EXP_AOT_DEVIRT_TOPK:.*=${AOT_DEVIRT_TOPK}$" "$CMAKE_DIR/CMakeCache.txt"; then
            echo "    [CMake] Refreshing CMake cache in $CMAKE_DIR for E10 AOT flags (MT=${AOT_MUSTTAIL}, DV=${AOT_DEVIRT_TOPK})..."
            rm -rf "$CMAKE_DIR"
        fi
    fi

    CMAKE_PGO_ARG=""
    if [[ "$PGO_MODE_CUR" != "off" ]]; then
        CMAKE_PGO_ARG="$PGO_MODE_CUR"
    fi

    CMAKE_ARGS=(
        -G Ninja
        -S "$REPO_ROOT/android/app/src/main/cpp"
        -B "$CMAKE_DIR"
        -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake"
        -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE"
        -DANDROID_ABI=arm64-v8a
        -DANDROID_PLATFORM=android-35
        -DANDROID_STL=c++_shared
        -DGTA4_CPU_IC_SIZE="$IC_SLOTS"
        -DGTA4_EXP_AOT_MUSTTAIL="$AOT_MUSTTAIL"
        -DGTA4_EXP_AOT_DEVIRT_TOPK="$AOT_DEVIRT_TOPK"
        -DGTA4_LIFTED_ARCHIVE="$LIFTED_ARCHIVE"
        -DGTA4_LINK_RUNTIME=ON
        -DGTA4_LINK_LIFTED_ARCHIVE=ON
        -DGTA4_ENABLE_SDL2=ON
        -DGTA4_ENABLE_OPENAL=ON
        -DGTA4_ENABLE_DXVK_NATIVE=ON
        -DGTA4_ENABLE_FFMPEG=ON
        -DGTA4_ENABLE_ZLIB_NG=ON
        -DGTA4_ENABLE_THINLTO="$ENABLE_THINLTO"
        -DGTA4_ARM64_ISA_FLAGS="${GTA4_ARM64_ISA_FLAGS:--march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4}"
        -DGTA4_PGO_MODE="$CMAKE_PGO_ARG"
        -DGTA4_PGO_PROFDATA="$PGO_PROFDATA"
        -DGTA4_ENABLE_BOLT="$CMAKE_ENABLE_BOLT"
        -DGTA4_ENABLE_ADRENOTOOLS=OFF
        -DGTA4_ADRENOTOOLS_DIR=
    )

    cmake "${CMAKE_ARGS[@]}"
    cmake --build "$CMAKE_DIR" -j "$JOBS"
fi

# 3. Compile Android resources and link manifest via aapt2
echo "[2/6] Compiling resources & AndroidManifest.xml with aapt2 (vc=$APK_VERSION_CODE, vn=$APK_VERSION_NAME)..."
rm -rf "$APK_WORK"
mkdir -p "$APK_WORK/res_flat" "$APK_WORK/gen_java" "$APK_WORK/classes" "$APK_WORK/dex" "$APK_WORK/stage/lib/arm64-v8a"

python3 - "$REPO_ROOT/android/app/src/main/AndroidManifest.xml" "$APK_WORK/AndroidManifest.xml" "$APK_VARIANT" "$BUILD_TYPE" <<'PY'
import re
import sys
from pathlib import Path

src, dst, variant, build_type = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4]
text = src.read_text(encoding="utf-8")
if 'package="' not in text:
    text = text.replace('<manifest ', '<manifest package="com.gta4recomp" ', 1)
text = re.sub(r'\s*android:debuggable="(?:true|false)"', '', text)
dbg_attr = 'true' if (variant == 'y700VvlAudit' or build_type == 'debug') else 'false'
text = text.replace('<application', f'<application\n        android:debuggable="{dbg_attr}"', 1)
dst.write_text(text, encoding="utf-8")
PY

"$AAPT2" compile --dir "$REPO_ROOT/android/app/src/main/res" -o "$APK_WORK/res_flat/resources.zip"
"$AAPT2" link \
    -I "$ANDROID_JAR" \
    --manifest "$APK_WORK/AndroidManifest.xml" \
    --min-sdk-version 29 \
    --target-sdk-version "$GTA4_ANDROID_API" \
    --version-code "$APK_VERSION_CODE" \
    --version-name "$APK_VERSION_NAME" \
    --java "$APK_WORK/gen_java" \
    --auto-add-overlay \
    -o "$APK_WORK/base.apk" \
    "$APK_WORK/res_flat/resources.zip"

# 4. Compile R.java and all Kotlin sources under android/app/src/main/java/com/gta4recomp/*.kt
echo "[3/6] Compiling Kotlin & Java sources (-> JVM 17 bytecode)..."
R_FILES="$(find "$APK_WORK/gen_java" -name '*.java' || true)"
if [[ -n "$R_FILES" ]]; then
    # shellcheck disable=SC2086
    "$JAVA_HOME/bin/javac" --release 17 -classpath "$ANDROID_JAR" -d "$APK_WORK/classes" $R_FILES
fi

KT_FILES=()
while IFS= read -r -d '' kf; do
    KT_FILES+=("$kf")
done < <(find "$REPO_ROOT/android/app/src/main/java/com/gta4recomp" -maxdepth 2 -name '*.kt' -print0 | sort -z)

if [[ "${#KT_FILES[@]}" -eq 0 ]]; then
    echo "[ERR] No Kotlin source files found!" >&2
    exit 1
fi
echo "    Kotlin sources (${#KT_FILES[@]}): ${KT_FILES[*]##*/}"

"$JAVA_HOME/bin/java" -Xmx2048m \
    -cp "$KOTLIN_LIB_DIR/*" \
    org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib \
    -jvm-target 17 \
    -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$APK_WORK/classes" \
    -d "$APK_WORK/classes" \
    "${KT_FILES[@]}"

# 5. Dex compiled classes + kotlin-stdlib via d8
echo "[4/6] Dexing app classes + kotlin-stdlib with d8 (--min-api 29)..."
CLASS_FILES=()
while IFS= read -r -d '' f; do
    CLASS_FILES+=("$f")
done < <(find "$APK_WORK/classes" -name '*.class' -print0)

if [[ "$BUILD_TYPE" == "release" ]]; then
    "$D8" --release --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
else
    "$D8" --debug --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
fi

# 6. Stage arm64-v8a .so libs and baked assets, zipalign, and sign
echo "[5/6] Packaging arm64-v8a .so libs + baked assets, zipaligning, and signing..."
LIBCPP_SHARED="$NDK_PREBUILT_DIR/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"

REUSE_SOURCE_SO=""
if [[ "$SKIP_NATIVE" -eq 1 ]]; then
    if [[ -s "$PRIMARY_SYMBOLS_SO" ]]; then
        REUSE_SOURCE_SO="$PRIMARY_SYMBOLS_SO"
    elif [[ -s "$SYMBOLS_DIR/libgta4recomp.so" ]]; then
        REUSE_SOURCE_SO="$SYMBOLS_DIR/libgta4recomp.so"
    else
        REUSE_SOURCE_SO="$CMAKE_DIR/libgta4recomp.so"
    fi
    cp -f "$REUSE_SOURCE_SO" "$ABI_DIR/libgta4recomp.so"
else
    cp -f "$CMAKE_DIR/libgta4recomp.so" "$ABI_DIR/libgta4recomp.so"
fi
cp -f "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so"     "$ABI_DIR/"
cp -f "$DEPS_DIR/sdl2/lib/libSDL2.so"          "$ABI_DIR/"
cp -f "$DEPS_DIR/openal-soft/lib/libopenal.so" "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                         "$ABI_DIR/"

has_bolt_elf_marker() {
    local cand="$1"
    [[ -s "$cand" ]] || return 1
    local shdrs
    shdrs="$("$READELF_BIN" -S "$cand" 2>/dev/null)" || return 1
    printf '%s\n' "$shdrs" | grep -Eq '\.(note\.bolt_info|bolt\.org\.(text|eh_frame))'
}

validate_bolt_so() {
    local cand="$1"
    [[ -s "$cand" ]] || return 1
    if ! has_bolt_elf_marker "$cand"; then
        echo "    [BOLT] Validation failed: missing .note.bolt_info / .bolt.org.* ELF sections in $cand"
        return 1
    fi
    local load_check
    load_check="$("$READELF_BIN" -l "$cand" | awk '
        $1=="LOAD" {
            align=$NF;
            if (align != "0x4000" && align != "0x10000" && align != "0x200000") bad=1;
            if ($0 ~ /W/ && $0 ~ /E/) bad=1;
        }
        /RWE/ { bad=1 }
        END { print (bad ? "BAD" : "OK") }
    ')"
    if [[ "$load_check" != "OK" ]]; then
        echo "    [BOLT] Validation failed: PT_LOAD align/RWX check ($load_check)"
        return 1
    fi
    local needed_cnt
    needed_cnt="$("$READELF_BIN" -d "$cand" | grep -c "(NEEDED)" || true)"
    if [[ "$needed_cnt" -lt 4 ]]; then
        echo "    [BOLT] Validation failed: DT_NEEDED count too low ($needed_cnt)"
        return 1
    fi
    if ! bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$cand"; then
        echo "    [BOLT] Validation failed: check_y700_arm64_isa.sh failed on $cand"
        return 1
    fi
    return 0
}

BOLT_OK=0
ARCHIVE_SYMBOLS_OUT="$PRIMARY_SYMBOLS_SO"

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    if [[ "$SKIP_NATIVE" -eq 1 && -n "$REUSE_SOURCE_SO" && -s "$REUSE_SOURCE_SO" ]] || \
       [[ -s "$PRIMARY_SYMBOLS_SO" && "$APK_VARIANT" == "y700VvlAudit" && ( ! -f "$CMAKE_DIR/libgta4recomp.so" || ! "$CMAKE_DIR/libgta4recomp.so" -nt "$PRIMARY_SYMBOLS_SO" ) ]]; then
        SRC_ARCHIVED="${REUSE_SOURCE_SO:-$PRIMARY_SYMBOLS_SO}"
        echo "    [REUSE] Reusing archived Release libgta4recomp.so ($SRC_ARCHIVED)..."
        cp -f "$SRC_ARCHIVED" "$ABI_DIR/libgta4recomp.so"
        if ! has_bolt_elf_marker "$ABI_DIR/libgta4recomp.so"; then
            BOLT_OK=0
            if [[ "$REQUIRE_BOLT" -eq 1 ]]; then
                echo "[ERR] GTA4_REQUIRE_BOLT=1 enforced, but reused binary '$SRC_ARCHIVED' is NOT BOLT-optimized (BOLT_OK=0)!" >&2
                exit 1
            fi
            bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$ABI_DIR/libgta4recomp.so"
        elif validate_bolt_so "$ABI_DIR/libgta4recomp.so"; then
            BOLT_OK=1
        elif [[ "$REQUIRE_BOLT" -eq 1 ]]; then
            echo "[ERR] GTA4_REQUIRE_BOLT=1 enforced, and reused binary '$SRC_ARCHIVED' failed BOLT validation (BOLT_OK=0)!" >&2
            exit 1
        fi
        if [[ "$SRC_ARCHIVED" != "$PRIMARY_SYMBOLS_SO" ]]; then
            cp -f "$SRC_ARCHIVED" "$PRIMARY_SYMBOLS_SO"
        fi
        "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
    else
        if [[ -f "$ABI_DIR/libgta4recomp.so" ]]; then
            bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$ABI_DIR/libgta4recomp.so"
        fi
        if [[ "$PGO_MODE_CUR" == "use" && "$CMAKE_ENABLE_BOLT" == "ON" && -x "$NDK_BIN/llvm-bolt" && -f "$PGO_PROFDATA" ]]; then
            FDATA_PATH="$WORK_ROOT/gta4_y700.fdata"
            BOLT_OUT="$WORK_ROOT/libgta4recomp.so.bolt"
            rm -f "$FDATA_PATH" "$BOLT_OUT"
            echo "    [BOLT] Generating .fdata from PGO profdata..."
            if python3 "$SCRIPT_DIR/gen_bolt_fdata_from_pgo.py" \
                --llvm-profdata "$NDK_BIN/llvm-profdata" \
                --llvm-nm "$NDK_BIN/llvm-nm" \
                --llvm-objdump "$NDK_BIN/llvm-objdump" \
                --profdata "$PGO_PROFDATA" \
                --so "$CMAKE_DIR/libgta4recomp.so" \
                --out "$FDATA_PATH"; then
                :
            else
                FDATA_RC=$?
                echo "    [BOLT] gen_bolt_fdata_from_pgo.py failed (rc=$FDATA_RC)" >&2
                if [[ "$REQUIRE_BOLT" -eq 1 ]]; then
                    echo "[ERR] GTA4_REQUIRE_BOLT=1: refusing to continue after .fdata generation failure." >&2
                    exit 1
                fi
            fi

            BOLT_SKIP='.*\.cold\..*,__CortexA53843419_.*,ff_tx_fft_.*'
            if [[ -s "$FDATA_PATH" ]]; then
                echo "    [BOLT] Running llvm-bolt (pass 1: --no-threads --lite=1 split-functions + split-all-cold + ext-tsp + cdsort + icf=1)..."
                if "$NDK_BIN/llvm-bolt" "$CMAKE_DIR/libgta4recomp.so" -o "$BOLT_OUT" \
                    --no-threads \
                    --lite=1 \
                    --skip-funcs="$BOLT_SKIP" \
                    --data="$FDATA_PATH" \
                    --reorder-blocks=ext-tsp \
                    --reorder-functions=cdsort \
                    --split-functions \
                    --split-all-cold \
                    --icf=1 \
                    --no-huge-pages \
                    --align-text=16384 \
                    --use-gnu-stack > "$WORK_ROOT/bolt_pass1.log" 2>&1 && validate_bolt_so "$BOLT_OUT"; then
                    grep -E "BOLT-INFO:.*(functions in the binary|basic block reordering|LoopInversionPass|ICF folded|setting __hot_)" "$WORK_ROOT/bolt_pass1.log" || true
                    echo "    [BOLT] Pass 1 (split) SUCCEEDED & validated!"
                    BOLT_OK=1
                else
                    echo "    [BOLT] Pass 1 failed; tail of bolt_pass1.log:"
                    tail -n 15 "$WORK_ROOT/bolt_pass1.log" || true
                    echo "    [BOLT] Falling back to pass 2 (--no-threads --lite=1 non-split: ext-tsp + cdsort + icf=1)..."
                    if "$NDK_BIN/llvm-bolt" "$CMAKE_DIR/libgta4recomp.so" -o "$BOLT_OUT" \
                        --no-threads \
                        --lite=1 \
                        --skip-funcs="$BOLT_SKIP" \
                        --data="$FDATA_PATH" \
                        --reorder-blocks=ext-tsp \
                        --reorder-functions=cdsort \
                        --icf=1 \
                        --no-huge-pages \
                        --align-text=16384 \
                        --use-gnu-stack > "$WORK_ROOT/bolt_pass2.log" 2>&1 && validate_bolt_so "$BOLT_OUT"; then
                        grep -E "BOLT-INFO:.*(functions in the binary|basic block reordering|LoopInversionPass|ICF folded|setting __hot_)" "$WORK_ROOT/bolt_pass2.log" || true
                        echo "    [BOLT] Pass 2 (non-split) SUCCEEDED & validated!"
                        BOLT_OK=1
                    else
                        echo "    [BOLT] Pass 2 failed; tail of bolt_pass2.log:"
                        tail -n 15 "$WORK_ROOT/bolt_pass2.log" || true
                    fi
                fi
            fi

            if [[ "$BOLT_OK" -eq 1 ]]; then
                cp -f "$BOLT_OUT" "$ABI_DIR/libgta4recomp.so"
                echo "    [BOLT] Staged BOLT-optimized libgta4recomp.so (size=$(gta4_stat_bytes "$ABI_DIR/libgta4recomp.so") bytes)"
            elif [[ "$REQUIRE_BOLT" -eq 1 ]]; then
                echo "[ERR] GTA4_REQUIRE_BOLT=1 enforced, and llvm-bolt failed (BOLT_OK=0); refusing silent fallback!" >&2
                exit 1
            else
                echo "    [BOLT] [WARN] Keeping un-BOLTed PGO+ThinLTO+cdsort libgta4recomp.so"
            fi
        fi

        if [[ "$REQUIRE_BOLT" -eq 1 && "$BOLT_OK" -ne 1 ]]; then
            echo "[ERR] GTA4_REQUIRE_BOLT=1 enforced, but BOLT did not execute or succeed (BOLT_OK=$BOLT_OK)!" >&2
            exit 1
        fi

        echo "    Archiving unstripped libgta4recomp.so -> $PRIMARY_SYMBOLS_SO..."
        cp -f "$ABI_DIR/libgta4recomp.so" "$PRIMARY_SYMBOLS_SO"
        if [[ "$OUT_APK" == "$BUILD_ROOT/gta4-recomp-y700.apk" && "$PRIMARY_SYMBOLS_SO" != "$SYMBOLS_DIR/libgta4recomp.so" ]]; then
            cp -f "$ABI_DIR/libgta4recomp.so" "$SYMBOLS_DIR/libgta4recomp.so"
        fi
        if [[ -n "$APK_TAG" && "$PRIMARY_SYMBOLS_SO" == "$SYMBOLS_DIR/libgta4recomp.so" ]]; then
            cp -f "$ABI_DIR/libgta4recomp.so" "$SYMBOLS_DIR/libgta4recomp-${APK_TAG}.so"
        fi

        echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
        "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so

        if [[ "$BOLT_OK" -eq 1 ]]; then
            echo "    [BOLT] Re-validating post-strip libgta4recomp.so..."
            if validate_bolt_so "$ABI_DIR/libgta4recomp.so"; then
                echo "    [BOLT] Post-strip validation PASS!"
            else
                echo "[ERR] Post-strip BOLT libgta4recomp.so failed validation!" >&2
                exit 1
            fi
        fi
    fi

    if [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
        echo "    Staging prebuilt Khronos VVL layer (unstripped): $(basename "$VVL_PREBUILT_SO")..."
        cp -f "$VVL_PREBUILT_SO" "$ABI_DIR/libVkLayer_khronos_validation.so"
    fi
else
    if [[ "$REQUIRE_BOLT" -eq 1 ]]; then
        echo "[ERR] GTA4_REQUIRE_BOLT=1 cannot be satisfied without release strip/BOLT pipeline (BOLT_OK=0)." >&2
        exit 1
    fi
    echo "    Archiving debug/unstripped libgta4recomp.so -> $PRIMARY_SYMBOLS_SO..."
    cp -f "$ABI_DIR/libgta4recomp.so" "$PRIMARY_SYMBOLS_SO"
fi

if [[ -n "${GTA4_EXP_QNN_JNI_DIR:-}" && -d "${GTA4_EXP_QNN_JNI_DIR}/arm64-v8a" ]]; then
    echo "    Staging opt-in E05 QNN HTP v81 runtime libs from ${GTA4_EXP_QNN_JNI_DIR}/arm64-v8a..."
    for qso in "${GTA4_EXP_QNN_JNI_DIR}/arm64-v8a"/libQnn*.so; do
        if [[ -f "$qso" ]]; then
            cp -f "$qso" "$ABI_DIR/$(basename "$qso")"
        fi
    done
fi

echo "--- Verifying ELF64 AArch64 headers, DT_NEEDED, and Y700 ISA (SVE/MOPS/CSSC) on all staged lib/arm64-v8a/*.so ---"
DXVK_NEEDED_CNT="$("$READELF_BIN" -d "$ABI_DIR/libgta4recomp.so" | grep -c "libdxvk_d3d9.so" || true)"
echo "  libgta4recomp.so DT_NEEDED libdxvk_d3d9.so count=$DXVK_NEEDED_CNT"
if [[ "$DXVK_NEEDED_CNT" -ne 0 ]]; then
    echo "[ERR] libgta4recomp.so must NOT link libdxvk_d3d9.so as DT_NEEDED (found $DXVK_NEEDED_CNT)" >&2
    exit 1
fi
for so_file in "$ABI_DIR"/*.so; do
    mach="$("$READELF_BIN" -h "$so_file" | grep "Machine:" | sed 's/^[[:space:]]*//')"
    if [[ "$mach" != *"AArch64"* ]]; then
        echo "[ERR] Non-AArch64 shared library: $so_file ($mach)" >&2
        exit 1
    fi
    bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$so_file"
    echo "  $(basename "$so_file"): $mach ($(gta4_stat_bytes "$so_file") bytes)"
done

python3 - "$APK_WORK/base.apk" "$APK_WORK/dex" "$ABI_DIR" "$ASSETS_DIR" "$APK_WORK/unaligned.apk" "$REPO_ROOT/THIRD_PARTY_NOTICES.md" <<'PY'
import sys, zipfile
from pathlib import Path

base_apk     = Path(sys.argv[1])
dex_dir      = Path(sys.argv[2])
abi_dir      = Path(sys.argv[3])
assets_dir   = Path(sys.argv[4])
out_apk      = Path(sys.argv[5])
notices_path = Path(sys.argv[6])

with zipfile.ZipFile(base_apk, "r") as zin, \
     zipfile.ZipFile(out_apk, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
    for item in zin.infolist():
        data = zin.read(item.filename)
        if item.filename == "resources.arsc":
            zi = zipfile.ZipInfo(item.filename)
            zi.compress_type = zipfile.ZIP_STORED
            zout.writestr(zi, data)
        else:
            zout.writestr(item, data)

    for dex in sorted(dex_dir.glob("*.dex")):
        zout.write(dex, dex.name, compress_type=zipfile.ZIP_DEFLATED)

    for so in sorted(abi_dir.glob("*.so")):
        zout.write(so, f"lib/arm64-v8a/{so.name}", compress_type=zipfile.ZIP_DEFLATED)

    for pak_name in ("rp6_fonts.pak", "rp6_font_metrics.bin", "rp6_buttons.pak"):
        p = assets_dir / pak_name
        zout.write(p, f"assets/{pak_name}", compress_type=zipfile.ZIP_DEFLATED)

    zout.write(notices_path, "assets/THIRD_PARTY_NOTICES.md", compress_type=zipfile.ZIP_DEFLATED)
PY

"$ZIPALIGN" -f -p 4 "$APK_WORK/unaligned.apk" "$APK_WORK/aligned.apk"

if [[ "$BUILD_TYPE" != "release" ]]; then
    KEYSTORE="$HOME/.android/debug.keystore"
    KEY_ALIAS="androiddebugkey"
    export GTA4_KEYSTORE_PASS="android"
    export GTA4_KEY_PASS="android"
    mkdir -p "$(dirname "$KEYSTORE")"
    if [[ ! -f "$KEYSTORE" ]]; then
        "$JAVA_HOME/bin/keytool" -genkeypair -v \
            -keystore "$KEYSTORE" \
            -storepass:env GTA4_KEYSTORE_PASS \
            -alias "$KEY_ALIAS" \
            -keypass:env GTA4_KEY_PASS \
            -keyalg RSA \
            -keysize 2048 \
            -validity 10000 \
            -dname "CN=GTA4-Recomp Debug,O=Android,C=US"
    fi
fi

"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias "$KEY_ALIAS" \
    --ks-pass env:GTA4_KEYSTORE_PASS \
    --key-pass env:GTA4_KEY_PASS \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --v3-signing-enabled true \
    --v4-signing-enabled false \
    --out "$OUT_APK" \
    "$APK_WORK/aligned.apk"
rm -f "${OUT_APK}.idsig"

# Clean up any accidental intermediate .data / .dat / .bin files under build/android_arm64/
if [[ -d "$BUILD_ROOT" ]]; then
    STRAY_BIN_DATA="$(find "$BUILD_ROOT" \( -name '*.data' -o -name '*.dat' -o -name '*.bin' \) -print -quit 2>/dev/null || true)"
    if [[ -n "$STRAY_BIN_DATA" ]]; then
        echo "[ERR] Forbidden .data/.dat/.bin file found inside $BUILD_ROOT: $STRAY_BIN_DATA" >&2
        exit 1
    fi
fi

# 7. Verify APK contents, badging, and signatures
echo ""
echo "[6/6] Verifying $OUT_APK..."
REQUIRED_ENTRIES=(
    "AndroidManifest.xml"
    "classes.dex"
    "lib/arm64-v8a/libgta4recomp.so"
    "lib/arm64-v8a/libdxvk_d3d9.so"
    "lib/arm64-v8a/libSDL2.so"
    "lib/arm64-v8a/libopenal.so"
    "lib/arm64-v8a/libc++_shared.so"
    "assets/rp6_fonts.pak"
    "assets/rp6_font_metrics.bin"
    "assets/rp6_buttons.pak"
    "assets/THIRD_PARTY_NOTICES.md"
)

APK_ENTRIES="$(unzip -Z1 "$OUT_APK")"
for entry in "${REQUIRED_ENTRIES[@]}"; do
    if ! printf '%s\n' "$APK_ENTRIES" | grep -Fxq "$entry"; then
        echo "[ERR] Missing expected APK entry: $entry" >&2
        exit 1
    fi
done

VVL_APK_ENTRY="lib/arm64-v8a/libVkLayer_khronos_validation.so"
if [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
    if ! printf '%s\n' "$APK_ENTRIES" | grep -Fxq "$VVL_APK_ENTRY"; then
        echo "[ERR] y700VvlAudit APK missing $VVL_APK_ENTRY" >&2
        exit 1
    fi
else
    if printf '%s\n' "$APK_ENTRIES" | grep -Fxq "$VVL_APK_ENTRY"; then
        echo "[ERR] y700Prod APK must NOT bundle $VVL_APK_ENTRY" >&2
        exit 1
    fi
fi

APK_LIST="$(unzip -l "$OUT_APK")"
echo "--- Verified APK entries ---"
printf '%s\n' "$APK_LIST" | grep -E "AndroidManifest\.xml|resources\.arsc|classes[0-9]*\.dex|lib/arm64-v8a/|assets/"

echo ""
echo "--- aapt2 dump badging ---"
BADGING="$("$AAPT2" dump badging "$OUT_APK")"
printf '%s\n' "$BADGING" | head -n 15
if ! printf '%s\n' "$BADGING" | grep -Fq "versionCode='${APK_VERSION_CODE}'"; then
    echo "[ERR] Built APK versionCode mismatch (expected ${APK_VERSION_CODE})" >&2
    exit 1
fi
if ! printf '%s\n' "$BADGING" | grep -Fq "versionName='${APK_VERSION_NAME}'"; then
    echo "[ERR] Built APK versionName mismatch (expected ${APK_VERSION_NAME})" >&2
    exit 1
fi
if [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
    if ! printf '%s\n' "$BADGING" | grep -Fq "application-debuggable"; then
        echo "[ERR] y700VvlAudit APK must have android:debuggable=true" >&2
        exit 1
    fi
elif [[ "$BUILD_TYPE" == "release" ]]; then
    if printf '%s\n' "$BADGING" | grep -Fq "application-debuggable"; then
        echo "[ERR] y700Prod Release APK must NOT have android:debuggable=true" >&2
        exit 1
    fi
fi

echo ""
echo "--- apksigner verify ---"
"$APKSIGNER" verify --verbose "$OUT_APK"

echo ""
ls -lh "$OUT_APK" "$ARCHIVE_SYMBOLS_OUT"
echo "APK exact size: $(gta4_stat_bytes "$OUT_APK") bytes"
echo "libgta4recomp.so archived symbols: $(gta4_stat_bytes "$ARCHIVE_SYMBOLS_OUT") bytes ($ARCHIVE_SYMBOLS_OUT)"
echo "libgta4recomp.so stripped size:    $(gta4_stat_bytes "$ABI_DIR/libgta4recomp.so") bytes"
echo "BOLT_OK: $BOLT_OK (REQUIRE_BOLT=$REQUIRE_BOLT)"

if [[ "$DO_DEPLOY" -eq 1 ]]; then
    echo ""
    echo "=== Running deploy_y700.sh (--deploy) ==="
    if [[ "${#DEPLOY_ARGS[@]}" -gt 0 ]]; then
        bash "$SCRIPT_DIR/deploy_y700.sh" --apk "$OUT_APK" "${DEPLOY_ARGS[@]}"
    else
        bash "$SCRIPT_DIR/deploy_y700.sh" --apk "$OUT_APK"
    fi
fi
