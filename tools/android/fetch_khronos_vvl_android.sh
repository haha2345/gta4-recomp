#!/usr/bin/env bash
# tools/android/fetch_khronos_vvl_android.sh
#
# Fetcher & verifier for official Khronos Vulkan-ValidationLayers Android arm64-v8a
# binary (libVkLayer_khronos_validation.so), required by the y700VvlAudit APK variant
# because Android NDK 28.2.13676358 does not bundle prebuilt VVL .so libraries.
#
# Clean-room & portability invariants (D-C1):
#   - Default release tag >= vulkan-sdk-1.4.313.0 (pinned to vulkan-sdk-1.4.341.0).
#   - --dry-run NEVER touches the network and writes dry_run=true, downloaded=false.
#   - --fetch downloads & extracts the .zip strictly inside ${TMPDIR:-/tmp}, verifies
#     both archive and .so SHA-256 digests, copies libVkLayer_khronos_validation.so to
#     build/third_party/khronos_vvl/arm64-v8a/, deletes the temporary archive/dir
#     immediately (repo_zip_residue == 0), audits ARM64 ISA (SVE/MOPS/CSSC == 0), and
#     verifies VK_QCOM_tile_memory_heap + VK_QCOM_tile_shading extension support.
#   - Pure macOS /bin/bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck disable=SC1090
source "$SCRIPT_DIR/_env.sh"

MODE=""
JSON_OUT=""
DEFAULT_TAG="vulkan-sdk-1.4.341.0"
DEFAULT_ZIP_SHA256="b47aa5c4a65d9787ef051276587f50cfd70dcd822a8c1b7d4d4a92e28e993459"
DEFAULT_SO_SHA256="a11e2d33f8473fdc50cde07d50c330c23de88223a2c5f566ccabe62f0ffe2308"

VVL_TAG="${GTA4_VVL_RELEASE_TAG:-$DEFAULT_TAG}"
EXPECTED_ZIP_SHA256="${GTA4_VVL_ZIP_SHA256:-}"
EXPECTED_SO_SHA256="${GTA4_VVL_SO_SHA256:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run)
            if [[ -n "$MODE" && "$MODE" != "dry-run" ]]; then
                echo "[ERROR] --dry-run and --fetch are mutually exclusive" >&2
                exit 2
            fi
            MODE="dry-run"
            shift
            ;;
        --fetch)
            if [[ -n "$MODE" && "$MODE" != "fetch" ]]; then
                echo "[ERROR] --dry-run and --fetch are mutually exclusive" >&2
                exit 2
            fi
            MODE="fetch"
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
                echo "[ERROR] --tag requires a release tag (e.g. vulkan-sdk-1.4.341.0)" >&2
                exit 2
            fi
            VVL_TAG="$2"
            shift 2
            ;;
        --zip-sha256)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --zip-sha256 requires a 64-hex digest" >&2
                exit 2
            fi
            EXPECTED_ZIP_SHA256="$2"
            shift 2
            ;;
        --so-sha256)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --so-sha256 requires a 64-hex digest" >&2
                exit 2
            fi
            EXPECTED_SO_SHA256="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") <--dry-run|--fetch> [--json <out.json>] [--tag <release_tag>] [--zip-sha256 <hex>] [--so-sha256 <hex>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ -z "$MODE" ]]; then
    echo "[ERROR] Specify either --dry-run or --fetch" >&2
    exit 2
fi

VVL_VER="${VVL_TAG#vulkan-sdk-}"
VVL_VER="${VVL_VER#v}"
VVL_ASSET="android-binaries-${VVL_VER}.zip"
VVL_URL="https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases/download/${VVL_TAG}/${VVL_ASSET}"

if [[ "$VVL_TAG" == "$DEFAULT_TAG" ]]; then
    if [[ -z "$EXPECTED_ZIP_SHA256" ]]; then
        EXPECTED_ZIP_SHA256="$DEFAULT_ZIP_SHA256"
    fi
    if [[ -z "$EXPECTED_SO_SHA256" ]]; then
        EXPECTED_SO_SHA256="$DEFAULT_SO_SHA256"
    fi
fi

# Enforce minimum Khronos VVL version >= 1.4.313.0 (required for QCOM tile extensions)
python3 - "$VVL_VER" <<'PYEOF'
import re
import sys

ver = sys.argv[1]
m = re.match(r"^(\d+)\.(\d+)\.(\d+)(?:\.(\d+))?$", ver)
if not m:
    sys.stderr.write(f"[ERROR] Invalid Khronos VVL version '{ver}' (expected X.Y.Z[.W])\n")
    sys.exit(2)
parts = tuple(int(m.group(i) or "0") for i in range(1, 5))
if parts < (1, 4, 313, 0):
    sys.stderr.write(f"[ERROR] Khronos VVL version {ver} is older than required 1.4.313.0\n")
    sys.exit(2)
PYEOF

