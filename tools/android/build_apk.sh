#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# End-to-end reproducible offline Android ARM64 APK builder for gta4-recomp
# (Lenovo Legion Y700 Gen5: SM8850P / Adreno 840 / arm64-v8a / Android 16 / API 29+).
# Works natively on both macOS (Apple Silicon) and Linux/WSL2.
#
# Usage:
#   ./tools/android/build_apk.sh [--deploy] [--push-byog] [--debug] [--turnip] [--no-tail]
#
# Output:
#   build/android_arm64/gta4-recomp-y700.apk       (when GTA4_BUILD_TYPE=release, default)
#   build/android_arm64/gta4-recomp-y700-debug.apk (when --debug / GTA4_BUILD_TYPE=debug)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

BUILD_TYPE="${GTA4_BUILD_TYPE:-release}"
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-ON}"
GTA4_USE_TURNIP="${GTA4_USE_TURNIP:-0}"
OUT_APK_OVERRIDE=""
DO_DEPLOY=0
DEPLOY_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --deploy)    DO_DEPLOY=1; shift ;;
        --debug)     BUILD_TYPE="debug"; shift ;;
        --release)   BUILD_TYPE="release"; shift ;;
        --turnip)    GTA4_USE_TURNIP=1; shift ;;
        --no-turnip) GTA4_USE_TURNIP=0; shift ;;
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
            echo "Usage: $0 [--deploy] [--serial <id>] [--debug|--release] [--out <apk_path>] [--turnip|--no-turnip] [--push-byog] [--skip-launch] [--no-tail]"
            exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            exit 2 ;;
    esac
done

KEYSTORE=""
KEY_ALIAS=""
if [[ "$BUILD_TYPE" == "release" ]]; then
    KEYSTORE="${GTA4_KEYSTORE_PATH:-}"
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
DRIVERS_DIR="$BUILD_ROOT/drivers"
ASSETS_DIR="$REPO_ROOT/build/assets"

WORK_ROOT="${GTA4_ANDROID_WORK:-/tmp/gta4_android_build}"
CMAKE_DIR="$WORK_ROOT/cmake_arm64"
APK_WORK="$WORK_ROOT/apk_work"

if [[ "$BUILD_TYPE" == "release" ]]; then
    OUT_APK="$BUILD_ROOT/gta4-recomp-y700.apk"
    CMAKE_BUILD_TYPE="Release"
else
    OUT_APK="$BUILD_ROOT/gta4-recomp-y700-debug.apk"
    CMAKE_BUILD_TYPE="RelWithDebInfo"
fi
if [[ -n "$OUT_APK_OVERRIDE" ]]; then
    OUT_APK="$OUT_APK_OVERRIDE"
fi
mkdir -p "$(dirname "$OUT_APK")"
JOBS="${GTA4_JOBS}"

for req in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR" "$READELF_BIN"; do
    if [[ ! -e "$req" ]]; then
        echo "[ERR] Required Android SDK/NDK tool missing: $req" >&2
        exit 1
    fi
done
if [[ -z "${JAVA_HOME:-}" || ! -x "$JAVA_HOME/bin/java" || ! -x "$JAVA_HOME/bin/javac" ]]; then
    echo "[ERR] Valid JDK (java + javac) not found; set JAVA_HOME." >&2
    exit 1
fi
if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    echo "[ERR] Kotlin compiler / stdlib JARs not found (checked Studio kotlinc, Homebrew kotlin, Gradle cache)." >&2
    exit 1
fi

echo "=== gta4-recomp Android ARM64 Full-Stack APK Build ==="
echo "Host OS:      $GTA4_HOST_OS ($NDK_HOST_TAG)"
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME (API $GTA4_ANDROID_API, build-tools $GTA4_BUILD_TOOLS_VER)"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $KOTLIN_COMPILER_JAR"
echo "Turnip Mode:  $GTA4_USE_TURNIP (0=stock Adreno 840 Vulkan 1.4)"
echo "WorkDir:      $WORK_ROOT"
echo "Jobs:         $JOBS"
echo ""

