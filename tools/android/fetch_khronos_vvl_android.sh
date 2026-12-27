#!/usr/bin/env bash
# tools/android/fetch_khronos_vvl_android.sh
#
# External fetcher metadata & dry-run scaffold for Khronos Vulkan-ValidationLayers
# Android arm64-v8a binary (libVkLayer_khronos_validation.so), because Android NDK
# 28.2.13676358 does not ship prebuilt VVL .so binaries.
#
# Offline Phase 0 policy: --dry-run MUST NOT access the network and writes downloaded=false.
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

DRY_RUN=0
JSON_OUT=""
VVL_TAG="${GTA4_VVL_RELEASE_TAG:-vulkan-sdk-1.4.309.0}"
VVL_ASSET="android-binaries-${VVL_TAG}.zip"
VVL_URL="https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases/download/${VVL_TAG}/${VVL_ASSET}"
VVL_SHA256_SLOT="PENDING_NETWORK_PIN"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --json)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --json requires an output path" >&2
                exit 2
            fi
            JSON_OUT="$2"
            shift 2
            ;;
        --tag)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --tag requires a release tag" >&2
                exit 2
            fi
            VVL_TAG="$2"
            VVL_ASSET="android-binaries-${VVL_TAG}.zip"
            VVL_URL="https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases/download/${VVL_TAG}/${VVL_ASSET}"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") --dry-run [--json <out.json>] [--tag <release_tag>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ "$DRY_RUN" -ne 1 ]]; then
    echo "[ERROR] Network fetch disabled during offline Phase 0; pass --dry-run." >&2
    exit 1
fi

python3 - "$VVL_TAG" "$VVL_ASSET" "$VVL_URL" "$VVL_SHA256_SLOT" "$JSON_OUT" <<'PYEOF'
import json
import os
import pathlib
import sys

tag, asset, url, sha_slot, json_out = sys.argv[1:6]
report = {
    "schema_version": "2.1.0",
    "component": "KhronosGroup/Vulkan-ValidationLayers",
    "abi": "arm64-v8a",
    "target_so": "libVkLayer_khronos_validation.so",
    "ndk_version": pathlib.Path(os.environ.get("ANDROID_NDK_HOME", "28.2.13676358")).name,
    "release_tag": tag,
    "asset": asset,
    "url": url,
    "sha256_expected": sha_slot,
    "dry_run": True,
    "downloaded": False,
}
rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    p = pathlib.Path(json_out)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(rendered + "\n", encoding="utf-8")
print(rendered)
PYEOF
