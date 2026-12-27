#!/usr/bin/env bash
# tools/android/_env.sh
#
# Portable macOS (Darwin) + Linux/WSL2 environment & helper library for
# gta4-recomp Android ARM64 builds and ADB deployment.

if [[ -n "${_GTA4_ANDROID_ENV_LOADED:-}" ]]; then
    return 0
fi
_GTA4_ANDROID_ENV_LOADED=1

GTA4_HOST_OS="$(uname -s)"

# ---------------------------------------------------------------------------
# Portable shell helpers (safe on macOS bash 3.2 & BSD userland)
# ---------------------------------------------------------------------------
gta4_stat_bytes() {
    local path="$1"
    if [[ "$GTA4_HOST_OS" == "Darwin" ]]; then
        stat -f '%z' "$path"
    else
        stat -c '%s' "$path"
    fi
}

gta4_sha256() {
    local path="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$path" | awk '{print $1}'
    else
        shasum -a 256 "$path" | awk '{print $1}'
    fi
}

gta4_now_ms() {
    python3 -c 'import time; print(time.time_ns() // 1_000_000)'
}

gta4_tolower() {
    printf '%s' "$1" | tr '[:upper:]' '[:lower:]'
}

gta4_sed_inplace() {
    local expr="$1"
    local file="$2"
    if [[ "$GTA4_HOST_OS" == "Darwin" ]]; then
        sed -i '' "$expr" "$file"
    else
        sed -i "$expr" "$file"
    fi
}

gta4_realpath() {
    python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1"
}

gta4_cpu_count() {
    if [[ "$GTA4_HOST_OS" == "Darwin" ]]; then
        sysctl -n hw.ncpu 2>/dev/null || echo 8
    else
        nproc 2>/dev/null || echo 8
    fi
}

# ---------------------------------------------------------------------------
# SDK / NDK / JDK / Kotlin / ADB auto-detection
# ---------------------------------------------------------------------------
_gta4_pick_highest_dir() {
    local parent="$1"
    if [[ ! -d "$parent" ]]; then
        return 0
    fi
    ls -1 "$parent" 2>/dev/null | sort -V | tail -n 1 || true
}

if [[ -z "${ANDROID_SDK_ROOT:-}" ]]; then
    if [[ -n "${ANDROID_HOME:-}" && -d "${ANDROID_HOME}" ]]; then
        ANDROID_SDK_ROOT="$ANDROID_HOME"
    elif [[ "$GTA4_HOST_OS" == "Darwin" && -d "$HOME/Library/Android/sdk" ]]; then
        ANDROID_SDK_ROOT="$HOME/Library/Android/sdk"
    elif [[ -d "$HOME/Android/Sdk" ]]; then
        ANDROID_SDK_ROOT="$HOME/Android/Sdk"
    else
        ANDROID_SDK_ROOT="$HOME/android-sdk"
    fi
fi
export ANDROID_SDK_ROOT
export ANDROID_HOME="${ANDROID_HOME:-$ANDROID_SDK_ROOT}"
SDK_HOME="$ANDROID_SDK_ROOT"

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
    if [[ -d "$SDK_HOME/ndk/28.2.13676358" ]]; then
        ANDROID_NDK_HOME="$SDK_HOME/ndk/28.2.13676358"
    elif [[ -d "/opt/android-ndk/current" ]]; then
        ANDROID_NDK_HOME="/opt/android-ndk/current"
    else
        _latest_ndk="$(_gta4_pick_highest_dir "$SDK_HOME/ndk")"
        if [[ -n "$_latest_ndk" ]]; then
            ANDROID_NDK_HOME="$SDK_HOME/ndk/$_latest_ndk"
        else
            ANDROID_NDK_HOME="/opt/android-ndk/current"
        fi
        unset _latest_ndk
    fi
fi
export ANDROID_NDK_HOME
NDK_HOME="$ANDROID_NDK_HOME"

if [[ "$GTA4_HOST_OS" == "Darwin" ]]; then
    if [[ -d "$NDK_HOME/toolchains/llvm/prebuilt/darwin-arm64/bin" ]]; then
        NDK_HOST_TAG="darwin-arm64"
    else
        NDK_HOST_TAG="darwin-x86_64"
    fi
else
    NDK_HOST_TAG="linux-x86_64"
fi
NDK_PREBUILT_DIR="$NDK_HOME/toolchains/llvm/prebuilt/$NDK_HOST_TAG"
NDK_TOOLCHAIN_BIN="$NDK_PREBUILT_DIR/bin"

if [[ -z "${GTA4_ANDROID_API:-}" ]]; then
    if [[ -f "$SDK_HOME/platforms/android-36/android.jar" ]]; then
        GTA4_ANDROID_API="36"
    elif [[ -f "$SDK_HOME/platforms/android-35/android.jar" ]]; then
        GTA4_ANDROID_API="35"
    elif [[ -f "$SDK_HOME/platforms/android-34/android.jar" ]]; then
        GTA4_ANDROID_API="34"
    else
        _latest_plat="$(ls -1 "$SDK_HOME/platforms" 2>/dev/null | sed -n 's/^android-\([0-9][0-9]*\)$/\1/p' | sort -n | tail -n 1 || true)"
        GTA4_ANDROID_API="${_latest_plat:-36}"
        unset _latest_plat
    fi
