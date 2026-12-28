#!/usr/bin/env bash
# tools/android/deploy_y700.sh
#
# One-command macOS/Linux ADB deployment & BYOG tar-stream sync for
# Lenovo Legion Y700 Gen5 (TB323FU, SM8850P, Adreno 840, Android 16).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

APK_PATH=""
SERIAL="${GTA4_ADB_SERIAL:-}"
GAME_DIR="${GTA4_GAME_DIR:-$REPO_ROOT/../Grand Theft Auto IV-TCE}"
DEVICE_DIR="${GTA4_DEVICE_DIR:-/sdcard/Download/GTAIV}"
PUSH_BYOG=0
LAUNCH_APP=1
TAIL_LOGCAT=1
PKG_NAME="com.gta4recomp"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --apk)         APK_PATH="$2"; shift 2 ;;
        --serial|-s)   SERIAL="$2"; shift 2 ;;
        --game-dir)    GAME_DIR="$2"; shift 2 ;;
        --device-dir)  DEVICE_DIR="$2"; shift 2 ;;
        --push-byog)   PUSH_BYOG=1; shift ;;
        --skip-launch) LAUNCH_APP=0; shift ;;
        --no-tail)     TAIL_LOGCAT=0; shift ;;
        --tail)        TAIL_LOGCAT=1; shift ;;
        -h|--help)
            echo "Usage: $0 [--apk <path>] [--serial <id>] [--game-dir <dir>] [--device-dir <path>] [--push-byog] [--skip-launch] [--no-tail]"
            exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            exit 2 ;;
    esac
done

if [[ -z "$APK_PATH" ]]; then
    if [[ -f "$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk" ]]; then
        APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
    elif [[ -f "$REPO_ROOT/build/android_arm64/gta4-recomp-y700-debug.apk" ]]; then
        APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-debug.apk"
    else
        APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-rp6.apk"
    fi
fi

if [[ ! -f "$APK_PATH" ]]; then
    echo "[ERR] APK not found at $APK_PATH. Run ./tools/android/build_apk.sh first." >&2
    exit 1
fi

ADB_ARGS=()
if [[ -n "$SERIAL" ]]; then
    ADB_ARGS=(-s "$SERIAL")
fi

adb_cmd() {
    "$ADB_BIN" "${ADB_ARGS[@]}" "$@"
}

echo "=== [1/5] Checking ADB Device ==="
"$ADB_BIN" devices -l
if [[ -z "$SERIAL" ]]; then
    DEV_LINE="$("$ADB_BIN" devices | awk '$2 == "device" {print $1; exit}')"
    if [[ -z "$DEV_LINE" ]]; then
        echo "[ERR] No authorized Android device connected via $ADB_BIN." >&2
        exit 1
    fi
    SERIAL="$DEV_LINE"
    ADB_ARGS=(-s "$SERIAL")
fi
echo "[OK] Target serial: $SERIAL ($(adb_cmd shell getprop ro.product.model | tr -d '\r'))"

echo ""
echo "=== [2/5] Installing APK ($APK_PATH) ==="
adb_cmd install -r "$APK_PATH"
adb_cmd shell appops set --uid "$PKG_NAME" MANAGE_EXTERNAL_STORAGE allow 2>/dev/null || true
adb_cmd shell cmd game mode performance "$PKG_NAME" >/dev/null 2>&1 || true
echo "[OK] Installed $PKG_NAME and granted MANAGE_EXTERNAL_STORAGE."

if [[ "$PUSH_BYOG" -eq 1 ]]; then
    echo ""
    echo "=== [3/5] Streaming BYOG Assets via single uncompressed tar stream -> $DEVICE_DIR ==="
    if [[ ! -f "$GAME_DIR/GTAIV.exe" ]]; then
        echo "[ERR] GTAIV.exe not found in $GAME_DIR" >&2
        exit 1
    fi
    COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --exclude='.DS_Store' -cf - -C "$GAME_DIR" . | \
        adb_cmd shell "mkdir -p '$DEVICE_DIR' && tar -xf - -C '$DEVICE_DIR'"
fi

echo ""
echo "=== [4/5] Verifying Device BYOG Directory ($DEVICE_DIR) ==="
VERIFY_OUT="$(adb_cmd shell "
for f in GTAIV.exe common/text/american.gxt TLAD/common/text/american.gxt TBoGT/common/text/american.gxt; do
  if [ -f '$DEVICE_DIR/'\$f ]; then echo OK:\$f; else echo MISSING:\$f; fi
done
if [ -d '$DEVICE_DIR/pc' ]; then echo OK:pc/; else echo MISSING:pc/; fi
")"
printf '%s\n' "$VERIFY_OUT"

if [[ "$LAUNCH_APP" -eq 1 ]]; then
    echo ""
    echo "=== [5/5] Launching $PKG_NAME/.MainActivity ==="
    adb_cmd logcat -c || true
    adb_cmd shell am start -W -n "$PKG_NAME/.MainActivity"
    if [[ "$TAIL_LOGCAT" -eq 1 ]]; then
        echo "--- Streaming logcat (Ctrl+C to stop) ---"
        exec "$ADB_BIN" "${ADB_ARGS[@]}" logcat -v time -s GTA4Native GTA4JNI GTA4Adreno GTA4Input GTA4Sched SDL
    fi
fi