# 1. Verify prebuilt ARM64 dependencies and baked clean-room assets
LIFTED_ARCHIVE="$BUILD_ROOT/libgta4_lifted_arm64.a"
LIFTED_STAMP="$BUILD_ROOT/libgta4_lifted_arm64.a.stamp"
PGO_MODE_CUR="${GTA4_PGO_MODE:-off}"
PGO_DATA_SHA="none"
if [[ -n "${GTA4_PGO_PROFDATA:-}" && -f "${GTA4_PGO_PROFDATA}" ]]; then
    PGO_DATA_SHA="$(shasum -a 256 "${GTA4_PGO_PROFDATA}" | awk '{print $1}')"
fi
WANT_STAMP="PGO_MODE=${PGO_MODE_CUR}|PROFDATA_SHA=${PGO_DATA_SHA}|THINLTO=${GTA4_ENABLE_THINLTO:-1}|ARCH=${GTA4_ARCH_FLAGS:-default}"
CUR_STAMP=""
if [[ -f "$LIFTED_STAMP" ]]; then
    CUR_STAMP="$(cat "$LIFTED_STAMP")"
fi
LIFTED_STALE=0
if [[ -f "$LIFTED_ARCHIVE" ]]; then
    if [[ -n "$(find "$REPO_ROOT/generated/chunks" "$REPO_ROOT/runtime/core" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$LIFTED_ARCHIVE" -print -quit 2>/dev/null)" ]]; then
        LIFTED_STALE=1
    fi
fi
if [[ ! -f "$LIFTED_ARCHIVE" || "$CUR_STAMP" != "$WANT_STAMP" || "$LIFTED_STALE" -eq 1 ]]; then
    echo "[INFO] Rebuilding libgta4_lifted_arm64.a (stamp='${CUR_STAMP:-none}' -> '$WANT_STAMP', stale=$LIFTED_STALE)..."
    bash "$SCRIPT_DIR/build_android_arm64.sh"
    printf '%s\n' "$WANT_STAMP" > "$LIFTED_STAMP"
fi
if [[ "$GTA4_USE_TURNIP" == "1" && ! -f "$DRIVERS_DIR/Turnip_v25.3.0_R11.zip" ]]; then
    echo "[INFO] Turnip drivers missing; running fetch_turnip_drivers.sh..."
    bash "$SCRIPT_DIR/fetch_turnip_drivers.sh"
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
)
if [[ "$GTA4_USE_TURNIP" == "1" ]]; then
    REQ_DEPS+=("$DEPS_DIR/libadrenotools/CMakeLists.txt")
fi
for dep in "${REQ_DEPS[@]}"; do
    if [[ ! -f "$dep" ]]; then
        echo "[ERR] Missing required ARM64 dependency or baked asset: $dep" >&2
        exit 1
    fi
done

# 2. Build libgta4recomp.so via NDK CMake+Ninja
echo "[1/6] Building libgta4recomp.so (ThinLTO=$ENABLE_THINLTO, type=$CMAKE_BUILD_TYPE, turnip=$GTA4_USE_TURNIP)..."
mkdir -p "$WORK_ROOT"

CMAKE_ENABLE_BOLT="ON"
if [[ "${GTA4_ENABLE_BOLT:-1}" == "0" || "${GTA4_ENABLE_BOLT:-1}" == "OFF" ]]; then
    CMAKE_ENABLE_BOLT="OFF"
fi

CMAKE_ARGS=(
    -G Ninja
    -S "$REPO_ROOT/android/app/src/main/cpp"
    -B "$CMAKE_DIR"
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake"
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE"
    -DANDROID_ABI=arm64-v8a
    -DANDROID_PLATFORM=android-29
    -DANDROID_STL=c++_shared
    -DGTA4_LINK_RUNTIME=ON
    -DGTA4_LINK_LIFTED_ARCHIVE=ON
    -DGTA4_ENABLE_SDL2=ON
    -DGTA4_ENABLE_OPENAL=ON
    -DGTA4_ENABLE_DXVK_NATIVE=ON
    -DGTA4_ENABLE_FFMPEG=ON
    -DGTA4_ENABLE_ZLIB_NG=ON
    -DGTA4_ENABLE_THINLTO="$ENABLE_THINLTO"
    -DGTA4_ARM64_ISA_FLAGS="${GTA4_ARM64_ISA_FLAGS:--march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4}"
    -DGTA4_PGO_MODE="${GTA4_PGO_MODE:-}"
    -DGTA4_PGO_PROFDATA="${GTA4_PGO_PROFDATA:-}"
    -DGTA4_ENABLE_BOLT="$CMAKE_ENABLE_BOLT"
)
if [[ "$GTA4_USE_TURNIP" == "1" ]]; then
    CMAKE_ARGS+=(-DGTA4_ENABLE_ADRENOTOOLS=ON)
