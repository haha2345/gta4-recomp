#!/usr/bin/env bash
# tools/android/run_efficiency_ablation.sh
#
# Plugged-in Bypass-Charging Efficiency & Ablation Harness for Lenovo Legion Y700 Gen 5
# (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Invariants:
#   - Pure macOS (/bin/bash 3.2 + BSD userland) compatible.
#   - Sources tools/android/_env.sh and invokes "$ADB" (never bare adb).
#   - Every on-device toybox sha256sum carries '# [on-device-toybox]'.
#   - Zero physical unplugging: requires plugged-in + Legion Bypass Charging active.
#   - Strictly runs with userdata_profile=qa and verifies player_untouched == true.
#   - Pre-run HIL cooldown gate (batt_c <= 31.0C, soc_c <= 42.0C) via y700_hil_cooldown_wrapper.sh.
#   - Hard <= 600s run cap + trap am force-stop com.gta4recomp + restore display/volume settings.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

PKG_NAME="com.gta4recomp"
ACTIVITY_NAME="$PKG_NAME/.MainActivity"
DEVICE_GAME_DIR="${GTA4_DEVICE_DIR:-/sdcard/Download/GTAIV}"
VAULT_ROOT="$DEVICE_GAME_DIR/_y700_userdata"
PLAYER_SAVES_DIR="$VAULT_ROOT/saves"
PLAYER_PREFS_JSON="$VAULT_ROOT/launcher_prefs.json"
PLAYER_TOUCH_DIR="$VAULT_ROOT/touch_profiles"
QA_SANDBOX_DIR="$VAULT_ROOT/qa_sandbox"
QA_STAGING_DIR="$QA_SANDBOX_DIR/_staging_exp"
DEV_TELEM_DIR="$VAULT_ROOT/telemetry"
SAVE_CORPUS_DIR="${GTA4_SAVE_CORPUS_DIR:-$REPO_ROOT/..}"
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"

# Y700 200 nits = 62/255; STREAM_MUSIC 50% = 8/15
SOP_BRIGHTNESS_200NITS=62
SOP_VOLUME_50PCT=8

EXP_ID="B0"
PROFILE="bal60"
SCENES_ARG="SC1_SJ_DAY,SC2_DRIVE,SC3_RAIN_WATER,SC4_TBOGT_NIGHT"
DURATION_SECS=90
EXTRA_ENV=""
UPSCALER_OVERRIDE=""
FPS_OVERRIDE=""
PRESET_OVERRIDE=""
POWER_MODE_OVERRIDE=""
BASELINE_JSON=""
SIMPLEPERF_SECS=30
OUT_JSON=""
ARTIFACTS_DIR=""
DRY_RUN=0
SKIP_COOLDOWN=0
REQUIRE_VVL=0

