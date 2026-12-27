#!/usr/bin/env bash
# tools/android/setup_third_party.sh
#
# Prepares clean third-party source trees inside /tmp/gta4_deps_build
# on macOS (Darwin) without mutating dw8-recomp or Grand Theft Auto IV-TCE.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
# shellcheck source=_env.sh
source "${SCRIPT_DIR}/_env.sh"

DW8_THIRD_PARTY="${GTA4_DW8_THIRD_PARTY:-${DW8_THIRD_PARTY:-}}"
BUILD_ROOT="${GTA4_BUILD_ROOT:-/tmp/gta4_deps_build}"

ZLIB_NG_TAG="${GTA4_ZLIB_NG_TAG:-2.2.4}"
OPENAL_TAG="${GTA4_OPENAL_TAG:-1.24.3}"
OBOE_TAG="${GTA4_OBOE_TAG:-1.9.3}"
FFMPEG_VER="6.1.2"
CLEAN_SRC="${GTA4_CLEAN_SRC:-0}"

mkdir -p "${BUILD_ROOT}" "${BUILD_ROOT}/tarballs"

echo "=== GTA4-Recomp Third-Party Source Setup ==="
echo "DW8 cache (RO): ${DW8_THIRD_PARTY}"
echo "Work root:      ${BUILD_ROOT}"
echo "NDK home:       ${NDK_HOME}"
echo ""

# Verify toolchain & host dev dependencies
for cmd in cmake ninja meson pkg-config clang clang++ python3 tar git; do
    if ! command -v "${cmd}" >/dev/null 2>&1; then
        echo "[ERR] Missing required host tool: ${cmd}" >&2
        exit 1
    fi
done

if [[ ! -x "${NDK_TOOLCHAIN_BIN}/aarch64-linux-android29-clang" ]]; then
    echo "[ERR] Android NDK clang not found at ${NDK_TOOLCHAIN_BIN} (NDK_HOME=${NDK_HOME})" >&2
    exit 1
fi

for pkg in sdl2 vulkan; do
    if ! pkg-config --exists "${pkg}"; then
        echo "[WARN] Host pkg-config '${pkg}' not found (needed for x86_64 Lavapipe/SDL2 tests)"
    fi
done

# Helper: download URL to local path via curl
download_tarball() {
    local url="$1"
    local dest="$2"
    if [[ -s "${dest}" ]]; then
        echo "[OK] Cached tarball: ${dest}"
        return 0
    fi
    echo "[DL] ${url} -> ${dest}"
    local tmp="${dest}.part"
    rm -f "${tmp}"
    curl -fL --retry 3 --retry-delay 2 -o "${tmp}" "${url}"
    mv -f "${tmp}" "${dest}"
}

copy_license_files() {
    local name="$1"
    local src_dir="$2"
    local lic_out="${REPO_ROOT}/third_party_licenses/${name}"
    [[ -d "${src_dir}" ]] || return 0
    local found=0
    local f
    for f in "${src_dir}"/LICENSE* "${src_dir}"/COPYING*; do
        if [[ -f "${f}" ]]; then
            if [[ "${found}" -eq 0 ]]; then
                mkdir -p "${lic_out}"
                found=1
            fi
            cp -f "${f}" "${lic_out}/"
        fi
    done
}

# 1. Stage third-party git trees: prefer local read-only dw8-recomp cache, else clone pinned upstream commits
clone_upstream_tree() {
    local name="$1"
    local repo_url="$2"
    local commit_rev="$3"
    local recursive="$4"
    local dst="${BUILD_ROOT}/${name}"

    echo "[CLONE] ${repo_url} @ ${commit_rev} -> ${dst}"
    rm -rf "${dst}"
    if [[ "${recursive}" == "1" ]]; then
        git clone --recursive "${repo_url}" "${dst}"
    else
        git clone "${repo_url}" "${dst}"
    fi
    git -C "${dst}" -c core.fileMode=false checkout "${commit_rev}"
    if [[ "${recursive}" == "1" ]]; then
        git -C "${dst}" submodule update --init --recursive
    fi
}