else
    CMAKE_ARGS+=(-DGTA4_ENABLE_ADRENOTOOLS=OFF -DGTA4_ADRENOTOOLS_DIR=)
fi

cmake "${CMAKE_ARGS[@]}"
cmake --build "$CMAKE_DIR" -j "$JOBS"

# 3. Compile Android resources and link manifest via aapt2
echo "[2/6] Compiling resources & AndroidManifest.xml with aapt2..."
rm -rf "$APK_WORK"
mkdir -p "$APK_WORK/res_flat" "$APK_WORK/gen_java" "$APK_WORK/classes" "$APK_WORK/dex" "$APK_WORK/stage/lib/arm64-v8a"

python3 - "$REPO_ROOT/android/app/src/main/AndroidManifest.xml" "$APK_WORK/AndroidManifest.xml" <<'PY'
import sys
from pathlib import Path
src, dst = Path(sys.argv[1]), Path(sys.argv[2])
text = src.read_text(encoding="utf-8")
if 'package="' not in text:
    text = text.replace('<manifest ', '<manifest package="com.gta4recomp" ', 1)
dst.write_text(text, encoding="utf-8")
PY

"$AAPT2" compile --dir "$REPO_ROOT/android/app/src/main/res" -o "$APK_WORK/res_flat/resources.zip"
"$AAPT2" link \
    -I "$ANDROID_JAR" \
    --manifest "$APK_WORK/AndroidManifest.xml" \
    --min-sdk-version 29 \
    --target-sdk-version "$GTA4_ANDROID_API" \
    --version-code 2 \
    --version-name "2.1-phaseA-vault" \
    --java "$APK_WORK/gen_java" \
    --auto-add-overlay \
    -o "$APK_WORK/base.apk" \
    "$APK_WORK/res_flat/resources.zip"

# 4. Compile R.java and all Kotlin sources under android/app/src/main/java/com/gta4recomp/*.kt
echo "[3/6] Compiling Kotlin & Java sources (-> JVM 17 bytecode)..."
R_FILES="$(find "$APK_WORK/gen_java" -name '*.java' || true)"
if [[ -n "$R_FILES" ]]; then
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

# 6. Stage arm64-v8a .so libs, baked assets (and optional Turnip drivers), zipalign, and sign
echo "[5/6] Packaging arm64-v8a .so libs + baked assets, zipaligning, and signing..."
LIBCPP_SHARED="$NDK_PREBUILT_DIR/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"

cp -f "$CMAKE_DIR/libgta4recomp.so"            "$ABI_DIR/"
cp -f "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so"     "$ABI_DIR/"
cp -f "$DEPS_DIR/sdl2/lib/libSDL2.so"          "$ABI_DIR/"
cp -f "$DEPS_DIR/openal-soft/lib/libopenal.so" "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                         "$ABI_DIR/"

if [[ "$GTA4_USE_TURNIP" == "1" ]]; then
    cp -f "$CMAKE_DIR/libadrenotools/src/hook/libhook_impl.so"          "$ABI_DIR/"
    cp -f "$CMAKE_DIR/libadrenotools/src/hook/libmain_hook.so"          "$ABI_DIR/"
    cp -f "$CMAKE_DIR/libadrenotools/src/hook/libgsl_alloc_hook.so"     "$ABI_DIR/"
    cp -f "$CMAKE_DIR/libadrenotools/src/hook/libfile_redirect_hook.so" "$ABI_DIR/"
