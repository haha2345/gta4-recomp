#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# End-to-end reproducible offline Android ARM64 APK builder for gta4-recomp
# (Lenovo Legion Y700 Gen5: SM8850P / Adreno 840 / arm64-v8a / Android 16 / API 29+).
# Works natively on both macOS (Apple Silicon) and Linux/WSL2.
#
# Usage:
#   ./tools/android/build_apk.sh [--variant <y700Prod|y700VvlAudit>] [--deploy] [--push-byog] [--debug] [--out <apk_path>] [--no-tail]
#
# Output:
#   build/android_arm64/gta4-recomp-y700.apk           (y700Prod release, default)
#   build/android_arm64/gta4-recomp-y700-vvl-audit.apk (y700VvlAudit: Release .so + Khronos VVL .so + debuggable=true + release keystore)
#   build/android_arm64/gta4-recomp-y700-debug.apk     (when --debug / GTA4_BUILD_TYPE=debug)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

BUILD_TYPE="${GTA4_BUILD_TYPE:-release}"
APK_VARIANT="${GTA4_APK_VARIANT:-y700Prod}"
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-ON}"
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
            echo "Usage: $0 [--variant <y700Prod|y700VvlAudit>] [--skip-native] [--deploy] [--serial <id>] [--debug|--release] [--out <apk_path>] [--push-byog] [--skip-launch] [--no-tail]"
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
ASSETS_DIR="$REPO_ROOT/build/assets"

WORK_ROOT="${GTA4_ANDROID_WORK:-/tmp/gta4_android_build}"
CMAKE_DIR="$WORK_ROOT/cmake_arm64"
APK_WORK="$WORK_ROOT/apk_work"

if [[ "$BUILD_TYPE" == "release" ]]; then
    if [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700-vvl-audit.apk"
    else
        OUT_APK="$BUILD_ROOT/gta4-recomp-y700.apk"
    fi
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
echo "Variant:      $APK_VARIANT ($BUILD_TYPE)"
echo "Host OS:      $GTA4_HOST_OS ($NDK_HOST_TAG)"
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME (API $GTA4_ANDROID_API, build-tools $GTA4_BUILD_TOOLS_VER)"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $KOTLIN_COMPILER_JAR"
echo "GPU Driver:   stock Adreno 840 Vulkan 1.4 (Turnip retired under DEC-11)"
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
SYMBOLS_DIR="$BUILD_ROOT/symbols"
mkdir -p "$WORK_ROOT" "$SYMBOLS_DIR"

CMAKE_ENABLE_BOLT="ON"
if [[ "${GTA4_ENABLE_BOLT:-1}" == "0" || "${GTA4_ENABLE_BOLT:-1}" == "OFF" ]]; then
    CMAKE_ENABLE_BOLT="OFF"
fi

if [[ "$SKIP_NATIVE" -eq 1 ]]; then
    if [[ ! -s "$SYMBOLS_DIR/libgta4recomp.so" && ! -s "$CMAKE_DIR/libgta4recomp.so" ]]; then
        echo "[ERR] --skip-native requested, but neither $SYMBOLS_DIR/libgta4recomp.so nor $CMAKE_DIR/libgta4recomp.so exists!" >&2
        exit 1
    fi
    echo "[1/6] Skipping native CMake rebuild (--skip-native; reusing archived Release libgta4recomp.so)..."
else
    echo "[1/6] Building libgta4recomp.so (ThinLTO=$ENABLE_THINLTO, type=$CMAKE_BUILD_TYPE)..."
    if [[ -f "$CMAKE_DIR/CMakeCache.txt" ]] && ! grep -q '^ANDROID_PLATFORM:.*=android-35$' "$CMAKE_DIR/CMakeCache.txt"; then
        echo "    [CMake] Refreshing stale ANDROID_PLATFORM cache in $CMAKE_DIR (-> android-35)..."
        rm -rf "$CMAKE_DIR"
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
        -DGTA4_ENABLE_ADRENOTOOLS=OFF
        -DGTA4_ADRENOTOOLS_DIR=
    )

    cmake "${CMAKE_ARGS[@]}"
    cmake --build "$CMAKE_DIR" -j "$JOBS"