DEST_DIR="$REPO_ROOT/build/third_party/khronos_vvl/arm64-v8a"
DEST_SO="$DEST_DIR/libVkLayer_khronos_validation.so"

if [[ "$MODE" == "dry-run" ]]; then
    python3 - "$REPO_ROOT" "$VVL_TAG" "$VVL_ASSET" "$VVL_URL" "${EXPECTED_SO_SHA256:-PENDING_NETWORK_PIN}" "${EXPECTED_ZIP_SHA256:-PENDING_NETWORK_PIN}" "$DEST_SO" "$JSON_OUT" <<'PYEOF'
import json
import os
import pathlib
import sys

repo_root = pathlib.Path(sys.argv[1]).resolve()
tag, asset, url, so_sha_exp, zip_sha_exp, dest_so, json_out = sys.argv[2:9]
report = {
    "schema_version": "2.1.0",
    "component": "KhronosGroup/Vulkan-ValidationLayers",
    "abi": "arm64-v8a",
    "target_so": "libVkLayer_khronos_validation.so",
    "target_path": os.path.relpath(dest_so, repo_root),
    "ndk_version": pathlib.Path(os.environ.get("ANDROID_NDK_HOME", "28.2.13676358")).name,
    "release_tag": tag,
    "asset": asset,
    "url": url,
    "zip_sha256_expected": zip_sha_exp,
    "sha256_expected": so_sha_exp,
    "dry_run": True,
    "downloaded": False,
}
rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    p = pathlib.Path(json_out)
    if not p.is_absolute():
        p = repo_root / p
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(rendered + "\n", encoding="utf-8")
print(rendered)
PYEOF
    exit 0
fi

# --fetch mode: fail-closed if expected SHA-256 digests are not pinned
if [[ -z "$EXPECTED_ZIP_SHA256" || -z "$EXPECTED_SO_SHA256" ]]; then
    echo "[ERROR] --fetch requires pinned --zip-sha256 and --so-sha256 for tag '$VVL_TAG'" >&2
    exit 2
fi

TMP_BASE="${TMPDIR:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
WORK_TMP="$(mktemp -d "${TMP_BASE}/gta4_khronos_vvl.XXXXXX")"
cleanup_tmp() {
    if [[ -n "${WORK_TMP:-}" && -d "$WORK_TMP" ]]; then
        rm -rf "$WORK_TMP"
    fi
}
trap cleanup_tmp EXIT

ZIP_PATH="$WORK_TMP/$VVL_ASSET"
UNZIP_DIR="$WORK_TMP/extracted"
mkdir -p "$UNZIP_DIR"

echo "[VVL-FETCH] Downloading $VVL_URL -> $ZIP_PATH" >&2
curl -fsSL --retry 3 --connect-timeout 20 -o "$ZIP_PATH" "$VVL_URL"

ACTUAL_ZIP_SHA256="$(gta4_sha256 "$ZIP_PATH")"
ZIP_SHA_OK=0
if [[ "$ACTUAL_ZIP_SHA256" == "$EXPECTED_ZIP_SHA256" ]]; then
    ZIP_SHA_OK=1
else
    echo "[ERROR] Archive SHA-256 mismatch: expected=$EXPECTED_ZIP_SHA256 actual=$ACTUAL_ZIP_SHA256" >&2
    exit 1
fi

unzip -q "$ZIP_PATH" -d "$UNZIP_DIR"
EXTRACTED_SO="$(find "$UNZIP_DIR" -type f -path '*/arm64-v8a/libVkLayer_khronos_validation.so' | head -n 1)"
if [[ -z "$EXTRACTED_SO" || ! -f "$EXTRACTED_SO" ]]; then
    echo "[ERROR] arm64-v8a/libVkLayer_khronos_validation.so not found in $VVL_ASSET" >&2
    exit 1
fi

mkdir -p "$DEST_DIR"
cp -f "$EXTRACTED_SO" "$DEST_SO"

# Delete .zip and extraction directory immediately before repository residue check
rm -rf "$WORK_TMP"
WORK_TMP=""

ACTUAL_SO_SHA256="$(gta4_sha256 "$DEST_SO")"
SO_BYTES="$(gta4_stat_bytes "$DEST_SO")"
SO_SHA_OK=0
if [[ "$ACTUAL_SO_SHA256" == "$EXPECTED_SO_SHA256" ]]; then
    SO_SHA_OK=1
else
    echo "[ERROR] libVkLayer_khronos_validation.so SHA-256 mismatch: expected=$EXPECTED_SO_SHA256 actual=$ACTUAL_SO_SHA256" >&2
    exit 1
fi

set +e
ISA_OUT="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$DEST_SO" 2>&1)"
ISA_RC=$?
set -e
echo "$ISA_OUT" >&2

