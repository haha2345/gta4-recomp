#!/usr/bin/env bash
# tools/macos/setup_macos_deps.sh
#
# Installs and verifies Homebrew dependencies needed to build and run
# gta4-recomp natively on macOS Apple Silicon (Apple M4 / arm64).
set -euo pipefail

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "[ERR] setup_macos_deps.sh must be run on macOS (Darwin)." >&2
    exit 1
fi

if ! command -v brew >/dev/null 2>&1; then
    echo "[ERR] Homebrew (brew) not found in PATH. Install Homebrew first." >&2
    exit 1
fi

FORMULAE=(
    cmake
    ninja
    meson
    glslang
    openal-soft
    molten-vk
    vulkan-loader
    vulkan-headers
    sdl2
    ffmpeg
)

echo "=== GTA4-Recomp macOS Homebrew Dependency Setup ==="
echo "Arch: $(uname -m) | macOS $(sw_vers -productVersion)"
echo "Brew: $(brew --prefix)"
echo ""

MISSING=()
for pkg in "${FORMULAE[@]}"; do
    if brew list --formula "${pkg}" >/dev/null 2>&1; then
        echo "[OK] Installed: ${pkg} ($(brew list --versions "${pkg}"))"
    else
        echo "[MISS] ${pkg}"
        MISSING+=("${pkg}")
    fi
done

if [[ "${#MISSING[@]}" -gt 0 ]]; then
    echo ""
    echo "[BREW] Installing missing formulae: ${MISSING[*]}"
    NONINTERACTIVE=1 brew install "${MISSING[@]}"
fi

echo ""
echo "=== Verifying Tools & Headers ==="
for cmd in cmake ninja meson glslangValidator pkg-config git python3; do
    if ! command -v "${cmd}" >/dev/null 2>&1; then
        echo "[ERR] Missing required command after brew install: ${cmd}" >&2
        exit 1
    fi
    echo "[OK] ${cmd}: $(command -v "${cmd}")"
done

if [[ ! -x /usr/bin/clang || ! -x /usr/bin/clang++ || ! -x /usr/bin/ar ]]; then
    echo "[ERR] Xcode Command Line Tools (/usr/bin/clang, clang++, ar) are required." >&2
    exit 1
fi
echo "[OK] Apple clang: $(/usr/bin/clang --version | head -n 1)"

BREW_PREFIX="$(brew --prefix)"
export PKG_CONFIG_PATH="${BREW_PREFIX}/lib/pkgconfig:${BREW_PREFIX}/opt/sdl2/lib/pkgconfig:${BREW_PREFIX}/opt/ffmpeg/lib/pkgconfig:${BREW_PREFIX}/opt/openal-soft/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

for pc in sdl2 libavformat libavcodec libswresample libswscale libavutil; do
    if ! pkg-config --exists "${pc}"; then
        echo "[ERR] pkg-config cannot find '${pc}'" >&2
        exit 1
    fi
    echo "[OK] pkg-config ${pc}: $(pkg-config --modversion "${pc}")"
done

OPENAL_PREFIX="${BREW_PREFIX}/opt/openal-soft"
if [[ ! -f "${OPENAL_PREFIX}/include/AL/al.h" || ! -f "${OPENAL_PREFIX}/lib/libopenal.dylib" ]]; then
    echo "[ERR] Keg-only openal-soft headers/dylib not found under ${OPENAL_PREFIX}" >&2
    exit 1
fi
echo "[OK] openal-soft: ${OPENAL_PREFIX}/lib/libopenal.dylib"

MOLTENVK_LIB="${BREW_PREFIX}/lib/libMoltenVK.dylib"
if [[ ! -f "${MOLTENVK_LIB}" ]]; then
    MOLTENVK_LIB="${BREW_PREFIX}/opt/molten-vk/lib/libMoltenVK.dylib"
fi
if [[ ! -f "${MOLTENVK_LIB}" ]]; then
    echo "[ERR] libMoltenVK.dylib not found under ${BREW_PREFIX}" >&2
    exit 1
fi
echo "[OK] MoltenVK: ${MOLTENVK_LIB}"

VULKAN_LIB="${BREW_PREFIX}/lib/libvulkan.1.dylib"
if [[ ! -f "${VULKAN_LIB}" ]]; then
    VULKAN_LIB="${BREW_PREFIX}/opt/vulkan-loader/lib/libvulkan.1.dylib"
fi
if [[ ! -f "${VULKAN_LIB}" ]]; then
    echo "[ERR] libvulkan.1.dylib not found under ${BREW_PREFIX}" >&2
    exit 1
fi
echo "[OK] vulkan-loader: ${VULKAN_LIB}"

echo ""
echo "[OK] All macOS Homebrew dependencies verified."