fi

if [[ -z "${GTA4_BUILD_TOOLS_VER:-}" ]]; then
    if [[ -d "$SDK_HOME/build-tools/36.1.0" ]]; then
        GTA4_BUILD_TOOLS_VER="36.1.0"
    elif [[ -d "$SDK_HOME/build-tools/35.0.0" ]]; then
        GTA4_BUILD_TOOLS_VER="35.0.0"
    else
        _latest_bt="$(_gta4_pick_highest_dir "$SDK_HOME/build-tools")"
        GTA4_BUILD_TOOLS_VER="${_latest_bt:-36.1.0}"
        unset _latest_bt
    fi
fi

if [[ -z "${JAVA_HOME:-}" ]]; then
    if [[ "$GTA4_HOST_OS" == "Darwin" ]]; then
        if [[ -x "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin/java" ]]; then
            JAVA_HOME="/Applications/Android Studio.app/Contents/jbr/Contents/Home"
        elif [[ -x "/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home/bin/java" ]]; then
            JAVA_HOME="/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"
        elif [[ -x "/opt/homebrew/opt/openjdk@17/bin/java" ]]; then
            JAVA_HOME="/opt/homebrew/opt/openjdk@17"
        elif command -v /usr/libexec/java_home >/dev/null 2>&1; then
            JAVA_HOME="$(/usr/libexec/java_home 2>/dev/null || true)"
        fi
    elif [[ -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
        JAVA_HOME="/usr/lib/jvm/java-21-openjdk-amd64"
    fi
fi
if [[ -n "${JAVA_HOME:-}" ]]; then
    export JAVA_HOME
fi

# Locate Kotlin compiler & stdlib JARs
KOTLIN_COMPILER_JAR="${GTA4_KOTLIN_COMPILER_JAR:-}"
KOTLIN_STDLIB_JAR="${GTA4_KOTLIN_STDLIB_JAR:-}"
KOTLIN_LIB_DIR="${GTA4_KOTLIN_LIB_DIR:-}"

if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    for _cand_dir in \
        "${KOTLIN_LIB_DIR}" \
        "/Applications/Android Studio.app/Contents/plugins/Kotlin/kotlinc/lib" \
        "/opt/homebrew/opt/kotlin/libexec/lib" \
        "${GRADLE_HOME:-$HOME/gradle-8.7}/lib"
    do
        [[ -d "$_cand_dir" ]] || continue
        _kc=""
        for _pat in 'kotlin-compiler-embeddable-*.jar' 'kotlin-compiler-*.jar' 'kotlin-compiler.jar'; do
            _kc="$(find "$_cand_dir" -maxdepth 1 -type f -name "$_pat" 2>/dev/null | sort | head -n 1 || true)"
            if [[ -n "$_kc" ]]; then
                break
            fi
        done
        _ks=""
        for _pat in 'kotlin-stdlib-*.jar' 'kotlin-stdlib.jar'; do
            _ks="$(find "$_cand_dir" -maxdepth 1 -type f -name "$_pat" 2>/dev/null | grep -v -E 'jdk7|jdk8|sources|js' | sort | head -n 1 || true)"
            if [[ -n "$_ks" ]]; then
                break
            fi
        done
        if [[ -n "$_kc" && -n "$_ks" ]]; then
            KOTLIN_COMPILER_JAR="$_kc"
            KOTLIN_STDLIB_JAR="$_ks"
            KOTLIN_LIB_DIR="$_cand_dir"
            break
        fi
    done
    unset _cand_dir _kc _ks _pat
fi

if [[ -z "${ADB_BIN:-}" ]]; then
    if [[ -x "$SDK_HOME/platform-tools/adb" ]]; then
        ADB_BIN="$SDK_HOME/platform-tools/adb"
    elif command -v adb >/dev/null 2>&1; then
        ADB_BIN="$(command -v adb)"
    else
        ADB_BIN="adb"
    fi
fi

# Default parallelism & CMake/Ninja PATH safety
if [[ -z "${GTA4_JOBS:-}" ]]; then
    GTA4_JOBS="$(gta4_cpu_count)"
fi

# Ensure SDK cmake/ninja or Homebrew tools are discoverable
if [[ -x "$SDK_HOME/cmake/3.22.1/bin/cmake" ]] && ! command -v cmake >/dev/null 2>&1; then
    export PATH="$SDK_HOME/cmake/3.22.1/bin:$PATH"
fi
export PATH="${JAVA_HOME:+$JAVA_HOME/bin:}$SDK_HOME/build-tools/$GTA4_BUILD_TOOLS_VER:$SDK_HOME/platform-tools:$PATH"
export ADB_BIN
export ADB="${ADB:-$ADB_BIN}"
export NDK_TOOLCHAIN_BIN
export KOTLIN_COMPILER_JAR
export KOTLIN_STDLIB_JAR
export GTA4_ANDROID_API
export GTA4_BUILD_TOOLS_VER
export GTA4_JOBS
