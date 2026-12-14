#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# End-to-end reproducible offline Android ARM64 APK builder for gta4-recomp
# (Retroid Pocket 6: Snapdragon 8 Gen 2 / Adreno 740 / arm64-v8a / API 29+).
#
# All CMake/Ninja/aapt2/javac/kotlinc/d8 intermediates run in /tmp/gta4_android_build
# on WSL2 native ext4.
#
# Output:
#   build/android_arm64/gta4-recomp-rp6.apk       (when GTA4_BUILD_TYPE=release, default)
#   build/android_arm64/gta4-recomp-rp6-debug.apk (debug / alias copy)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
SDK_HOME="${ANDROID_HOME:-$HOME/android-sdk}"
GRADLE_HOME="${GRADLE_HOME:-$HOME/gradle-8.7}"

if [[ -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
    export JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
fi
export ANDROID_HOME="$SDK_HOME"
export ANDROID_SDK_ROOT="$SDK_HOME"
export PATH="$JAVA_HOME/bin:$SDK_HOME/build-tools/34.0.0:$PATH"

BUILD_TOOLS="$SDK_HOME/build-tools/34.0.0"
ANDROID_JAR="$SDK_HOME/platforms/android-34/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

NDK_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
READELF_BIN="$NDK_BIN/llvm-readelf"
STRIP_BIN="$NDK_BIN/llvm-strip"

KOTLIN_COMPILER_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-compiler-embeddable-*.jar 2>/dev/null | head -n 1 || true)"
KOTLIN_STDLIB_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-stdlib-*.jar 2>/dev/null | grep -v -E 'jdk7|jdk8' | head -n 1 || true)"

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
DEPS_DIR="$BUILD_ROOT/deps"
DRIVERS_DIR="$BUILD_ROOT/drivers"
ASSETS_DIR="$REPO_ROOT/build/assets"

WORK_ROOT="${GTA4_ANDROID_WORK:-/tmp/gta4_android_build}"
CMAKE_DIR="$WORK_ROOT/cmake_arm64"
APK_WORK="$WORK_ROOT/apk_work"

BUILD_TYPE="${GTA4_BUILD_TYPE:-release}"
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-ON}"
if [[ "$BUILD_TYPE" == "release" ]]; then
    OUT_APK="$BUILD_ROOT/gta4-recomp-rp6.apk"
    CMAKE_BUILD_TYPE="Release"
else
    OUT_APK="$BUILD_ROOT/gta4-recomp-rp6-debug.apk"
    CMAKE_BUILD_TYPE="RelWithDebInfo"
fi
JOBS="${GTA4_JOBS:-16}"

for req in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR" "$READELF_BIN"; do
    if [[ ! -e "$req" ]]; then
        echo "[ERR] Required Android SDK/NDK tool missing: $req" >&2
        exit 1
    fi
done
if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    echo "[ERR] Kotlin compiler / stdlib JARs not found under $GRADLE_HOME/lib" >&2
    exit 1
fi

echo "=== gta4-recomp Android ARM64 Full-Stack APK Build ==="
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $(basename "$KOTLIN_COMPILER_JAR")"
echo "WorkDir:      $WORK_ROOT"
echo ""

# 1. Verify prebuilt ARM64 dependencies and baked clean-room assets
if [[ ! -f "$BUILD_ROOT/libgta4_lifted_arm64.a" ]]; then
    echo "[INFO] libgta4_lifted_arm64.a missing; running build_android_arm64.sh..."
    bash "$SCRIPT_DIR/build_android_arm64.sh"
fi
if [[ ! -f "$DRIVERS_DIR/Turnip_v25.3.0_R11.zip" ]]; then
    echo "[INFO] Turnip drivers missing; running fetch_turnip_drivers.sh..."
    bash "$SCRIPT_DIR/fetch_turnip_drivers.sh"
fi