usage() {
    cat <<'EOF'
Usage: tools/android/run_efficiency_ablation.sh [options]

Options:
  --exp <ID>              Experiment ID (e.g. B0, E01, E02_m7, S1; default: B0)
  --profile <name>        Preset profile: eco60 | bal60 | turbo90 | custom (default: bal60)
  --scenes <csv>          Comma-separated scenes from:
                            SC1_SJ_DAY,SC2_DRIVE,SC3_RAIN_WATER,SC4_TBOGT_NIGHT
                          (default: all 4)
  --duration <secs>       Steady-state collection seconds per scene (default: 90; thermal: 180)
  --extra-env "<k=v,...>" Comma-separated GTA4_EXP_* / env overrides passed in dxvk_env
  --upscaler <name>       Override GTA4_UPSCALER (sgsr1|sgsr2|fsr1|...)
  --fps <hz>              Override target maxFps (60|90|120)
  --preset <0|1|2>        Override quality tier preset
  --power-mode <0|1|2>    Override gpu_power_mode
  --baseline <json>       Baseline exp_B0.json (default: docs/experiments/evidence/exp_B0.json if exp!=B0)
  --simpleperf-secs <N>   simpleperf stat duration on SC1_SJ_DAY (default: 30; 0=off)
  --out-json <path>       Output JSON (default: docs/experiments/evidence/exp_<ID>.json)
  --artifacts-dir <dir>   Local artifacts dir (default: build/exp_ablation/<ID>)
  --require-vvl           Require vvl_errors==0 in analyzer verdict
  --skip-cooldown         Skip HIL cooldown wait (debug only)
  --dry-run               Validate config & save archives without touching device
  -h, --help              Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --exp)             EXP_ID="$2"; shift 2 ;;
        --profile)         PROFILE="$2"; shift 2 ;;
        --scenes)          SCENES_ARG="$2"; shift 2 ;;
        --duration)        DURATION_SECS="$2"; shift 2 ;;
        --extra-env)       EXTRA_ENV="$2"; shift 2 ;;
        --upscaler)        UPSCALER_OVERRIDE="$2"; shift 2 ;;
        --fps)             FPS_OVERRIDE="$2"; shift 2 ;;
        --preset)          PRESET_OVERRIDE="$2"; shift 2 ;;
        --power-mode)      POWER_MODE_OVERRIDE="$2"; shift 2 ;;
        --baseline)        BASELINE_JSON="$2"; shift 2 ;;
        --simpleperf-secs) SIMPLEPERF_SECS="$2"; shift 2 ;;
        --out-json)        OUT_JSON="$2"; shift 2 ;;
        --artifacts-dir)   ARTIFACTS_DIR="$2"; shift 2 ;;
        --require-vvl)     REQUIRE_VVL=1; shift ;;
        --skip-cooldown)   SKIP_COOLDOWN=1; shift ;;
        --dry-run)         DRY_RUN=1; shift ;;
        -h|--help)         usage; exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            usage >&2
            exit 2 ;;
    esac
done

if [[ "$DURATION_SECS" -lt 15 ]]; then
    DURATION_SECS=15
fi
if [[ "$DURATION_SECS" -gt 300 ]]; then
    echo "[ERR] --duration must be <= 300s (total run must stay <= 600s)." >&2
    exit 2
fi

if [[ -z "$OUT_JSON" ]]; then
    OUT_JSON="$REPO_ROOT/docs/experiments/evidence/exp_${EXP_ID}.json"
fi
if [[ -z "$ARTIFACTS_DIR" ]]; then
    ARTIFACTS_DIR="$REPO_ROOT/build/exp_ablation/${EXP_ID}"
fi
if [[ -z "$BASELINE_JSON" && "$EXP_ID" != "B0" && "$EXP_ID" != B0_* ]]; then
    if [[ -f "$REPO_ROOT/docs/experiments/evidence/exp_B0.json" ]]; then
        BASELINE_JSON="$REPO_ROOT/docs/experiments/evidence/exp_B0.json"
    fi
fi

# Resolve profile defaults
PROF_PRESET=1
PROF_POWER=1
PROF_FPS=60
PROF_OP_MODE="balanced"
PROF_UPSCALER="sgsr2"
case "$PROFILE" in
    eco60)
        PROF_PRESET=0; PROF_POWER=0; PROF_FPS=60; PROF_OP_MODE="eco_battery"; PROF_UPSCALER="sgsr" ;;
    bal60)
        PROF_PRESET=1; PROF_POWER=1; PROF_FPS=60; PROF_OP_MODE="balanced"; PROF_UPSCALER="sgsr2" ;;
    turbo90)
        PROF_PRESET=2; PROF_POWER=2; PROF_FPS=90; PROF_OP_MODE="bypass_turbo"; PROF_UPSCALER="sgsr2" ;;
    custom)
        PROF_PRESET=1; PROF_POWER=1; PROF_FPS=60; PROF_OP_MODE="balanced"; PROF_UPSCALER="" ;;
    *)
        echo "[ERR] Invalid --profile '$PROFILE' (expected eco60|bal60|turbo90|custom)" >&2
        exit 2 ;;
esac
if [[ -n "$PRESET_OVERRIDE" ]]; then PROF_PRESET="$PRESET_OVERRIDE"; fi
if [[ -n "$POWER_MODE_OVERRIDE" ]]; then PROF_POWER="$POWER_MODE_OVERRIDE"; fi
if [[ -n "$FPS_OVERRIDE" ]]; then PROF_FPS="$FPS_OVERRIDE"; fi
if [[ -n "$UPSCALER_OVERRIDE" ]]; then PROF_UPSCALER="$UPSCALER_OVERRIDE"; fi