python3 - \
    "$REPO_ROOT" \
    "$VVL_TAG" \
    "$VVL_ASSET" \
    "$VVL_URL" \
    "$EXPECTED_ZIP_SHA256" \
    "$ACTUAL_ZIP_SHA256" \
    "$ZIP_SHA_OK" \
    "$EXPECTED_SO_SHA256" \
    "$ACTUAL_SO_SHA256" \
    "$SO_SHA_OK" \
    "$DEST_SO" \
    "$SO_BYTES" \
    "$ISA_RC" \
    "$ISA_OUT" \
    "$JSON_OUT" <<'PYEOF'
import json
import os
import pathlib
import re
import sys

(
    repo_root_s,
    tag,
    asset,
    url,
    zip_sha_exp,
    zip_sha_act,
    zip_sha_ok_s,
    so_sha_exp,
    so_sha_act,
    so_sha_ok_s,
    dest_so_s,
    so_bytes_s,
    isa_rc_s,
    isa_out,
    json_out,
) = sys.argv[1:16]

repo_root = pathlib.Path(repo_root_s).resolve()
dest_so = pathlib.Path(dest_so_s).resolve()
so_bytes = int(so_bytes_s)
isa_rc = int(isa_rc_s)
sha256_verified = (int(zip_sha_ok_s) == 1) and (int(so_sha_ok_s) == 1) and (zip_sha_act == zip_sha_exp) and (so_sha_act == so_sha_exp)

m_isa = re.search(r"SVE=(\d+)\s+MOPS=(\d+)\s+CSSC=(\d+)", isa_out)
if m_isa:
    sve, mops, cssc = int(m_isa.group(1)), int(m_isa.group(2)), int(m_isa.group(3))
else:
    sve, mops, cssc = -1, -1, -1
m_insns = re.search(r"insns=(\d+)", isa_out)
insn_count = int(m_insns.group(1)) if m_insns else 0
isa_clean = (isa_rc == 0) and (sve == 0) and (mops == 0) and (cssc == 0) and (insn_count > 0)

blob = dest_so.read_bytes()
has_tile_mem_heap = b"VK_QCOM_tile_memory_heap" in blob
has_tile_shading = b"VK_QCOM_tile_shading" in blob
has_tile_props = b"VK_QCOM_tile_properties" in blob
supports_qcom_tile_exts = bool(has_tile_mem_heap and has_tile_shading)

# Check repository tree for any VVL archive residue anywhere (including build/)
# plus any .zip in tracked/non-ignored repo directories or build/third_party & build/android_arm64
zip_residues = []
vvl_zip_pat = re.compile(r"(android-binaries|khronos|vvl|validation)", re.IGNORECASE)
for dp, dns, fns in os.walk(repo_root):
    dns[:] = [d for d in dns if d != ".git"]
    rel_dir = pathlib.Path(dp).relative_to(repo_root).as_posix()
    in_ignored_non_android_build = (
        rel_dir.startswith("build/")
        and not rel_dir.startswith("build/third_party")
        and not rel_dir.startswith("build/android")
    )
    for fn in fns:
        if not fn.lower().endswith(".zip"):
            continue
        if in_ignored_non_android_build and not vvl_zip_pat.search(fn):
            continue
        rel = (pathlib.Path(dp) / fn).relative_to(repo_root).as_posix()
        zip_residues.append(rel)

repo_zip_residue = len(zip_residues)
all_ok = (
    sha256_verified
    and isa_clean
    and supports_qcom_tile_exts
    and repo_zip_residue == 0
    and dest_so.is_file()
    and so_bytes > 0
)

report = {
    "schema_version": "2.1.0",
    "milestone": "MC.1.2",
    "decision": "D-C1",
    "component": "KhronosGroup/Vulkan-ValidationLayers",
    "abi": "arm64-v8a",
    "target_so": "libVkLayer_khronos_validation.so",
    "target_path": dest_so.relative_to(repo_root).as_posix(),
    "so_bytes": so_bytes,
    "ndk_version": pathlib.Path(os.environ.get("ANDROID_NDK_HOME", "28.2.13676358")).name,
    "release_tag": tag,
    "asset": asset,
    "url": url,
    "zip_sha256_expected": zip_sha_exp,
    "zip_sha256_actual": zip_sha_act,
    "sha256_expected": so_sha_exp,
    "sha256_actual": so_sha_act,
    "sha256_verified": sha256_verified,
    "isa_exit_code": isa_rc,
    "sve": sve,
    "mops": mops,
    "cssc": cssc,
    "insn_count": insn_count,
    "isa_clean": isa_clean,
    "qcom_tile_memory_heap": has_tile_mem_heap,
    "qcom_tile_shading": has_tile_shading,
    "qcom_tile_properties": has_tile_props,
    "supports_qcom_tile_exts": supports_qcom_tile_exts,
    "repo_zip_residue": repo_zip_residue,
    "repo_zip_residue_files": zip_residues,
    "dry_run": False,
    "downloaded": True,
    "status": "PASS" if all_ok else "FAIL",
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    if not out_p.is_absolute():
        out_p = repo_root / out_p
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")
print(rendered)
if not all_ok:
    sys.exit(1)
PYEOF