for dep in \
    "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so" \
    "$DEPS_DIR/sdl2/lib/libSDL2.so" \
    "$DEPS_DIR/openal-soft/lib/libopenal.so" \
    "$DEPS_DIR/ffmpeg/lib/libavcodec.a" \
    "$DEPS_DIR/zlib-ng/lib/libz.a" \
    "$DEPS_DIR/libadrenotools/CMakeLists.txt" \
    "$ASSETS_DIR/rp6_fonts.pak" \
    "$ASSETS_DIR/rp6_font_metrics.bin" \
    "$ASSETS_DIR/rp6_buttons.pak"
do
    if [[ ! -f "$dep" ]]; then
        echo "[ERR] Missing required ARM64 dependency or baked asset: $dep" >&2
        exit 1
    fi
done

# 2. Build libgta4recomp.so + 4 libadrenotools hook .so libs via NDK CMake+Ninja
echo "[1/6] Building libgta4recomp.so (ThinLTO=$ENABLE_THINLTO, type=$CMAKE_BUILD_TYPE)..."
mkdir -p "$WORK_ROOT"
cmake -G Ninja \
    -S "$REPO_ROOT/android/app/src/main/cpp" \
    -B "$CMAKE_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DGTA4_LINK_RUNTIME=ON \
    -DGTA4_LINK_LIFTED_ARCHIVE=ON \
    -DGTA4_ENABLE_SDL2=ON \
    -DGTA4_ENABLE_OPENAL=ON \
    -DGTA4_ENABLE_DXVK_NATIVE=ON \
    -DGTA4_ENABLE_FFMPEG=ON \
    -DGTA4_ENABLE_ZLIB_NG=ON \
    -DGTA4_ENABLE_THINLTO="$ENABLE_THINLTO"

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
    --target-sdk-version 34 \
    --version-code 1 \
    --version-name "1.0.0-rp6" \
    --java "$APK_WORK/gen_java" \
    --auto-add-overlay \
    -o "$APK_WORK/base.apk" \
    "$APK_WORK/res_flat/resources.zip"

# 4. Compile R.java and MainActivity.kt (Kotlin -> JVM 17 bytecode)
echo "[3/6] Compiling MainActivity.kt (Kotlin -> JVM 17 bytecode)..."
R_FILES="$(find "$APK_WORK/gen_java" -name '*.java' || true)"
if [[ -n "$R_FILES" ]]; then
    javac --release 17 -classpath "$ANDROID_JAR" -d "$APK_WORK/classes" $R_FILES
fi

"$JAVA_HOME/bin/java" -Xmx2048m \
    -cp "$GRADLE_HOME/lib/*" \
    org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib \
    -jvm-target 17 \
    -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$APK_WORK/classes" \
    -d "$APK_WORK/classes" \
    "$REPO_ROOT/android/app/src/main/java/com/gta4recomp/MainActivity.kt"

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

# 6. Stage 9 arm64-v8a .so libs, baked assets, Turnip drivers, zipalign, and sign
echo "[5/6] Packaging 9 arm64-v8a .so libs + Turnip + baked assets, zipaligning, and signing..."
LIBCPP_SHARED="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"

cp -f "$CMAKE_DIR/libgta4recomp.so"                                 "$ABI_DIR/"
cp -f "$DEPS_DIR/dxvk/lib/libdxvk_d3d9.so"                          "$ABI_DIR/"
cp -f "$DEPS_DIR/sdl2/lib/libSDL2.so"                               "$ABI_DIR/"
cp -f "$DEPS_DIR/openal-soft/lib/libopenal.so"                      "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                                              "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libhook_impl.so"          "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libmain_hook.so"          "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libgsl_alloc_hook.so"     "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libfile_redirect_hook.so" "$ABI_DIR/"

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
    "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
fi

echo "--- Verifying ELF64 AArch64 headers on all staged lib/arm64-v8a/*.so ---"
for so_file in "$ABI_DIR"/*.so; do
    mach="$("$READELF_BIN" -h "$so_file" | grep "Machine:" | sed 's/^[[:space:]]*//')"
    echo "  $(basename "$so_file"): $mach ($(stat -c '%s' "$so_file") bytes)"
    if [[ "$mach" != *"AArch64"* ]]; then
        echo "[ERR] Non-AArch64 shared library: $so_file" >&2
        exit 1
    fi
done