stage_git_tree() {
    local name="$1"
    local reset_git="${2:-0}"
    local repo_url="$3"
    local commit_rev="$4"
    local recursive="${5:-0}"
    local src="${DW8_THIRD_PARTY}/${name}"
    local dst="${BUILD_ROOT}/${name}"

    if [[ "${CLEAN_SRC}" == "1" ]]; then
        rm -rf "${dst}"
    fi

    if [[ -d "${dst}" ]]; then
        echo "[OK] Already staged: ${dst}"
        copy_license_files "${name}" "${dst}"
        return 0
    fi

    if [[ -n "${DW8_THIRD_PARTY}" && -d "${src}" ]]; then
        echo "[COPY] ${src} -> ${dst}"
        cp -a "${src}" "${dst}"
        if [[ "${reset_git}" == "1" && -d "${dst}/.git" ]]; then
            git -C "${dst}" -c core.fileMode=false checkout -- .
        fi
    else
        echo "[INFO] Local cache not found (${src:-unset}); fetching pinned upstream ${name}..."
        clone_upstream_tree "${name}" "${repo_url}" "${commit_rev}" "${recursive}"
    fi
    copy_license_files "${name}" "${dst}"
}

stage_git_tree "DirectXMath"    0 "https://github.com/microsoft/DirectXMath.git" "df93130" 0
stage_git_tree "libadrenotools" 0 "https://github.com/bylaws/libadrenotools.git"   "8fae8ce" 1
stage_git_tree "pcrecomp"       0 "https://github.com/sp00nznet/pcrecomp.git"      "e3a44f0" 0
stage_git_tree "SDL2"           1 "https://github.com/libsdl-org/SDL.git"          "release-2.30.11" 0
stage_git_tree "dxvk"           1 "https://github.com/doitsujin/dxvk.git"          "19ed75f" 1

# 2. Extract FFmpeg 6.1.2 (prefer read-only local tarball, else download upstream release)
FFMPEG_TAR="${DW8_THIRD_PARTY}/ffmpeg-${FFMPEG_VER}.tar.xz"
FFMPEG_DL_TAR="${BUILD_ROOT}/tarballs/ffmpeg-${FFMPEG_VER}.tar.xz"
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VER}.tar.xz"
FFMPEG_DST="${BUILD_ROOT}/ffmpeg"
if [[ "${CLEAN_SRC}" == "1" ]]; then
    rm -rf "${FFMPEG_DST}"
fi
if [[ ! -f "${FFMPEG_DST}/configure" ]]; then
    if [[ ! -s "${FFMPEG_TAR}" ]]; then
        echo "[INFO] Local FFmpeg tarball not found (${FFMPEG_TAR}); downloading ${FFMPEG_URL}..."
        download_tarball "${FFMPEG_URL}" "${FFMPEG_DL_TAR}"
        FFMPEG_TAR="${FFMPEG_DL_TAR}"
    fi
    echo "[EXTRACT] ${FFMPEG_TAR} -> ${FFMPEG_DST}"
    rm -rf "${FFMPEG_DST}" "${BUILD_ROOT}/.ffmpeg_extract"
    mkdir -p "${BUILD_ROOT}/.ffmpeg_extract"
    tar -xf "${FFMPEG_TAR}" -C "${BUILD_ROOT}/.ffmpeg_extract"
    EXTRACTED_FFMPEG="$(find "${BUILD_ROOT}/.ffmpeg_extract" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
    mv "${EXTRACTED_FFMPEG}" "${FFMPEG_DST}"
    rm -rf "${BUILD_ROOT}/.ffmpeg_extract"
    copy_license_files "FFmpeg" "${FFMPEG_DST}"
else
    echo "[OK] Already staged: ${FFMPEG_DST}"
    copy_license_files "FFmpeg" "${FFMPEG_DST}"
fi