fi

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    if [[ -x "$NDK_BIN/llvm-objdump" && -f "$CMAKE_DIR/libgta4recomp.so" ]]; then
        SVE_CNT="$("$NDK_BIN/llvm-objdump" -d "$CMAKE_DIR/libgta4recomp.so" 2>/dev/null | grep -cE '\bz[0-9]+\.' || true)"
        echo "    Final linked libgta4recomp.so SVE_TOTAL=$SVE_CNT"
        if [[ "$SVE_CNT" -ne 0 ]]; then
            echo "[ERR] Non-zero SVE count in libgta4recomp.so: $SVE_CNT" >&2
            exit 1
        fi
    fi

    if [[ "${GTA4_PGO_MODE:-}" == "use" && "$CMAKE_ENABLE_BOLT" == "ON" && -x "$NDK_BIN/llvm-bolt" && -f "${GTA4_PGO_PROFDATA:-}" ]]; then
        FDATA_PATH="$WORK_ROOT/gta4_y700.fdata"
        BOLT_OUT="$WORK_ROOT/libgta4recomp.so.bolt"
        echo "    [BOLT] Generating .fdata from PGO profdata..."
        python3 "$SCRIPT_DIR/gen_bolt_fdata_from_pgo.py" \
            --llvm-profdata "$NDK_BIN/llvm-profdata" \
            --llvm-nm "$NDK_BIN/llvm-nm" \
            --llvm-objdump "$NDK_BIN/llvm-objdump" \
            --profdata "$GTA4_PGO_PROFDATA" \
            --so "$CMAKE_DIR/libgta4recomp.so" \
            --out "$FDATA_PATH"

        validate_bolt_so() {
            local cand="$1"
            [[ -s "$cand" ]] || return 1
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
            local bolt_sve
            bolt_sve="$("$NDK_BIN/llvm-objdump" -d "$cand" 2>/dev/null | grep -cE '\bz[0-9]+\.' || true)"
            if [[ "$bolt_sve" -ne 0 ]]; then
                echo "    [BOLT] Validation failed: SVE_TOTAL=$bolt_sve"
                return 1
            fi
            return 0
        }

        BOLT_OK=0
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
        else
            echo "    [BOLT] [WARN] Keeping un-BOLTed PGO+ThinLTO+cdsort libgta4recomp.so"
        fi
    fi

    echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
    "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so

    if [[ "${GTA4_PGO_MODE:-}" == "use" && "$CMAKE_ENABLE_BOLT" == "ON" && "${BOLT_OK:-0}" -eq 1 ]]; then
        echo "    [BOLT] Re-validating post-strip libgta4recomp.so..."
        if validate_bolt_so "$ABI_DIR/libgta4recomp.so"; then
            echo "    [BOLT] Post-strip validation PASS!"
        else
            echo "[ERR] Post-strip BOLT libgta4recomp.so failed validation!" >&2
            exit 1
        fi
    fi
fi

echo "--- Verifying ELF64 AArch64 headers, DT_NEEDED, and SVE_TOTAL==0 on all staged lib/arm64-v8a/*.so ---"
DXVK_NEEDED_CNT="$("$READELF_BIN" -d "$ABI_DIR/libgta4recomp.so" | grep -c "libdxvk_d3d9.so" || true)"
echo "  libgta4recomp.so DT_NEEDED libdxvk_d3d9.so count=$DXVK_NEEDED_CNT"
if [[ "$DXVK_NEEDED_CNT" -ne 0 ]]; then
    echo "[ERR] libgta4recomp.so must NOT link libdxvk_d3d9.so as DT_NEEDED (found $DXVK_NEEDED_CNT)" >&2
    exit 1