IV_ARCHIVE="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
TBOGT_ARCHIVE="$SAVE_CORPUS_DIR/GTA4夜生活之曲全金牌全任务100%存档 .7z"

if [[ ! -f "$IV_ARCHIVE" ]]; then
    echo "[ERR] Missing IV save archive: $IV_ARCHIVE" >&2
    exit 1
fi
if [[ ! -f "$TBOGT_ARCHIVE" ]]; then
    echo "[ERR] Missing TBoGT save archive: $TBOGT_ARCHIVE" >&2
    exit 1
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[DRY-RUN] exp=$EXP_ID profile=$PROFILE preset=$PROF_PRESET power=$PROF_POWER fps=$PROF_FPS upscaler=${PROF_UPSCALER:-default}"
    echo "[DRY-RUN] scenes=$SCENES_ARG duration=${DURATION_SECS}s simpleperf=${SIMPLEPERF_SECS}s"
    echo "[DRY-RUN] extra_env=${EXTRA_ENV:-<none>}"
    echo "[DRY-RUN] out_json=$OUT_JSON artifacts_dir=$ARTIFACTS_DIR baseline=${BASELINE_JSON:-<none>}"
    echo "[DRY-RUN] archives OK: IV & TBoGT present"
    exit 0
fi

mkdir -p "$ARTIFACTS_DIR" "$(dirname "$OUT_JSON")"
TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_exp_${EXP_ID}.XXXXXX")"
ACTIVE_LOGCAT_PID=""
ORIG_BRIGHT_MODE=""
ORIG_BRIGHT_VAL=""
ORIG_VOL_MUSIC=""
ORIG_LOW_POWER=""
RESTORE_SETTINGS=0

force_stop_app() {
    set +e
    if "$ADB" get-state >/dev/null 2>&1; then
        "$ADB" shell am force-stop "$PKG_NAME" >/dev/null 2>&1
    fi
    set -e
}

stop_logcat_stream() {
    if [[ -n "$ACTIVE_LOGCAT_PID" ]]; then
        set +e
        kill "$ACTIVE_LOGCAT_PID" >/dev/null 2>&1
        wait "$ACTIVE_LOGCAT_PID" >/dev/null 2>&1
        set -e
        ACTIVE_LOGCAT_PID=""
    fi
}

