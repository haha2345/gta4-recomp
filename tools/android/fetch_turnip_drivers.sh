#!/usr/bin/env bash
# tools/android/fetch_turnip_drivers.sh
#
# Stages and SHA-256 verifies Mesa Turnip AdrenoTools driver packages for
# Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) into
# build/android_arm64/drivers/ (gitignored).
# Uses read-only dw8-recomp/android/drivers/ cache if available, otherwise downloads.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
OUT_DIR="${GTA4_DRIVERS_DIR:-${REPO_ROOT}/build/android_arm64/drivers}"
CACHE_DIR="${GTA4_DW8_DRIVERS_DIR:-/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/drivers}"
mkdir -p "${OUT_DIR}"

# 1. Baseline: Mesa Turnip v25.3.0-R11 (Vulkan 1.4.328, vulkan.ad07xx.so)
V25_FILE="Turnip_v25.3.0_R11.zip"
V25_URL="https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v25.3.0-rc.11/${V25_FILE}"
V25_SHA256="0452bdd5e966ca94b58ba7c489db3648df6715d862e38cfa939ec62625293b40"

# 2. Optional update: Mesa Turnip v26.0.0-R8 (Vulkan 1.4.335, vulkan.ad07xx.so)
V26_FILE="Turnip_v26.0.0_R8.zip"
V26_URL="https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/${V26_FILE}"
V26_SHA256="e634db0f929e2205e95511c769071817d0390180ec72c8e690bc76375e813715"

fetch_and_verify() {
    local filename="$1"
    local url="$2"
    local expected_sha="$3"
    local dest="${OUT_DIR}/${filename}"
    local cached="${CACHE_DIR}/${filename}"

    if [[ -f "${dest}" ]]; then
        local actual_sha
        actual_sha="$(sha256sum "${dest}" | awk '{print $1}')"
        if [[ "${actual_sha}" == "${expected_sha}" ]]; then
            echo "[OK] ${filename} already present & verified (${actual_sha})"
            return 0
        fi
        echo "[WARN] ${filename} checksum mismatch in ${OUT_DIR}; refreshing..."
    fi

    if [[ -f "${cached}" ]]; then
        local cached_sha
        cached_sha="$(sha256sum "${cached}" | awk '{print $1}')"
        if [[ "${cached_sha}" == "${expected_sha}" ]]; then
            echo "[COPY] ${cached} -> ${dest}"
            cp -f "${cached}" "${dest}"
            echo "[OK] Verified ${filename} ($(stat -c '%s' "${dest}") bytes, SHA-256: ${cached_sha})"
            return 0
        fi
    fi

    echo "[DL] ${filename} <- ${url}"
    if [[ -x "/mnt/c/Windows/System32/curl.exe" ]] && command -v wslpath >/dev/null 2>&1; then
        local win_dest
        win_dest="$(wslpath -w "${dest}")"
        /mnt/c/Windows/System32/curl.exe -fL --retry 3 --retry-delay 2 -o "${win_dest}" "${url}"
    else
        curl -fL --retry 3 --retry-delay 2 -o "${dest}" "${url}"
    fi

    local actual_sha
    actual_sha="$(sha256sum "${dest}" | awk '{print $1}')"
    if [[ "${actual_sha}" != "${expected_sha}" ]]; then
        echo "[ERR] SHA-256 mismatch for ${filename}! expected=${expected_sha}, actual=${actual_sha}" >&2
        exit 1
    fi
    echo "[OK] Verified ${filename} ($(stat -c '%s' "${dest}") bytes, SHA-256: ${actual_sha})"
}

fetch_and_verify "${V25_FILE}" "${V25_URL}" "${V25_SHA256}"
fetch_and_verify "${V26_FILE}" "${V26_URL}" "${V26_SHA256}"

echo ""
echo "[OK] Turnip drivers ready in ${OUT_DIR}:"
ls -lh "${OUT_DIR}"/*.zip