fi
for so_file in "$ABI_DIR"/*.so; do
    mach="$("$READELF_BIN" -h "$so_file" | grep "Machine:" | sed 's/^[[:space:]]*//')"
    sve_so="N/A"
    if [[ -x "$NDK_BIN/llvm-objdump" ]]; then
        sve_so="$("$NDK_BIN/llvm-objdump" -d "$so_file" 2>/dev/null | grep -cE '\bz[0-9]+\.' || true)"
        if [[ "$sve_so" -ne 0 ]]; then
            echo "[ERR] Non-zero SVE count in $(basename "$so_file"): $sve_so" >&2
            exit 1
        fi
    fi
    echo "  $(basename "$so_file"): $mach ($(gta4_stat_bytes "$so_file") bytes, SVE_TOTAL=$sve_so)"
    if [[ "$mach" != *"AArch64"* ]]; then
        echo "[ERR] Non-AArch64 shared library: $so_file" >&2
        exit 1
    fi
done

DRIVERS_ARG=""
if [[ "$GTA4_USE_TURNIP" == "1" ]]; then
    DRIVERS_ARG="$DRIVERS_DIR"
fi

python3 - "$APK_WORK/base.apk" "$APK_WORK/dex" "$ABI_DIR" "$DRIVERS_ARG" "$ASSETS_DIR" "$APK_WORK/unaligned.apk" <<'PY'
import sys, zipfile
from pathlib import Path

base_apk    = Path(sys.argv[1])
dex_dir     = Path(sys.argv[2])
abi_dir     = Path(sys.argv[3])
drivers_dir = Path(sys.argv[4]) if sys.argv[4] else None
assets_dir  = Path(sys.argv[5])
out_apk     = Path(sys.argv[6])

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

    if drivers_dir is not None and drivers_dir.is_dir():
        for drv_zip in sorted(drivers_dir.glob("Turnip_*.zip")):
            zout.write(drv_zip, f"assets/drivers/{drv_zip.name}", compress_type=zipfile.ZIP_STORED)

    for pak_name in ("rp6_fonts.pak", "rp6_font_metrics.bin", "rp6_buttons.pak"):
        p = assets_dir / pak_name
        zout.write(p, f"assets/{pak_name}", compress_type=zipfile.ZIP_DEFLATED)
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
    --out "$OUT_APK" \
    "$APK_WORK/aligned.apk"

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
)
if [[ "$GTA4_USE_TURNIP" == "1" ]]; then
    REQUIRED_ENTRIES+=(
        "lib/arm64-v8a/libhook_impl.so"
        "lib/arm64-v8a/libmain_hook.so"
        "lib/arm64-v8a/libgsl_alloc_hook.so"
        "lib/arm64-v8a/libfile_redirect_hook.so"
        "assets/drivers/Turnip_v25.3.0_R11.zip"
    )
fi

APK_LIST="$(unzip -l "$OUT_APK")"
for entry in "${REQUIRED_ENTRIES[@]}"; do
    if ! printf '%s\n' "$APK_LIST" | grep -q "[[:space:]]${entry}$"; then
        echo "[ERR] Missing expected APK entry: $entry" >&2
        exit 1
    fi
done

echo "--- Verified APK entries ---"
printf '%s\n' "$APK_LIST" | grep -E "AndroidManifest\.xml|resources\.arsc|classes[0-9]*\.dex|lib/arm64-v8a/|assets/"

echo ""
echo "--- aapt2 dump badging ---"
BADGING="$("$AAPT2" dump badging "$OUT_APK")"
printf '%s\n' "$BADGING" | head -n 15 || true

echo ""
echo "--- apksigner verify ---"
"$APKSIGNER" verify --verbose "$OUT_APK"

echo ""
ls -lh "$OUT_APK" "$CMAKE_DIR/libgta4recomp.so"
echo "APK exact size: $(gta4_stat_bytes "$OUT_APK") bytes"
echo "libgta4recomp.so unstripped size: $(gta4_stat_bytes "$CMAKE_DIR/libgta4recomp.so") bytes"
echo "libgta4recomp.so stripped size:   $(gta4_stat_bytes "$ABI_DIR/libgta4recomp.so") bytes"

if [[ "$DO_DEPLOY" -eq 1 ]]; then
    echo ""
    echo "=== Running deploy_y700.sh (--deploy) ==="
    bash "$SCRIPT_DIR/deploy_y700.sh" --apk "$OUT_APK" "${DEPLOY_ARGS[@]}"
fi