cleanup() {
    stop_logcat_stream
    force_stop_app
    set +e
    if "$ADB" get-state >/dev/null 2>&1; then
        "$ADB" shell svc power stayon false >/dev/null 2>&1
        "$ADB" shell rm -rf "$QA_STAGING_DIR" "$QA_SANDBOX_DIR"/SGTA4* >/dev/null 2>&1
        if [[ "$RESTORE_SETTINGS" -eq 1 ]]; then
            if [[ -n "$ORIG_BRIGHT_MODE" && "$ORIG_BRIGHT_MODE" != "null" ]]; then
                "$ADB" shell settings put system screen_brightness_mode "$ORIG_BRIGHT_MODE" >/dev/null 2>&1
            fi
            if [[ -n "$ORIG_BRIGHT_VAL" && "$ORIG_BRIGHT_VAL" != "null" ]]; then
                "$ADB" shell settings put system screen_brightness "$ORIG_BRIGHT_VAL" >/dev/null 2>&1
            fi
            if [[ -n "$ORIG_VOL_MUSIC" ]]; then
                "$ADB" shell cmd media_session volume --stream 3 --set "$ORIG_VOL_MUSIC" >/dev/null 2>&1
            fi
            if [[ -n "$ORIG_LOW_POWER" && "$ORIG_LOW_POWER" != "null" ]]; then
                "$ADB" shell settings put global low_power "$ORIG_LOW_POWER" >/dev/null 2>&1
            fi
        fi
    fi
    set -e
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT INT TERM

check_device_and_bypass() {
    local state="" serial="" model=""
    set +e
    state="$("$ADB" get-state 2>/dev/null | tr -d '\r')"
    serial="$("$ADB" get-serialno 2>/dev/null | tr -d '\r')"
    model="$("$ADB" shell getprop ro.product.model 2>/dev/null | tr -d '\r')"
    set -e
    if [[ "$state" != "device" ]]; then
        echo "[ERR] No ADB device in 'device' state (got '$state'). Connect Y700 via USB-C." >&2
        exit 1
    fi
    if [[ "$model" != "TB323FU" ]]; then
        echo "[ERR] Connected device model '$model' != expected 'TB323FU'." >&2
        exit 1
    fi
    local batt_dump bypass_setting cur_ua status_str
    batt_dump="$("$ADB" shell dumpsys battery | tr -d '\r')"
    bypass_setting="$("$ADB" shell "settings get global intelligent_bypass_charging_value 2>/dev/null" | tr -d '\r[:space:]' || true)"
    cur_ua="$("$ADB" shell "cat /sys/class/power_supply/battery/current_now 2>/dev/null" | tr -d '\r[:space:]' || true)"
    status_str="$("$ADB" shell "cat /sys/class/power_supply/battery/status 2>/dev/null" | tr -d '\r' || true)"

    local plugged_ok=0
    if printf '%s\n' "$batt_dump" | grep -Eq 'AC powered: true|USB powered: true'; then
        plugged_ok=1
    fi
    if [[ "$plugged_ok" -ne 1 ]]; then
        echo "[ERR] Y700 is NOT plugged in! Plug in USB-C + enable Legion Bypass Charging." >&2
        exit 1
    fi
    if [[ "$bypass_setting" != "1" && "$status_str" != "Not charging" && "$status_str" != "Full" ]]; then
        echo "[ERR] Legion Bypass Charging is NOT active (intelligent_bypass_charging_value='${bypass_setting}', status='${status_str}', current_now='${cur_ua}'). Please enable Bypass Charging." >&2
        exit 1
    fi
    echo "[OK] Y700 TB323FU ($serial) verified: plugged=1 bypass_setting=${bypass_setting} status='${status_str}' current_now=${cur_ua:-?}uA"
}

lock_device_sop_settings() {
    ORIG_BRIGHT_MODE="$("$ADB" shell settings get system screen_brightness_mode 2>/dev/null | tr -d '\r' || true)"
    ORIG_BRIGHT_VAL="$("$ADB" shell settings get system screen_brightness 2>/dev/null | tr -d '\r' || true)"
    ORIG_LOW_POWER="$("$ADB" shell settings get global low_power 2>/dev/null | tr -d '\r' || true)"
    ORIG_VOL_MUSIC="$("$ADB" shell cmd media_session volume --stream 3 --get 2>/dev/null | sed -n 's/.*volume is \([0-9][0-9]*\).*/\1/p' | head -n 1 || true)"
    RESTORE_SETTINGS=1
    "$ADB" shell settings put system screen_brightness_mode 0 >/dev/null 2>&1 || true
    "$ADB" shell settings put system screen_brightness "$SOP_BRIGHTNESS_200NITS" >/dev/null 2>&1 || true
    "$ADB" shell settings put global low_power 0 >/dev/null 2>&1 || true
    "$ADB" shell cmd media_session volume --stream 3 --set "$SOP_VOLUME_50PCT" >/dev/null 2>&1 || true
    "$ADB" shell cmd game mode performance "$PKG_NAME" >/dev/null 2>&1 || true
    echo "[OK] Locked SOP environment: brightness=200nits(${SOP_BRIGHTNESS_200NITS}/255), auto_bright=0, low_power=0, vol=50%(${SOP_VOLUME_50PCT}/15)"
}

wake_device() {
    set +e
    "$ADB" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1
    "$ADB" shell wm dismiss-keyguard >/dev/null 2>&1
    "$ADB" shell svc power stayon usb >/dev/null 2>&1
    "$ADB" shell cmd statusbar collapse >/dev/null 2>&1
    sleep 1
    set -e
}

snapshot_player_vault_to_file() {
    local out_txt="$1"
    "$ADB" shell "
if [ -d '$PLAYER_SAVES_DIR' ]; then
  cd '$PLAYER_SAVES_DIR' && find . -type f | LC_ALL=C sort | while IFS= read -r rel; do
    sum=\$(sha256sum \"\$rel\" | awk '{print \$1}') # [on-device-toybox]
    sz=\$(wc -c < \"\$rel\" | tr -d ' ')
    printf 'saves/%s\t%s\t%s\n' \"\$rel\" \"\$sz\" \"\$sum\"
  done
fi
if [ -f '$PLAYER_PREFS_JSON' ]; then
  sum=\$(sha256sum '$PLAYER_PREFS_JSON' | awk '{print \$1}') # [on-device-toybox]
  sz=\$(wc -c < '$PLAYER_PREFS_JSON' | tr -d ' ')
  printf 'launcher_prefs.json\t%s\t%s\n' \"\$sz\" \"\$sum\"
fi
if [ -d '$PLAYER_TOUCH_DIR' ]; then
  cd '$PLAYER_TOUCH_DIR' && find . -type f | LC_ALL=C sort | while IFS= read -r rel; do
    sum=\$(sha256sum \"\$rel\" | awk '{print \$1}') # [on-device-toybox]
    sz=\$(wc -c < \"\$rel\" | tr -d ' ')
    printf 'touch_profiles/%s\t%s\t%s\n' \"\$rel\" \"\$sz\" \"\$sum\"
  done
fi
" | tr -d '\r' > "$out_txt"
}

run_cooldown_gate() {
    local out_file="$1"
    if [[ "$SKIP_COOLDOWN" -eq 1 ]]; then
        echo "[WARN] Skipping cooldown gate (--skip-cooldown)."
        return 0
    fi
    echo "[EXP:$EXP_ID] Checking Y700 HIL cooldown gate (batt<=31.0C, soc<=42.0C)..."
    force_stop_app
    local attempt=0
    while [[ "$attempt" -lt 36 ]]; do
        set +e
        bash "$REPO_ROOT/tools/android/y700_hil_cooldown_wrapper.sh" \
            --check-only \
            --gates "$GATES_PATH" \
            --out "$out_file"
        local rc=$?
        set -e
        if [[ "$rc" -eq 0 ]]; then
            echo "[EXP:$EXP_ID] Cooldown gate PASSED."
            return 0
        fi
        attempt=$((attempt + 1))
        echo "[EXP:$EXP_ID] Cooling down (attempt ${attempt}/36, sleeping 10s with screen off)..."
        set +e
        "$ADB" shell svc power stayon false >/dev/null 2>&1
        "$ADB" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1
        set -e
        sleep 10
    done
    echo "[ERR] Y700 failed to cool below gate threshold after 360s." >&2
    return 1
}

extract_save_bsdtar() {
    local archive_path="$1"
    local entry_name="$2"
    local dest_dir="$3"
    mkdir -p "$dest_dir"
    python3 - "$archive_path" "$entry_name" "$dest_dir" <<'PY'
import pathlib, subprocess, sys
archive, entry, dest = sys.argv[1], sys.argv[2], sys.argv[3]
proc = subprocess.run(["/usr/bin/bsdtar", "-xf", archive, "-C", dest, entry], capture_output=True, text=True)
if proc.returncode != 0:
    print(f"[ERR] bsdtar failed ({proc.returncode}): {proc.stderr}", file=sys.stderr)
    sys.exit(proc.returncode)
if not (pathlib.Path(dest) / entry).is_file():
    print(f"[ERR] Extracted save missing: {dest}/{entry}", file=sys.stderr)
    sys.exit(1)
PY
}

start_filtered_logcat() {
    local log_out="$1"
    stop_logcat_stream
    "$ADB" logcat -c >/dev/null 2>&1 || true
    : > "$log_out"
    "$ADB" logcat -v monotonic -s \
        GTA4JNI:I GTA4Native:I GTA4Adreno:I GTA4Sched:I GTA4VkAdreno:I GTA4VkOps:I \
        GTA4E05FSR4:I GTA4E06FG:I GTA4E07SW:I WinlatorFSR4NPU:I WinlatorFSR412Lite:I WinlatorFSR411Full:I \
        vulkan:W Validation:E AndroidRuntime:E DEBUG:F ActivityManager:W > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!
}

get_app_pid() {
    local pid_out=""
    set +e
    pid_out="$("$ADB" shell pidof "$PKG_NAME" 2>/dev/null | tr -d '\r' | awk '{print $1}')"
    set -e
    printf '%s' "$pid_out"
}

run_one_scene() {
    local sid="$1"
    local ep="" save_local="" save_name="" qa_scene="" is_bench=0
    case "$sid" in
        SC1_SJ_DAY)
            ep="iv"
            save_local="$TMP_WORK/saves/Backup/SGTA4102"
            save_name="SGTA4102"
            qa_scene="star_junction_day"
            ;;
        SC2_DRIVE)
            ep="iv"
            is_bench=1
            ;;
        SC3_RAIN_WATER)
            ep="iv"
            save_local="$TMP_WORK/saves/Backup/SGTA4102"
            save_name="SGTA4102"
            qa_scene="pos:-91.6/-952.9/4.12/22/4"
            ;;
        SC4_TBOGT_NIGHT)
            ep="tbogt"
            save_local="$TMP_WORK/saves/TBoGT-Backup/SGTA428"
            save_name="SGTA428"
            qa_scene="star_junction_night"
            ;;
        *)
            echo "[ERR] Unknown scene ID: '$sid'" >&2
            exit 2 ;;
    esac

    echo ""
    echo "=================================================================="
    echo " [EXP:$EXP_ID] Scene=$sid ep=$ep profile=$PROFILE duration=${DURATION_SECS}s"
    echo "=================================================================="

    local cd_out="$ARTIFACTS_DIR/${sid}_cooldown.json"
    local log_out="$ARTIFACTS_DIR/${sid}.log"
    local jsonl_out="$ARTIFACTS_DIR/${sid}.jsonl"
    local png_out="$ARTIFACTS_DIR/${sid}.png"
    local sp_out="$ARTIFACTS_DIR/${sid}_simpleperf.txt"
    local remote_jsonl="$DEV_TELEM_DIR/exp_${EXP_ID}_${sid}.jsonl"

    run_cooldown_gate "$cd_out"

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* '$remote_jsonl' && mkdir -p '$QA_STAGING_DIR' '$DEV_TELEM_DIR'" >/dev/null
    if [[ "$is_bench" -eq 0 ]]; then
        "$ADB" push "$save_local" "$QA_STAGING_DIR/$save_name" >/dev/null
    else
        "$ADB" shell "rm -f '$DEVICE_GAME_DIR/Benchmarks/Benchmark'*.txt 2>/dev/null || true" >/dev/null
    fi

    # Build safe max_run_secs: warmup/warp (<= 125s) + steady duration + 25s margin, capped <= 600
    local scene_duration="$DURATION_SECS"
    if [[ "$is_bench" -eq 1 && "$scene_duration" -gt 48 ]]; then
        # Official GTA IV -benchmark runs ~42-45s deterministic vehicle/city chase once 3D starts
        scene_duration=45
    fi
    local max_run_secs=$((scene_duration + 145))
    if [[ "$max_run_secs" -gt 600 ]]; then
        max_run_secs=600
    fi

    local dxvk_env="GTA4_EXP_ID=${EXP_ID},GTA4_EXP_TELEM_JSONL=${remote_jsonl},GTA4_MAX_RUN_SECS=${max_run_secs},GTA4_OPERATING_MODE=${PROF_OP_MODE}"
    if [[ -n "$PROF_UPSCALER" ]]; then
        dxvk_env="${dxvk_env},GTA4_UPSCALER=${PROF_UPSCALER}"
    fi
    if [[ -n "$qa_scene" ]]; then
        dxvk_env="${dxvk_env},GTA4_QA_SCENE=${qa_scene},GTA4_QA_LOCK_CAMERA=1"
    fi
    if [[ -n "$EXTRA_ENV" ]]; then
        dxvk_env="${dxvk_env},${EXTRA_ENV}"
    fi

    force_stop_app
    wake_device
    start_filtered_logcat "$log_out"

    local -a AM_CMD=(
        am start -W -n "$ACTIVITY_NAME"
        --ez autoLaunch true
        --ez skip_intro true
        --es userdata_profile qa
        --ei preset "$PROF_PRESET"
        --ei gpu_power_mode "$PROF_POWER"
        --ei maxFps "$PROF_FPS"
        --es episode "$ep"
        --es dxvk_env "$dxvk_env"
    )
    if [[ "$is_bench" -eq 1 ]]; then
        AM_CMD+=(--ez benchmark true)
    else
        AM_CMD+=(--ez benchmark false --es load_save "$QA_STAGING_DIR/$save_name")
    fi

    local am_shell_cmd="" arg escaped
    for arg in "${AM_CMD[@]}"; do
        escaped="${arg//\'/\'\\\'\'}"
        am_shell_cmd+="'$escaped' "
    done
    "$ADB" shell "$am_shell_cmd" > "$TMP_WORK/am_start_${sid}.out" 2>&1

    # Wait for 3D steady state
    local wait_s=0 steady_ready=0
    local max_wait=125
    while [[ "$wait_s" -lt "$max_wait" ]]; do
        sleep 2
        wait_s=$((wait_s + 2))
        local pid_now
        pid_now="$(get_app_pid)"
        if [[ -z "$pid_now" ]]; then
            echo "[ERR] $PKG_NAME exited prematurely while booting $sid (t=${wait_s}s)" >&2
            break
        fi
        if [[ "$is_bench" -eq 1 ]]; then
            # Wait for real 3D benchmark frames actively presenting (fdraws > 500, is_loading == 0, fps >= 10)
            local last_j
            last_j="$("$ADB" shell "tail -n 1 '$remote_jsonl' 2>/dev/null" | tr -d '\r' || true)"
            local cur_fd cur_load cur_fps_int
            cur_fd="$(printf '%s\n' "$last_j" | sed -n 's/.*"fdraws":\([0-9][0-9]*\).*/\1/p')"
            cur_load="$(printf '%s\n' "$last_j" | sed -n 's/.*"is_loading":\([0-9][0-9]*\).*/\1/p')"
            cur_fps_int="$(printf '%s\n' "$last_j" | sed -n 's/.*"fps":\([0-9][0-9]*\).*/\1/p')"
            if [[ "${cur_fd:-0}" -gt 500 && "${cur_load:-1}" -eq 0 && "${cur_fps_int:-0}" -ge 10 ]]; then
                echo "[EXP:$EXP_ID:$sid] Benchmark 3D active at t=${wait_s}s (fdraws=${cur_fd}, fps=${cur_fps_int})"
                steady_ready=1
                break
            fi
        else
            if grep -q '\[rgsc/QA\] Outdoor steady confirmed' "$log_out" 2>/dev/null; then
                echo "[EXP:$EXP_ID:$sid] Outdoor steady confirmed at t=${wait_s}s"
                steady_ready=1
                break
            fi
        fi
    done

    if [[ "$steady_ready" -ne 1 ]]; then
        echo "[WARN] Scene $sid did not hit steady marker within ${max_wait}s; proceeding with capture if alive."
    fi

    # Collect steady-state telemetry (+ optional simpleperf on SC1_SJ_DAY)
    local run_sp=0
    if [[ "$sid" == "SC1_SJ_DAY" && "$SIMPLEPERF_SECS" -gt 0 && "$scene_duration" -ge "$((SIMPLEPERF_SECS + 10))" ]]; then
        run_sp=1
    fi

    if [[ "$run_sp" -eq 1 ]]; then
        local pre_sp=5
        local post_sp=$((scene_duration - pre_sp - SIMPLEPERF_SECS))
        if [[ "$post_sp" -lt 2 ]]; then post_sp=2; fi
        sleep "$pre_sp"
        local events="cpu-cycles,instructions,branch-misses,raw-l1d-cache,raw-l1d-cache-refill"
        echo "[EXP:$EXP_ID:$sid] Capturing ${SIMPLEPERF_SECS}s simpleperf stat..."
        set +e
        "$ADB" shell "/system/bin/simpleperf stat --app $PKG_NAME -e $events --duration $SIMPLEPERF_SECS" > "$sp_out" 2>&1
        set -e
        sleep "$post_sp"
    else
        # For SC2_DRIVE (-benchmark), capture screenshot mid-chase (~12s into active 3D) so it's live action!
        if [[ "$is_bench" -eq 1 ]]; then
            sleep 12
            "$ADB" shell cmd statusbar collapse >/dev/null 2>&1 || true
            "$ADB" exec-out screencap -p > "$png_out" || true
            local rem=$((scene_duration - 12))
            if [[ "$rem" -gt 0 ]]; then
                local waited=0
                while [[ "$waited" -lt "$rem" ]]; do
                    sleep 2
                    waited=$((waited + 2))
                    if [[ -z "$(get_app_pid)" ]]; then break; fi
                    local has_btxt
                    has_btxt="$("$ADB" shell "ls '$DEVICE_GAME_DIR/Benchmarks/Benchmark'*.txt 2>/dev/null | head -n 1" | tr -d '\r' || true)"
                    if [[ -n "$has_btxt" ]]; then
                        echo "[EXP:$EXP_ID:$sid] Benchmark*.txt detected at +${waited}s"
                        break
                    fi
                done
            fi
        else
            sleep "$scene_duration"
        fi
    fi

    # Capture screenshot for non-benchmark scenes right at end of steady window (before force-stop)
    if [[ "$is_bench" -eq 0 ]]; then
        "$ADB" shell cmd statusbar collapse >/dev/null 2>&1 || true
        "$ADB" exec-out screencap -p > "$png_out" || true
    fi

    # Let final telemetry tick flush, then cleanly force-stop
    sleep 1
    force_stop_app
    sleep 1
    stop_logcat_stream

    # Pull remote 1 Hz JSONL
    if ! "$ADB" pull "$remote_jsonl" "$jsonl_out" >/dev/null 2>&1; then
        echo "[ERR] Failed to pull remote JSONL $remote_jsonl for $sid" >&2
        exit 1
    fi
    "$ADB" shell rm -f "$remote_jsonl" >/dev/null 2>&1 || true
    echo "[EXP:$EXP_ID:$sid] Saved JSONL=$(wc -l < "$jsonl_out" | tr -d ' ') lines, PNG=$(gta4_stat_bytes "$png_out" 2>/dev/null || echo 0) bytes"
}