# 3. Fetch zlib-ng & openal-soft
ZLIB_TAR="${BUILD_ROOT}/tarballs/zlib-ng-${ZLIB_NG_TAG}.tar.gz"
ZLIB_DST="${BUILD_ROOT}/zlib-ng"
if [[ "${CLEAN_SRC}" == "1" ]]; then
    rm -rf "${ZLIB_DST}"
fi
if [[ ! -f "${ZLIB_DST}/CMakeLists.txt" ]]; then
    download_tarball "https://github.com/zlib-ng/zlib-ng/archive/refs/tags/${ZLIB_NG_TAG}.tar.gz" "${ZLIB_TAR}"
    rm -rf "${ZLIB_DST}" "${BUILD_ROOT}/.zlib_extract"
    mkdir -p "${BUILD_ROOT}/.zlib_extract"
    tar -xzf "${ZLIB_TAR}" -C "${BUILD_ROOT}/.zlib_extract"
    mv "$(find "${BUILD_ROOT}/.zlib_extract" -mindepth 1 -maxdepth 1 -type d | head -n 1)" "${ZLIB_DST}"
    rm -rf "${BUILD_ROOT}/.zlib_extract"
    echo "[OK] Extracted ${ZLIB_DST}"
else
    echo "[OK] Already staged: ${ZLIB_DST}"
fi
copy_license_files "zlib-ng" "${ZLIB_DST}"

OPENAL_TAR="${BUILD_ROOT}/tarballs/openal-soft-${OPENAL_TAG}.tar.gz"
OPENAL_DST="${BUILD_ROOT}/openal-soft"
if [[ "${CLEAN_SRC}" == "1" ]]; then
    rm -rf "${OPENAL_DST}"
fi
if [[ ! -f "${OPENAL_DST}/CMakeLists.txt" ]]; then
    download_tarball "https://github.com/kcat/openal-soft/archive/refs/tags/${OPENAL_TAG}.tar.gz" "${OPENAL_TAR}"
    rm -rf "${OPENAL_DST}" "${BUILD_ROOT}/.openal_extract"
    mkdir -p "${BUILD_ROOT}/.openal_extract"
    tar -xzf "${OPENAL_TAR}" -C "${BUILD_ROOT}/.openal_extract"
    mv "$(find "${BUILD_ROOT}/.openal_extract" -mindepth 1 -maxdepth 1 -type d | head -n 1)" "${OPENAL_DST}"
    rm -rf "${BUILD_ROOT}/.openal_extract"
    echo "[OK] Extracted ${OPENAL_DST}"
else
    echo "[OK] Already staged: ${OPENAL_DST}"
fi
copy_license_files "openal-soft" "${OPENAL_DST}"

OBOE_TAR="${BUILD_ROOT}/tarballs/oboe-${OBOE_TAG}.tar.gz"
OBOE_DST="${BUILD_ROOT}/oboe"
if [[ "${CLEAN_SRC}" == "1" ]]; then
    rm -rf "${OBOE_DST}"
fi
if [[ ! -f "${OBOE_DST}/CMakeLists.txt" ]]; then
    download_tarball "https://github.com/google/oboe/archive/refs/tags/${OBOE_TAG}.tar.gz" "${OBOE_TAR}"
    rm -rf "${OBOE_DST}" "${BUILD_ROOT}/.oboe_extract"
    mkdir -p "${BUILD_ROOT}/.oboe_extract"
    tar -xzf "${OBOE_TAR}" -C "${BUILD_ROOT}/.oboe_extract"
    mv "$(find "${BUILD_ROOT}/.oboe_extract" -mindepth 1 -maxdepth 1 -type d | head -n 1)" "${OBOE_DST}"
    rm -rf "${BUILD_ROOT}/.oboe_extract"
    echo "[OK] Extracted ${OBOE_DST}"
else
    echo "[OK] Already staged: ${OBOE_DST}"
fi
copy_license_files "oboe" "${OBOE_DST}"

echo ""
echo "[OK] All clean third-party sources ready in ${BUILD_ROOT}"
ls -la "${BUILD_ROOT}"
