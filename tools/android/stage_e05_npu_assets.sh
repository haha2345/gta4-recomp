#!/usr/bin/env bash
# Stage Qualcomm Hexagon HTP v81 QNN runtime libraries and AMD FSR 4.1.1 Full / 4.1.2 Lite
# assets from a local read-only Winlator-NeuralScale checkout onto:
#   1. Local temp opt-in jniLibs dir (/tmp/gta4_exp_qnn_jni/arm64-v8a/) for E05 APK builds
#      (NEVER committed to git, NEVER bundled into default/main APK builds!)
#   2. Device runtime folder (/sdcard/Download/GTAIV/_y700_userdata/exp_npu/) for ADSP skel,
#      SPIR-V shaders, and .wpack weights (synced by MainActivity into filesDir/exp_npu on demand).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/_env.sh"

REF_REPO="${GTA4_E05_REF_REPO:-/tmp/exp_refs/Winlator-NeuralScale}"
LOCAL_QNN_JNI_DIR="${GTA4_EXP_QNN_JNI_DIR:-/tmp/gta4_exp_qnn_jni}"
DEV_EXP_NPU_DIR="${Y700_GAME_DIR:-/sdcard/Download/GTAIV}/_y700_userdata/exp_npu"
SKIP_DEVICE=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ref-repo)    REF_REPO="$2"; shift 2 ;;
        --jni-out)     LOCAL_QNN_JNI_DIR="$2"; shift 2 ;;
        --skip-device) SKIP_DEVICE=1; shift ;;
        *) echo "[ERR] Unknown argument: $1" >&2; exit 2 ;;
    esac
done

JNI_SRC="$REF_REPO/app/src/main/jniLibs/arm64-v8a"
ASSET_SRC="$REF_REPO/app/src/main/assets/fsr4"

for req in \
    "$JNI_SRC/libQnnHtp.so" \
    "$JNI_SRC/libQnnHtpPrepare.so" \
    "$JNI_SRC/libQnnHtpV81Stub.so" \
    "$JNI_SRC/libQnnSystem.so" \
    "$ASSET_SRC/adsp/libQnnHtpV81Skel.so" \
    "$ASSET_SRC/fsr412_lite/weights.bin" \
    "$ASSET_SRC/fsr412_lite/fsr412_lite_zc_s8.wpack" \
    "$ASSET_SRC/fsr411_full/performance/initializers.bin" \
    "$ASSET_SRC/fsr411_full/performance/fsr411_full_zc_s8.wpack"; do
    if [[ ! -f "$req" ]]; then
        echo "[ERR] Missing required E05 reference asset: $req" >&2
        exit 1
    fi
done

echo "[E05] Staging opt-in QNN HTP v81 ARM64 jniLibs -> $LOCAL_QNN_JNI_DIR/arm64-v8a/"
mkdir -p "$LOCAL_QNN_JNI_DIR/arm64-v8a"
for lib in libQnnHtp.so libQnnHtpPrepare.so libQnnHtpV81Stub.so libQnnSystem.so; do
    cp -f "$JNI_SRC/$lib" "$LOCAL_QNN_JNI_DIR/arm64-v8a/$lib"
done
ls -lh "$LOCAL_QNN_JNI_DIR/arm64-v8a/"

if [[ "$SKIP_DEVICE" -eq 1 ]]; then
    echo "[E05] --skip-device set; local QNN jniLibs staged cleanly."
    exit 0
fi

if ! "$ADB" get-state >/dev/null 2>&1; then
    echo "[ERR] No Y700 ADB device detected." >&2
    exit 1
fi

echo "[E05] Pushing ADSP v81 skel + FSR 4.1.2 Lite + FSR 4.1.1 Full assets -> $DEV_EXP_NPU_DIR"
"$ADB" shell "mkdir -p '$DEV_EXP_NPU_DIR/adsp' '$DEV_EXP_NPU_DIR/fsr412_lite' '$DEV_EXP_NPU_DIR/fsr411_full/performance' '$DEV_EXP_NPU_DIR/v81'"
"$ADB" push "$ASSET_SRC/adsp/libQnnHtpV81Skel.so" "$DEV_EXP_NPU_DIR/adsp/libQnnHtpV81Skel.so" >/dev/null
"$ADB" push "$ASSET_SRC/fsr412_lite/." "$DEV_EXP_NPU_DIR/fsr412_lite/" >/dev/null
"$ADB" push "$ASSET_SRC/fsr411_full/performance/." "$DEV_EXP_NPU_DIR/fsr411_full/performance/" >/dev/null

echo "[E05] Verifying staged files on Y700..."
"$ADB" shell "ls -lh '$DEV_EXP_NPU_DIR/adsp/libQnnHtpV81Skel.so' '$DEV_EXP_NPU_DIR/fsr412_lite/fsr412_lite_zc_s8.wpack' '$DEV_EXP_NPU_DIR/fsr411_full/performance/fsr411_full_zc_s8.wpack'"
echo "[E05] Staging COMPLETE."