python3 - "$APK_WORK/base.apk" "$APK_WORK/dex" "$ABI_DIR" "$DRIVERS_DIR" "$ASSETS_DIR" "$APK_WORK/unaligned.apk" <<'PY'
import sys, zipfile
from pathlib import Path

base_apk    = Path(sys.argv[1])
dex_dir     = Path(sys.argv[2])
abi_dir     = Path(sys.argv[3])
drivers_dir = Path(sys.argv[4])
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

    for drv_zip in sorted(drivers_dir.glob("Turnip_*.zip")):
        zout.write(drv_zip, f"assets/drivers/{drv_zip.name}", compress_type=zipfile.ZIP_STORED)

    for pak_name in ("rp6_fonts.pak", "rp6_font_metrics.bin", "rp6_buttons.pak"):
        p = assets_dir / pak_name
        zout.write(p, f"assets/{pak_name}", compress_type=zipfile.ZIP_DEFLATED)
PY

"$ZIPALIGN" -f -p 4 "$APK_WORK/unaligned.apk" "$APK_WORK/aligned.apk"

if [[ "$BUILD_TYPE" == "release" ]]; then
    KEYSTORE="${GTA4_KEYSTORE_PATH:-$REPO_ROOT/android/keystore/gta4_rp6_release.jks}"
    KEY_ALIAS="${GTA4_KEY_ALIAS:-gta4rp6}"
    KEYSTORE_PASS="${GTA4_KEYSTORE_PASS:-gta4recomp_rp6_release}"
    KEY_PASS="${GTA4_KEY_PASS:-$KEYSTORE_PASS}"
    mkdir -p "$(dirname "$KEYSTORE")"
    if [[ ! -f "$KEYSTORE" ]]; then
        echo "    Generating persistent release keystore at $KEYSTORE..."
        "$JAVA_HOME/bin/keytool" -genkeypair -v \
            -keystore "$KEYSTORE" \
            -storepass "$KEYSTORE_PASS" \
            -alias "$KEY_ALIAS" \
            -keypass "$KEY_PASS" \
            -keyalg RSA \
            -keysize 2048 \
            -validity 10000 \
            -dname "CN=GTA4-Recomp RP6,O=GTA4Recomp,C=US"
    fi
else
    KEYSTORE="$HOME/.android/debug.keystore"
    KEY_ALIAS="androiddebugkey"
    KEYSTORE_PASS="android"
    KEY_PASS="android"
    mkdir -p "$(dirname "$KEYSTORE")"
    if [[ ! -f "$KEYSTORE" ]]; then
        "$JAVA_HOME/bin/keytool" -genkeypair -v \
            -keystore "$KEYSTORE" \
            -storepass "$KEYSTORE_PASS" \
            -alias "$KEY_ALIAS" \
            -keypass "$KEY_PASS" \
            -keyalg RSA \
            -keysize 2048 \
            -validity 10000 \
            -dname "CN=GTA4-Recomp Debug,O=Android,C=US"
    fi
fi

"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias "$KEY_ALIAS" \
    --ks-pass "pass:$KEYSTORE_PASS" \
    --key-pass "pass:$KEY_PASS" \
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
    "lib/arm64-v8a/libhook_impl.so"
    "lib/arm64-v8a/libmain_hook.so"
    "lib/arm64-v8a/libgsl_alloc_hook.so"
    "lib/arm64-v8a/libfile_redirect_hook.so"
    "assets/drivers/Turnip_v25.3.0_R11.zip"
    "assets/rp6_fonts.pak"
    "assets/rp6_font_metrics.bin"
    "assets/rp6_buttons.pak"
)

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
if [[ "$BUILD_TYPE" == "release" ]]; then
    cp -f "$OUT_APK" "$BUILD_ROOT/gta4-recomp-rp6-debug.apk"
fi
ls -lh "$OUT_APK" "$CMAKE_DIR/libgta4recomp.so"
stat -c "APK exact size: %s bytes" "$OUT_APK"
stat -c "libgta4recomp.so unstripped size: %s bytes" "$CMAKE_DIR/libgta4recomp.so"
stat -c "libgta4recomp.so stripped size:   %s bytes" "$ABI_DIR/libgta4recomp.so"