check_device_and_bypass
lock_device_sop_settings

echo "[EXP:$EXP_ID] Extracting deterministic QA saves via bsdtar..."
extract_save_bsdtar "$IV_ARCHIVE" "Backup/SGTA4102" "$TMP_WORK/saves"
extract_save_bsdtar "$TBOGT_ARCHIVE" "TBoGT-Backup/SGTA428" "$TMP_WORK/saves"

VAULT_PRE="$TMP_WORK/vault_pre.txt"
VAULT_POST="$TMP_WORK/vault_post.txt"
snapshot_player_vault_to_file "$VAULT_PRE"

IFS=',' read -r -a SCENE_LIST <<< "$SCENES_ARG"
for sc in "${SCENE_LIST[@]}"; do
    sc_trim="$(printf '%s' "$sc" | tr -d '[:space:]')"
    [[ -n "$sc_trim" ]] || continue
    run_one_scene "$sc_trim"
done

snapshot_player_vault_to_file "$VAULT_POST"
PLAYER_UNTOUCHED="false"
if diff -q "$VAULT_PRE" "$VAULT_POST" >/dev/null 2>&1; then
    PLAYER_UNTOUCHED="true"
else
    echo "[ERR] Player userdata vault mutated during QA run!" >&2
fi

ANALYZE_ARGS=(
    --exp "$EXP_ID"
    --artifacts-dir "$ARTIFACTS_DIR"
    --scenes "$SCENES_ARG"
    --player-untouched "$PLAYER_UNTOUCHED"
    --profile "$PROFILE"
    --extra-env "$EXTRA_ENV"
    --out "$OUT_JSON"
)
if [[ -n "$BASELINE_JSON" && -f "$BASELINE_JSON" ]]; then
    ANALYZE_ARGS+=(--baseline "$BASELINE_JSON")
fi
if [[ "$REQUIRE_VVL" -eq 1 ]]; then
    ANALYZE_ARGS+=(--require-vvl)
fi

python3 "$REPO_ROOT/tools/qa/analyze_ablation.py" "${ANALYZE_ARGS[@]}"