fi

# 3. Compile Android resources and link manifest via aapt2
echo "[2/6] Compiling resources & AndroidManifest.xml with aapt2..."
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
    --version-code 4 \
    --version-name "2.1-phaseC-vulkan-visuals" \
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

# 6. Stage arm64-v8a .so libs and baked assets, zipalign, and sign
echo "[5/6] Packaging arm64-v8a .so libs + baked assets, zipaligning, and signing..."
LIBCPP_SHARED="$NDK_PREBUILT_DIR/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"

if [[ "$SKIP_NATIVE" -eq 1 && -s "$SYMBOLS_DIR/libgta4recomp.so" ]]; then
    cp -f "$SYMBOLS_DIR/libgta4recomp.so"      "$ABI_DIR/libgta4recomp.so"
else
    cp -f "$CMAKE_DIR/libgta4recomp.so"        "$ABI_DIR/"
fi
cp -f "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so"     "$ABI_DIR/"
cp -f "$DEPS_DIR/sdl2/lib/libSDL2.so"          "$ABI_DIR/"
cp -f "$DEPS_DIR/openal-soft/lib/libopenal.so" "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                         "$ABI_DIR/"

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    if [[ -f "$ABI_DIR/libgta4recomp.so" ]]; then
        bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$ABI_DIR/libgta4recomp.so"
    fi

    if [[ -s "$SYMBOLS_DIR/libgta4recomp.so" ]] && [[ "$SKIP_NATIVE" -eq 1 || ( "$APK_VARIANT" == "y700VvlAudit" && ! "$CMAKE_DIR/libgta4recomp.so" -nt "$SYMBOLS_DIR/libgta4recomp.so" ) ]]; then
        echo "    [VVL-AUDIT] Reusing archived post-BOLT Release libgta4recomp.so (exact same GNU build-id as y700Prod)..."
        cp -f "$SYMBOLS_DIR/libgta4recomp.so" "$ABI_DIR/libgta4recomp.so"
        "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
    else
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
            if ! bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$cand"; then
                echo "    [BOLT] Validation failed: check_y700_arm64_isa.sh failed on $cand"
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

        echo "    Archiving post-BOLT unstripped libgta4recomp.so -> $SYMBOLS_DIR/libgta4recomp.so..."
        cp -f "$ABI_DIR/libgta4recomp.so" "$SYMBOLS_DIR/libgta4recomp.so"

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

    if [[ "$APK_VARIANT" == "y700VvlAudit" ]]; then
        echo "    Staging prebuilt Khronos VVL layer (unstripped): $(basename "$VVL_PREBUILT_SO")..."
        cp -f "$VVL_PREBUILT_SO" "$ABI_DIR/libVkLayer_khronos_validation.so"
    fi
else
    echo "    Archiving debug/unstripped libgta4recomp.so -> $SYMBOLS_DIR/libgta4recomp.so..."
    cp -f "$ABI_DIR/libgta4recomp.so" "$SYMBOLS_DIR/libgta4recomp.so"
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
ls -lh "$OUT_APK" "$SYMBOLS_DIR/libgta4recomp.so"
echo "APK exact size: $(gta4_stat_bytes "$OUT_APK") bytes"
echo "libgta4recomp.so archived symbols: $(gta4_stat_bytes "$SYMBOLS_DIR/libgta4recomp.so") bytes ($SYMBOLS_DIR/libgta4recomp.so)"
echo "libgta4recomp.so stripped size:    $(gta4_stat_bytes "$ABI_DIR/libgta4recomp.so") bytes"

if [[ "$DO_DEPLOY" -eq 1 ]]; then
    echo ""
    echo "=== Running deploy_y700.sh (--deploy) ==="
    bash "$SCRIPT_DIR/deploy_y700.sh" --apk "$OUT_APK" "${DEPLOY_ARGS[@]}"
fi
