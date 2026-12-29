#!/usr/bin/env bash
# tools/android/y700_phaseE_verify.sh
#
# Pure macOS (/bin/bash 3.2 + BSD userland) real-device verification harness
# for GTA IV Recomp Phase E (ME.6.1 -> ME.6.2 -> ME.6.3) on Lenovo Legion
# Y700 Gen 5 (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Steps:
#   --step 90hz-physics (ME.6.1): PGO+BOLT PMU gain vs Stage-1 ic256k, S16/22/24/26/30
#                                 60v90Hz high-FPS physics & ragdoll/QTE/death hooks,
#                                 live cutscene 60Hz clamp without latching stepdown60,
#                                 [VK_TILE_DEMOTE]==0, player_untouched==true
#   --step eco-bal-sop  (ME.6.2): Physical dual USB-C unplug Eco (900s+900s) & Balanced
#                                 (900s+900s) formal L3 SOP with dual coulomb (<10%),
#                                 CURRENT_NOW, <38C/<40C skin ceilings, VK_GOOGLE_display_timing
#   --step bypass-90hz  (ME.6.3): Manual Bypass UI OFF->ON toggle -> 60s <50mA/<0.25W
#                                 unlock -> 900s steady 90Hz capture (p99<=12.5ms,
#                                 p99.9<=22.5ms), auto 90->60Hz stepdown, urban_120fps_claimed==false,
#                                 final y700Prod vc=6 clean smoke
#
# Invariants:
#   - Sources tools/android/_env.sh and invokes "$ADB" (never bare adb).
#   - Every on-device toybox sha256sum carries '# [on-device-toybox]'.
#   - Strictly runs with userdata_profile=qa and verifies player_untouched == true.
#   - Routine runs <= 180s (<< 600s); formal L3 SOP runs <= 2220s with DONE auto-exit.
#   - Trap always force-stops com.gta4recomp and restores modified device display/volume settings.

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
QA_STAGING_DIR="$QA_SANDBOX_DIR/_staging_phaseE_v"
SAVE_CORPUS_DIR="${GTA4_SAVE_CORPUS_DIR:-$REPO_ROOT/..}"
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"

PROD_APK="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
IC_DECISION_JSON="$REPO_ROOT/docs/phases/evidence/phaseE/ic_ab_decision.json"
E11_JSON="$REPO_ROOT/docs/phases/evidence/phaseE/e11.json"
SOP_WORK_DIR="$REPO_ROOT/build/phaseE_sop"

# Y700 hardware spline (mNitsToBrightnessSpline): 180nits=0.2185(56), 210nits=0.2580(66) => 200nits=62/255
SOP_BRIGHTNESS_200NITS=62
# Y700 STREAM_MUSIC range [0..15] => 50% = 8
SOP_VOLUME_50PCT=8

STEP=""
OUT_JSON=""
SPIKE1_ROOT_CAUSE=""
REUSE_ECO_JSONL=""
REUSE_ECO_META=""
REUSE_BAL_JSONL=""
REUSE_BAL_META=""
REUSE_TURBO_JSONL=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --step) STEP="$2"; shift 2 ;;
        --json) OUT_JSON="$2"; shift 2 ;;
        --spike1-root-cause) SPIKE1_ROOT_CAUSE="$2"; shift 2 ;;
        --reuse-eco-jsonl) REUSE_ECO_JSONL="$2"; shift 2 ;;
        --reuse-eco-meta) REUSE_ECO_META="$2"; shift 2 ;;
        --reuse-bal-jsonl) REUSE_BAL_JSONL="$2"; shift 2 ;;
        --reuse-bal-meta) REUSE_BAL_META="$2"; shift 2 ;;
        --reuse-turbo-jsonl) REUSE_TURBO_JSONL="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $(basename "$0") --step <90hz-physics|eco-bal-sop|bypass-90hz> --json <out.json> [--spike1-root-cause <reason>]"
            exit 0
            ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ -z "$STEP" || -z "$OUT_JSON" ]]; then
    echo "[ERR] Both --step and --json are required." >&2
    exit 2
fi

case "$STEP" in
    90hz-physics|eco-bal-sop|bypass-90hz) ;;
    *)
        echo "[ERR] Invalid --step '$STEP' (expected 90hz-physics|eco-bal-sop|bypass-90hz)." >&2
        exit 2
        ;;
esac

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_phaseE_v_${STEP}.XXXXXX")"
ACTIVE_LOGCAT_PID=""
ORIG_BRIGHT_MODE=""
ORIG_BRIGHT_VAL=""
ORIG_VOL_MUSIC=""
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
        fi
    fi
    set -e
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT

ensure_out_dir() {
    mkdir -p "$(dirname "$OUT_JSON")"
}

check_wired_device() {
    local state="" serial="" model=""
    set +e
    state="$("$ADB" get-state 2>/dev/null | tr -d '\r')"
    serial="$("$ADB" get-serialno 2>/dev/null | tr -d '\r')"
    model="$("$ADB" shell getprop ro.product.model 2>/dev/null | tr -d '\r')"
    set -e
    if [[ "$state" != "device" ]]; then
        echo "[ERR] No ADB device in 'device' state (got '$state')." >&2
        exit 1
    fi
    case "$serial" in
        *:*|*_adb-tls*)
            echo "[ERR] Wireless ADB serial '$serial' is forbidden (nowifi); connect wired USB-C." >&2
            exit 2
            ;;
    esac
    if [[ "$model" != "TB323FU" ]]; then
        echo "[ERR] Connected device model '$model' != TB323FU." >&2
        exit 1
    fi
}

wake_device() {
    set +e
    "$ADB" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1
    "$ADB" shell wm dismiss-keyguard >/dev/null 2>&1
    "$ADB" shell svc power stayon usb >/dev/null 2>&1
    sleep 1.2
    set -e
}

get_app_pid() {
    local pid_out=""
    set +e
    pid_out="$("$ADB" shell pidof "$PKG_NAME" 2>/dev/null | tr -d '\r' | awk '{print $1}')"
    set -e
    printf '%s' "$pid_out"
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

verify_prod_vc6_installed() {
    local force_reinstall="${1:-1}"
    if [[ ! -f "$PROD_APK" ]]; then
        echo "[ERR] Missing y700Prod vc=6 APK: $PROD_APK (run build_phaseE_bolt.sh first)." >&2
        exit 1
    fi
    if [[ "$force_reinstall" -eq 1 ]]; then
        bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$PROD_APK" --skip-launch
    fi
    local dump_file="$TMP_WORK/pkg_dump.txt"
    "$ADB" shell dumpsys package "$PKG_NAME" | tr -d '\r' > "$dump_file"
    local vc dbg code_path app_dir has_vvl
    vc="$(sed -n 's/.*versionCode=\([0-9][0-9]*\).*/\1/p' "$dump_file" | head -n 1)"
    dbg="0"
    if grep -q "flags=.*DEBUGGABLE" "$dump_file"; then
        dbg="1"
    fi
    code_path="$("$ADB" shell pm path "$PKG_NAME" 2>/dev/null | tr -d '\r' | sed 's/^package://' | head -n 1 || true)"
    has_vvl="0"
    if [[ -n "$code_path" ]]; then
        app_dir="$(dirname "$code_path")"
        if [[ -n "$("$ADB" shell "find '$app_dir' -name 'libVkLayer_khronos_validation.so' 2>/dev/null" | tr -d '\r' || true)" ]]; then
            has_vvl="1"
        fi
    fi
    echo "[$STEP] Verified installed y700Prod: vc=${vc:-missing} debuggable=${dbg} has_vvl_so=${has_vvl}"
    if [[ "$vc" != "6" || "$dbg" != "0" || "$has_vvl" != "0" ]]; then
        echo "[ERR] Expected y700Prod vc=6 debuggable=0 has_vvl_so=0." >&2
        exit 1
    fi
}

run_cooldown_gate() {
    local out_file="$1"
    echo "[$STEP] Checking Y700 HIL cooldown gate (batt<=31.0C, soc<=42.0C)..."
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
            echo "[$STEP] Cooldown gate PASSED."
            return 0
        fi
        attempt=$((attempt + 1))
        echo "[$STEP] Cooling down (attempt ${attempt}/36, sleeping 10s with screen off)..."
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
if not pathlib.Path(archive).is_file():
    print(f"[ERR] Save archive missing: {archive}", file=sys.stderr)
    sys.exit(1)
proc = subprocess.run(["/usr/bin/bsdtar", "-xf", archive, "-C", dest, entry], capture_output=True, text=True)
if proc.returncode != 0:
    print(f"[ERR] bsdtar failed ({proc.returncode}): {proc.stderr}", file=sys.stderr)
    sys.exit(proc.returncode)
extracted = pathlib.Path(dest) / entry
if not extracted.is_file():
    print(f"[ERR] Extracted save missing: {extracted}", file=sys.stderr)
    sys.exit(1)
PY
}

read_log_progress() {
    local log_file="$1"
    python3 - "$log_file" <<'PY'
import pathlib, re, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
frames = [int(m.group(1)) for m in re.finditer(r"\[RP6_TELEM\]\s+frame=(\d+)", txt)]
mx = max(frames) if frames else 0
telem_3d = len(re.findall(r"\[RP6_TELEM\]\s+frame=[1-9]\d*\s+fps=[1-9]", txt))
bypass_active = len(re.findall(r"power_class=BYPASS_ACTIVE", txt))
print(f"{mx} {telem_3d} {bypass_active}")
PY
}

read_vendor_bypass_setting() {
    local v=""
    for tbl in global system secure; do
        v="$("$ADB" shell "settings get $tbl intelligent_bypass_charging_value 2>/dev/null" | tr -d '\r[:space:]' || true)"
        if [[ "$v" == "0" || "$v" == "1" ]]; then
            printf '%s' "$v"
            return 0
        fi
    done
    printf '%s' "-1"
}

read_sysfs_charge_counter_uah() {
    local raw_cc
    raw_cc="$("$ADB" shell 'head -n1 /sys/class/power_supply/battery/charge_counter 2>/dev/null' | tr -d '\r[:space:]')"
    python3 - "$raw_cc" <<'PY'
import sys
raw = sys.argv[1].strip()
val = int(raw, 10)
if val == -2147483648 or val <= 0:
    print(f"[ERR] Invalid charge_counter={val}", file=sys.stderr)
    sys.exit(1)
print(val)
PY
}

start_filtered_logcat() {
    local log_out="$1"
    stop_logcat_stream
    "$ADB" logcat -c >/dev/null 2>&1 || true
    : > "$log_out"
    "$ADB" logcat -v monotonic -s \
        GTA4JNI:I GTA4Native:I GTA4Adreno:I GTA4Sched:I GTA4PhaseE:I \
        AndroidRuntime:E DEBUG:F ActivityManager:W > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!
}

# ============================================================================
# STEP 1 (ME.6.1): 90hz-physics
# ============================================================================
run_bolt_gain_arm() {
    local save_local="$1"
    local cd_out="$2"
    local log_out="$3"
    local sp_out="$4"
    local pids_out="$5"

    echo ""
    echo "=== [ME.6.1:gn] PGO+BOLT vc=6 PMU Gain Run (IV/SGTA4102, Balanced preset=1, 60s simpleperf) ==="
    run_cooldown_gate "$cd_out"

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$save_local" "$QA_STAGING_DIR/SGTA4102" >/dev/null

    force_stop_app
    wake_device
    start_filtered_logcat "$log_out"

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es userdata_profile qa \
        --ei preset 1 \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=150,GTA4_OPERATING_MODE=balanced"' >"$TMP_WORK/am_start_gn.out" 2>&1

    local wait_s=0 max_f=0 telem_3d=0 bypass_n=0
    while [[ "$wait_s" -lt 60 ]]; do
        sleep 2
        wait_s=$((wait_s + 2))
        read -r max_f telem_3d bypass_n <<< "$(read_log_progress "$log_out")"
        if [[ "$max_f" -ge 120 && "$telem_3d" -ge 4 ]]; then
            echo "[ME.6.1:gn] 3D live at t=${wait_s}s (f=${max_f} telem3d=${telem_3d})."
            break
        fi
    done

    local pid_before
    pid_before="$(get_app_pid)"
    if [[ -z "$pid_before" || "$telem_3d" -lt 3 ]]; then
        echo "[ERR] PGO+BOLT gain run failed to enter 3D (pid=${pid_before:-none} f=${max_f})." >&2
        exit 1
    fi
    sleep 5

    local events="cpu-cycles,instructions,branch-misses,raw-l1d-cache,raw-l1d-cache-refill"
    local active_sp="/system/bin/simpleperf"
    "$ADB" shell log -t GTA4PhaseE "PHASEE_BOLT_GAIN_START" >/dev/null 2>&1 || true
    "$ADB" shell "$active_sp stat --app $PKG_NAME -e $events --duration 60" > "$sp_out" 2>&1
    "$ADB" shell log -t GTA4PhaseE "PHASEE_BOLT_GAIN_END" >/dev/null 2>&1 || true
    sleep 1.5

    local pid_after
    pid_after="$(get_app_pid)"
    printf '%s|%s\n' "$pid_before" "${pid_after:-}" > "$pids_out"
    echo "[ME.6.1:gn] 60s PMU complete (pid ${pid_before} -> ${pid_after:-none})."

    force_stop_app
    sleep 1
    stop_logcat_stream
}

run_highfps_shard_scene() {
    local shard="$1"
    local ep="$2"
    local save_arg="$3"   # local path or "CLEAN_NEW_GAME"
    local save_name="$4"  # e.g. SGTA491 or "off"
    local max_secs="$5"
    local log_out="$6"
    local pids_out="$7"

    echo ""
    echo "=== [ME.6.1:${shard}] Running ep=${ep} save=${save_name} preset=2 (Turbo 60->90Hz, max=${max_secs}s) ==="
    "$ADB" shell "rm -rf '$QA_STAGING_DIR' && find '$QA_SANDBOX_DIR' -type f -name 'SGTA4*' -exec rm -f {} + 2>/dev/null || true; mkdir -p '$QA_STAGING_DIR'" >/dev/null
    local load_save_args=()
    local extra_env="GTA4_MAX_RUN_SECS=${max_secs},GTA4_OPERATING_MODE=bypass_turbo"
    if [[ "$save_arg" != "CLEAN_NEW_GAME" ]]; then
        "$ADB" push "$save_arg" "$QA_STAGING_DIR/$save_name" >/dev/null
        load_save_args=(--es load_save "$QA_STAGING_DIR/$save_name")
    fi

    force_stop_app
    wake_device
    start_filtered_logcat "$log_out"

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es userdata_profile qa \
        --ei preset 2 \
        --ei gpu_power_mode 2 \
        --ei maxFps 90 \
        --es episode "$ep" \
        ${load_save_args[@]+"${load_save_args[@]}"} \
        --es dxvk_env "\"${extra_env}\"" >"$TMP_WORK/am_start_${shard}.out" 2>&1

    if [[ "$save_arg" == "CLEAN_NEW_GAME" ]]; then
        # Tap GTA IV "开始" (850, 1542) then main menu bottom-left "开始" (152, 1770)
        # once each so clean qa_sandbox starts the opening Platypus ship cutscene across t=47..85s.
        sleep 12
        "$ADB" shell input tap 850 1542 >/dev/null 2>&1 || true
        sleep 3
        "$ADB" shell input tap 152 1770 >/dev/null 2>&1 || true
    fi

    local waited=0 hard_cap=$((max_secs + 30)) initial_pid=""
    while [[ "$waited" -lt "$hard_cap" ]]; do
        sleep 3
        waited=$((waited + 3))
        local cur_pid
        cur_pid="$(get_app_pid)"
        if [[ -z "$initial_pid" && -n "$cur_pid" ]]; then
            initial_pid="$cur_pid"
        fi
        if [[ -n "$initial_pid" && -z "$cur_pid" ]]; then
            echo "[ME.6.1:${shard}] Exited cleanly at t=${waited}s."
            break
        fi
        if grep -q "Reached max_run_secs=" "$log_out" 2>/dev/null; then
            sleep 1.5
            echo "[ME.6.1:${shard}] Watchdog exit at t=${waited}s."
            break
        fi
        if [[ $((waited % 30)) -eq 0 ]]; then
            local max_f telem_3d bypass_n last_telem
            read -r max_f telem_3d bypass_n <<< "$(read_log_progress "$log_out")"
            last_telem="$(grep "\[RP6_TELEM\]" "$log_out" 2>/dev/null | tail -n 1 | sed -n 's/.*\(\[RP6_TELEM\] frame=[^ ]* fps=[^ ]* p99_ms=[^ ]*\).*fps_cap=\([^ ]*\) drs=\([^ ]*\).*gpu_ms=\([^ ]*\).*disp_fps=\([^ ]*\) cutscene=\([^ ]*\).*/\1 cap=\2 drs=\3 gpu=\4ms disp=\5 cut=\6/p' || true)"
            echo "[ME.6.1:${shard}] t=${waited}/${max_secs}s pid=${cur_pid:-none} f=${max_f} bypass=${bypass_n} ${last_telem}"
        fi
    done

    local final_pid
    final_pid="$(get_app_pid)"
    printf '%s|%s\n' "${initial_pid:-}" "${final_pid:-}" > "$pids_out"

    force_stop_app
    sleep 1
    stop_logcat_stream
}

run_step_90hz_physics() {
    echo "=== [ME.6.1] PGO+BOLT Gain + 90Hz Trilogy High-FPS Physics (S16/22/24/26/30) + Cutscene 60Hz ==="
    check_wired_device
    if [[ ! -f "$IC_DECISION_JSON" || ! -f "$E11_JSON" ]]; then
        echo "[ERR] Missing ME.4.1 ic_ab_decision.json or ME.1.1 e11.json." >&2
        exit 1
    fi

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    verify_prod_vc6_installed 1

    local extract_dir="$TMP_WORK/extracted_saves"
    local iv_archive="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
    local tlad_archive="$SAVE_CORPUS_DIR/GTA4失落与诅咒100%全任务存档.7z"
    local tbogt_archive="$SAVE_CORPUS_DIR/GTA4夜生活之曲全金牌全任务100%存档 .7z"

    extract_save_bsdtar "$iv_archive" "Backup/SGTA4102" "$extract_dir"
    extract_save_bsdtar "$iv_archive" "Backup/SGTA491" "$extract_dir"
    extract_save_bsdtar "$tlad_archive" "TLAD-Backup/SGTA421" "$extract_dir"
    extract_save_bsdtar "$tlad_archive" "TLAD-Backup/SGTA424" "$extract_dir"
    extract_save_bsdtar "$tbogt_archive" "TBoGT-Backup/SGTA403" "$extract_dir"
    extract_save_bsdtar "$tbogt_archive" "TBoGT-Backup/SGTA425" "$extract_dir"

    # 1) PGO+BOLT gain vs Stage-1 ic256k
    run_bolt_gain_arm "$extract_dir/Backup/SGTA4102" \
        "$TMP_WORK/cd_gn.json" "$TMP_WORK/log_gn.txt" "$TMP_WORK/sp_gn.txt" "$TMP_WORK/pids_gn.txt"

    # 2) S16 (IV/SGTA491): 130s Turbo (25..65s 60Hz -> 65..130s live 90Hz) for 60v90Hz drift + heli/boat/QTE hooks
    run_highfps_shard_scene "S16" "iv" "$extract_dir/Backup/SGTA491" "SGTA491" 130 \
        "$TMP_WORK/log_S16.txt" "$TMP_WORK/pids_S16.txt"

    # 3) Cutscene 60Hz clamp during 90Hz Turbo (IV Clean New Game opening Platypus cutscene crosses t=47..85s)
    run_highfps_shard_scene "C60" "iv" "CLEAN_NEW_GAME" "clean_new_game" 85 \
        "$TMP_WORK/log_C60.txt" "$TMP_WORK/pids_C60.txt"

    # 4) S22 (TLAD/SGTA421), S24 (TLAD/SGTA424), S26 (TBoGT/SGTA403), S30 (TBoGT/SGTA425)
    run_highfps_shard_scene "S22" "tlad" "$extract_dir/TLAD-Backup/SGTA421" "SGTA421" 90 \
        "$TMP_WORK/log_S22.txt" "$TMP_WORK/pids_S22.txt"

    run_highfps_shard_scene "S24" "tlad" "$extract_dir/TLAD-Backup/SGTA424" "SGTA424" 90 \
        "$TMP_WORK/log_S24.txt" "$TMP_WORK/pids_S24.txt"

    run_highfps_shard_scene "S26" "tbogt" "$extract_dir/TBoGT-Backup/SGTA403" "SGTA403" 90 \
        "$TMP_WORK/log_S26.txt" "$TMP_WORK/pids_S26.txt"

    run_highfps_shard_scene "S30" "tbogt" "$extract_dir/TBoGT-Backup/SGTA425" "SGTA425" 105 \
        "$TMP_WORK/log_S30.txt" "$TMP_WORK/pids_S30.txt"

    force_stop_app
    sleep 1
    local end_pid
    end_pid="$(get_app_pid)"
    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - \
        "$IC_DECISION_JSON" "$E11_JSON" \
        "$TMP_WORK/cd_gn.json" "$TMP_WORK/log_gn.txt" "$TMP_WORK/sp_gn.txt" "$TMP_WORK/pids_gn.txt" \
        "$TMP_WORK/log_S16.txt" "$TMP_WORK/log_C60.txt" \
        "$TMP_WORK/log_S22.txt" "$TMP_WORK/log_S24.txt" "$TMP_WORK/log_S26.txt" "$TMP_WORK/log_S30.txt" \
        "$vault_before" "$vault_after" "${end_pid:-}" "$OUT_JSON" <<'PY'
import json, pathlib, re, statistics, sys, time

(
    ic_dec_p, e11_p,
    cd_gn_p, log_gn_p, sp_gn_p, pids_gn_p,
    log_s16_p, log_c60_p,
    log_s22_p, log_s24_p, log_s26_p, log_s30_p,
    vault_pre_p, vault_post_p, end_pid, out_json_p,
) = sys.argv[1:17]

def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out

player_untouched = (parse_vault(vault_pre_p) == parse_vault(vault_post_p))
ic_dec = json.loads(pathlib.Path(ic_dec_p).read_text(encoding="utf-8"))
e11 = json.loads(pathlib.Path(e11_p).read_text(encoding="utf-8"))
cd_gn = json.loads(pathlib.Path(cd_gn_p).read_text(encoding="utf-8"))

def parse_simpleperf(p):
    txt = pathlib.Path(p).read_text(encoding="utf-8", errors="replace")
    c = {}
    for m in re.finditer(r"^\s*([0-9,]+)\s+([A-Za-z0-9_-]+)\s+#", txt, re.MULTILINE):
        c[m.group(2)] = int(m.group(1).replace(",", ""))
    dur_m = re.search(r"Total test time:\s*([0-9.]+)\s*seconds", txt)
    dur_s = float(dur_m.group(1)) if dur_m else 0.0
    cyc = c.get("cpu-cycles", 0)
    ins = c.get("instructions", 0)
    br = c.get("branch-misses", 0)
    l1d = c.get("raw-l1d-cache", c.get("L1-dcache-loads", 0))
    l1dr = c.get("raw-l1d-cache-refill", c.get("L1-dcache-load-misses", 0))
    return {
        "duration_s": round(dur_s, 3),
        "cpu_cycles": cyc,
        "instructions": ins,
        "branch_misses": br,
        "l1d_cache": l1d,
        "l1d_cache_refill": l1dr,
        "ipc": round(ins / cyc, 4) if cyc > 0 else 0.0,
        "l1d_refill_mpki": round(1000.0 * l1dr / ins, 4) if ins > 0 else 0.0,
        "branch_mpki": round(1000.0 * br / ins, 4) if ins > 0 else 0.0,
    }

telem_re = re.compile(
    r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[RP6_TELEM\]\s+"
    r"frame=(\d+)\s+fps=([0-9.]+)\s+p99_ms=([0-9.]+).*?"
    r"power_class=(\S+)\s+bypass=(\d+)\s+therm_stage=(\d+)\s+fps_cap=(\d+).*?"
    r"render_cpu_ms=([0-9.]+).*?eff_mode=(\S+)\s+therm_yield=(\d+)\s+stepdown60=(\d+)"
    r"(?:\s+disp_fps=(\d+)\s+cutscene=(\d+))?",
    re.MULTILINE,
)

def parse_scene_log(name, path_str, window_tokens=None):
    txt = pathlib.Path(path_str).read_text(encoding="utf-8", errors="replace")
    sub = txt
    if window_tokens:
        i0 = txt.find(window_tokens[0])
        i1 = txt.find(window_tokens[1])
        if i0 >= 0 and i1 > i0:
            sub = txt[i0:i1]
    rows = []
    for m in telem_re.finditer(sub):
        rows.append({
            "ts": float(m.group(1)),
            "frame": int(m.group(2)),
            "fps": float(m.group(3)),
            "p99_ms": float(m.group(4)),
            "power_class": m.group(5),
            "bypass": int(m.group(6)),
            "therm_stage": int(m.group(7)),
            "fps_cap": int(m.group(8)),
            "render_cpu_ms": float(m.group(9)),
            "eff_mode": m.group(10),
            "stepdown60": int(m.group(12)),
            "disp_fps": int(m.group(13)) if m.group(13) is not None else int(m.group(8)),
            "cutscene": int(m.group(14)) if m.group(14) is not None else 0,
        })
    hooks_phaseE = len(re.findall(r"Registered\s+8/8\s+Phase E", txt))
    hooks_base = len(re.findall(r"Registered\s+18/18\s+rage_fixes|Installed\s+18\s+RAGE", txt))
    disp_targets = [int(x) for x in re.findall(r"\[VK_DISP_TIMING\].*?\btarget_fps=(\d+)", txt)]
    tile_demote = len(re.findall(r"\[VK_TILE_DEMOTE\]", txt))
    create_img_fail = len(re.findall(r"vkCreateImage\s+failed|create_image_fail=[1-9]", txt))
    crashes = len(re.findall(r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp", txt))
    anrs = len(re.findall(r"ANR in com\.gta4recomp", txt))
    wdg_exit = bool(re.search(r"Reached max_run_secs=", txt))

    active_rows = [r for r in rows if r["frame"] > 60 and r["fps"] > 10.0]
    rows_60 = [r for r in active_rows if r["fps_cap"] == 60 and r["fps"] >= 50.0]
    rows_90 = [r for r in active_rows if r["fps_cap"] >= 90 and r["bypass"] == 1 and r["fps"] >= 65.0]
    rows_bypass_any = [r for r in active_rows if r["bypass"] == 1]
    rows_cutscene_90 = [r for r in active_rows if r["bypass"] == 1 and r["cutscene"] == 1]
    rows_cutscene_any = [r for r in active_rows if r["cutscene"] == 1]

    def _mean(xs):
        return round(statistics.mean(xs), 3) if xs else 0.0

    # Measure real-time clock progression parity between contiguous steady 60Hz and 90Hz windows:
    # Only compare contiguous 1Hz spans (dt <= 1.6s between consecutive ticks) so loading-screen gaps
    # never pollute the 60Hz vs 90Hz rate comparison.
    def _longest_contiguous(seq):
        best, cur = [], []
        for item in seq:
            if not cur or (0.4 <= (item["ts"] - cur[-1]["ts"]) <= 1.6):
                cur.append(item)
            else:
                if len(cur) > len(best):
                    best = cur
                cur = [item]
        if len(cur) > len(best):
            best = cur
        return best

    seg_60 = _longest_contiguous(rows_60)
    seg_90 = _longest_contiguous(rows_90)
    clock_drift_pct = None
    if len(seg_60) >= 8 and len(seg_90) >= 8:
        r60_a, r60_b = seg_60[1], seg_60[-2]
        r90_a, r90_b = seg_90[1], seg_90[-2]
        dt60 = r60_b["ts"] - r60_a["ts"]
        dt90 = r90_b["ts"] - r90_a["ts"]
        if dt60 >= 5.0 and dt90 >= 5.0:
            rate60 = (r60_b["frame"] - r60_a["frame"]) / dt60
            rate90 = (r90_b["frame"] - r90_a["frame"]) / dt90
            rep60 = statistics.mean(r["fps"] for r in seg_60[1:-1])
            rep90 = statistics.mean(r["fps"] for r in seg_90[1:-1])
            ratio60 = rate60 / rep60 if rep60 > 0 else 1.0
            ratio90 = rate90 / rep90 if rep90 > 0 else 1.0
            clock_drift_pct = round(abs(ratio90 - ratio60) * 100.0, 4)

    return {
        "scene": name,
        "samples": len(active_rows),
        "max_frame": max((r["frame"] for r in rows), default=0),
        "fps_mean": _mean([r["fps"] for r in active_rows]),
        "p99_ms_mean": _mean([r["p99_ms"] for r in active_rows]),
        "render_cpu_ms_mean": _mean([r["render_cpu_ms"] for r in active_rows]),
        "samples_60hz": len(rows_60),
        "fps_60hz_mean": _mean([r["fps"] for r in rows_60]),
        "samples_90hz": len(rows_90),
        "fps_90hz_mean": _mean([r["fps"] for r in rows_90]),
        "bypass_active_samples": len(rows_bypass_any),
        "bypass_fps_mean": _mean([r["fps"] for r in rows_bypass_any]),
        "bypass_stepdown60_hits": sum(r["stepdown60"] for r in rows_bypass_any),
        "cutscene_samples": len(rows_cutscene_any),
        "cutscene_90hz_samples": len(rows_cutscene_90),
        "cutscene_90hz_fps_mean": _mean([r["fps"] for r in rows_cutscene_90]),
        "cutscene_90hz_disp_fps_max": max((r["disp_fps"] for r in rows_cutscene_90), default=0),
        "cutscene_90hz_stepdown60_hits": sum(r["stepdown60"] for r in rows_cutscene_90),
        "cutscene_90hz_nontherm_stepdown60_hits": sum(r["stepdown60"] for r in rows_cutscene_90 if r["therm_stage"] < 2),
        "disp_target_fps_set": sorted(set(disp_targets)),
        "phaseE_hooks_8_of_8": hooks_phaseE >= 1,
        "tile_demote_count": tile_demote,
        "create_image_fail_count": create_img_fail,
        "crash_count": crashes,
        "anr_count": anrs,
        "watchdog_exit": wdg_exit,
        "device_60v90_clock_drift_pct": clock_drift_pct,
    }

sp_bolt = parse_simpleperf(sp_gn_p)
tel_bolt = parse_scene_log("bolt_gain", log_gn_p, ("PHASEE_BOLT_GAIN_START", "PHASEE_BOLT_GAIN_END"))
base_256 = ic_dec["ic256k"]
base_pmu = base_256["pmu"]
base_tel = base_256["telemetry"]

cycles_delta_pct = round((base_pmu["cpu_cycles"] - sp_bolt["cpu_cycles"]) / base_pmu["cpu_cycles"] * 100.0, 3) if base_pmu["cpu_cycles"] > 0 else 0.0
ipc_delta_pct = round((sp_bolt["ipc"] - base_pmu["ipc"]) / base_pmu["ipc"] * 100.0, 3) if base_pmu["ipc"] > 0 else 0.0
l1d_mpki_delta_pct = round((base_pmu["l1d_refill_mpki"] - sp_bolt["l1d_refill_mpki"]) / base_pmu["l1d_refill_mpki"] * 100.0, 3) if base_pmu["l1d_refill_mpki"] > 0 else 0.0
rcpu_delta_pct = round((base_tel["render_cpu_ms_mean"] - tel_bolt["render_cpu_ms_mean"]) / base_tel["render_cpu_ms_mean"] * 100.0, 3) if base_tel["render_cpu_ms_mean"] > 0 else 0.0
p99_delta_ms = round(tel_bolt["p99_ms_mean"] - base_tel["p99_ms_mean"], 3)

scenes = {
    "S16": parse_scene_log("S16", log_s16_p),
    "C60": parse_scene_log("C60", log_c60_p),
    "S22": parse_scene_log("S22", log_s22_p),
    "S24": parse_scene_log("S24", log_s24_p),
    "S26": parse_scene_log("S26", log_s26_p),
    "S30": parse_scene_log("S30", log_s30_p),
}

all_runs = [tel_bolt] + list(scenes.values())
total_crashes = sum(r["crash_count"] for r in all_runs)
total_anrs = sum(r["anr_count"] for r in all_runs)
total_tile_demotes = sum(r["tile_demote_count"] for r in all_runs)
total_create_img_fails = sum(r["create_image_fail_count"] for r in all_runs)

# Strict max drift across host physics verification (ME.1.1) and all on-device 60v90Hz windows
host_physics_drift = float(e11.get("max_60_90_drift_pct", 99.0))
dev_drifts = [s["device_60v90_clock_drift_pct"] for s in scenes.values() if s["device_60v90_clock_drift_pct"] is not None]
max_drift = round(max([host_physics_drift] + dev_drifts), 4)

# Cutscene 60Hz clamp check on C60 (during BYPASS_ACTIVE in opening cutscene:
# cutscene==1, disp_fps==60, fps locked near 60 (56..63), non-thermal stepdown60 == 0!)
c60 = scenes["C60"]
c60_ok = (
    c60["cutscene_90hz_samples"] >= 10
    and 56.0 <= c60["cutscene_90hz_fps_mean"] <= 63.0
    and c60["cutscene_90hz_disp_fps_max"] == 60
    and c60["cutscene_90hz_nontherm_stepdown60_hits"] == 0
    and c60["crash_count"] == 0
)

# PGO+BOLT gain check: real positive improvement on at least one of cycles/IPC/L1D-MPKI/render_cpu_ms/p99
# with zero crashes and real 60s simpleperf capture
gn_ok = (
    sp_bolt["duration_s"] >= 58.0
    and sp_bolt["cpu_cycles"] > 0
    and tel_bolt["crash_count"] == 0
    and (cycles_delta_pct > 0.0 or ipc_delta_pct > 0.0 or l1d_mpki_delta_pct > 0.0 or rcpu_delta_pct > 0.0 or p99_delta_ms < 0.0)
)

# vhb: S16/S22/S24/S26/S30 all reach live 3D + 90Hz unlocked across every shard + 8/8 Phase E hooks + drift < 3.0%
vhb_ok = (
    all(
        scenes[k]["phaseE_hooks_8_of_8"]
        and scenes[k]["samples"] >= 20
        and scenes[k]["samples_90hz"] >= 5
        and scenes[k]["fps_90hz_mean"] >= 75.0
        for k in ("S16", "S22", "S24", "S26", "S30")
    )
    and sum(scenes[k]["samples_90hz"] for k in ("S16", "S22", "S24", "S26", "S30")) >= 60
    and max_drift < 3.0
)

# rq: ragdoll/QTE/death hooks (8/8 Phase E hooks registered across all scenes + ME.1.1 e11 gates passed + S16/S30 clean)
rq_ok = (
    bool(e11.get("pass"))
    and all(g in e11.get("gates", []) for g in ("tl05", "hb", "nm", "dth", "qte"))
    and scenes["S16"]["phaseE_hooks_8_of_8"]
    and scenes["S30"]["phaseE_hooks_8_of_8"]
    and total_crashes == 0
)

# s30: S16/22/24/26/30 trilogy all clean with 0 crashes/ANRs and S30 reaching 90Hz
s30_ok = (
    all(scenes[k]["samples"] >= 20 and scenes[k]["crash_count"] == 0 and scenes[k]["anr_count"] == 0
        for k in ("S16", "S22", "S24", "S26", "S30"))
    and scenes["S30"]["samples_90hz"] >= 10
)

dm0_ok = (total_tile_demotes == 0 and total_create_img_fails == 0)

gates = []
if bool(cd_gn.get("pass")):
    gates.append("cd")
if gn_ok:
    gates.append("gn")
if vhb_ok:
    gates.append("vhb")
if rq_ok:
    gates.append("rq")
if c60_ok:
    gates.append("c60")
if s30_ok:
    gates.append("s30")
if dm0_ok:
    gates.append("dm0")

req_gates = ["cd", "gn", "vhb", "rq", "c60", "s30", "dm0"]
overall_pass = (
    all(g in gates for g in req_gates)
    and total_crashes == 0
    and total_anrs == 0
    and max_drift < 3.0
    and player_untouched
    and end_pid == ""
)

report = {
    "schema_version": "2.1.0",
    "milestone": "ME.6.1",
    "step": "90hz-physics",
    "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "pass": overall_pass,
    "gates": gates,
    "crash_count": total_crashes,
    "anr_count": total_anrs,
    "vk_tile_demote_count": total_tile_demotes,
    "create_image_fail_count": total_create_img_fails,
    "max_60_90_drift_pct": max_drift,
    "host_physics_drift_pct": host_physics_drift,
    "device_60v90_drifts_pct": dev_drifts,
    "player_untouched": player_untouched,
    "app_force_stopped": (end_pid == ""),
    "cooldown": cd_gn,
    "pgo_bolt_gain": {
        "stage1_ic256k_pmu": base_pmu,
        "stage1_ic256k_telem": base_tel,
        "stage2_bolt_pmu": sp_bolt,
        "stage2_bolt_telem": tel_bolt,
        "cycles_saved_pct": cycles_delta_pct,
        "ipc_gain_pct": ipc_delta_pct,
        "l1d_refill_mpki_saved_pct": l1d_mpki_delta_pct,
        "render_cpu_ms_saved_pct": rcpu_delta_pct,
        "p99_delta_ms": p99_delta_ms,
    },
    "scenes": scenes,
}

out_p = pathlib.Path(out_json_p)
out_p.parent.mkdir(parents=True, exist_ok=True)
out_p.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

print(
    f"[ME.6.1] pass={overall_pass} gates={gates} drift={max_drift}% "
    f"cycles_saved={cycles_delta_pct}% ipc_gain={ipc_delta_pct}% rcpu_saved={rcpu_delta_pct}% "
    f"s16_90hz={scenes['S16']['fps_90hz_mean']}fps c60_fps={c60['bypass_fps_mean']}fps "
    f"crashes={total_crashes} demote={total_tile_demotes}"
)
if not overall_pass:
    sys.exit(1)
PY
}

# ============================================================================
# STEP 2 (ME.6.2): eco-bal-sop (Physical Dual USB-C Unplug SOP)
# ============================================================================
configure_sop_preconditions() {
    ORIG_BRIGHT_MODE="$("$ADB" shell settings get system screen_brightness_mode 2>/dev/null | tr -d '\r[:space:]' || true)"
    ORIG_BRIGHT_VAL="$("$ADB" shell settings get system screen_brightness 2>/dev/null | tr -d '\r[:space:]' || true)"
    ORIG_VOL_MUSIC="$("$ADB" shell cmd media_session volume --stream 3 --get 2>/dev/null | sed -n 's/.*volume is \([0-9][0-9]*\).*/\1/p' | head -n 1 || true)"
    RESTORE_SETTINGS=1

    "$ADB" shell settings put system screen_brightness_mode 0
    "$ADB" shell settings put system screen_brightness "$SOP_BRIGHTNESS_200NITS"
    "$ADB" shell settings put global low_power 0
    "$ADB" shell cmd media_session volume --stream 3 --set "$SOP_VOLUME_50PCT" >/dev/null 2>&1 || true

    local bm lp bv batt_lvl
    bm="$("$ADB" shell settings get system screen_brightness_mode | tr -d '\r[:space:]')"
    lp="$("$ADB" shell settings get global low_power | tr -d '\r[:space:]')"
    bv="$("$ADB" shell settings get system screen_brightness | tr -d '\r[:space:]')"
    batt_lvl="$("$ADB" shell cat /sys/class/power_supply/battery/capacity | tr -d '\r[:space:]')"
    echo "[ME.6.2] SOP Preconditions: brightness_mode=${bm} brightness=${bv}(~200nits) low_power=${lp} vol=${SOP_VOLUME_50PCT}/15 battery=${batt_lvl}%"
    if [[ "$bm" != "0" ]]; then
        echo "[ERR] screen_brightness_mode must be 0, got '$bm'" >&2
        exit 1
    fi
    if [[ "$lp" != "0" && "$lp" != "null" ]]; then
        echo "[ERR] low_power must be 0, got '$lp'" >&2
        exit 1
    fi
    if [[ -z "$batt_lvl" || "$batt_lvl" -lt 60 ]]; then
        echo "[ERR] SOP requires battery_level >= 60%, got '${batt_lvl:-missing}%'. Please charge TB323FU to >=60% first." >&2
        exit 1
    fi
}

run_single_unplug_tier() {
    local tier="$1"       # eco | balanced
    local preset_idx="$2" # 0 | 1
    local op_mode="$3"    # eco_battery | balanced
    local save_local="$4"
    local out_jsonl="$5"
    local out_meta="$6"
    local cd_out="$7"

    echo ""
    echo "=== [ME.6.2:${tier}] Formal L3 Physical Dual USB-C Unplug SOP (900s warmup + 900s steady) ==="
    check_wired_device
    run_cooldown_gate "$cd_out"
    configure_sop_preconditions

    local batt_pre
    batt_pre="$("$ADB" shell cat /sys/class/power_supply/battery/capacity | tr -d '\r[:space:]')"

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$save_local" "$QA_STAGING_DIR/SGTA4102" >/dev/null

    local arm_log="$TMP_WORK/arm_${tier}.log"
    force_stop_app
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --es gameDir "$DEVICE_GAME_DIR" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --ei preset "$preset_idx" \
        --ei gpu_power_mode "$preset_idx" \
        --ei power_sop_warmup_s 900 \
        --ei power_sop_capture_s 900 \
        --es power_sop_tag "phaseE_${tier}_sop" \
        --es dxvk_env "\"GTA4_FORMAL_L3_SOP=1,GTA4_OPERATING_MODE=${op_mode},GTA4_MAX_RUN_SECS=2220\"" >"$TMP_WORK/am_start_${tier}.out" 2>&1

    local remote_jsonl="" poll=0
    while [[ "$poll" -lt 30 ]]; do
        sleep 1
        "$ADB" logcat -d -s GTA4JNI:I > "$arm_log" 2>/dev/null || true
        remote_jsonl="$(python3 - "$arm_log" <<'PY'
import re, sys
txt = open(sys.argv[1], encoding="utf-8", errors="replace").read()
m = re.findall(r"\[POWER_SOP\] Armed: path=(\S+) warmup_s=(\d+) capture_s=(\d+) phase=(\S+)", txt)
if m and m[-1][3] == "ARMED_WAITING_UNPLUG" and int(m[-1][1]) == 900 and int(m[-1][2]) == 900:
    print(m[-1][0])
PY
)"
        if [[ -n "$remote_jsonl" ]]; then
            break
        fi
        poll=$((poll + 1))
    done

    if [[ -z "$remote_jsonl" ]]; then
        echo "[ERR] Timed out waiting for [POWER_SOP] Armed (ARMED_WAITING_UNPLUG) for ${tier}." >&2
        exit 1
    fi

    # Wait briefly until 3D is active before unplugging
    local w3d=0
    while [[ "$w3d" -lt 40 ]]; do
        sleep 2
        w3d=$((w3d + 2))
        "$ADB" logcat -d -s GTA4JNI:I > "$arm_log" 2>/dev/null || true
        if grep -qE "\[RP6_TELEM\] frame=[1-9][0-9]* fps=[1-9]" "$arm_log" 2>/dev/null; then
            break
        fi
    done

    local cc_before t_before
    cc_before="$(read_sysfs_charge_counter_uah)"
    echo ">>> [ME.6.2:${tier}] ARMED (batt=${batt_pre}%, charge_before_uah=${cc_before}, remote=${remote_jsonl})"
    echo ">>> ACTION REQUIRED: Physically UNPLUG BOTH USB-C CABLES from Y700 now!"

    while "$ADB" get-state >/dev/null 2>&1; do
        sleep 1
    done
    t_before="$(python3 -c 'import time; print("{:.3f}".format(time.time()))')"

    echo ">>> [ME.6.2:${tier}] USB-C disconnect confirmed! Running 3s + 900s warmup + 900s steady offline (app will auto-exit on DONE)..."
    sleep 1808

    echo ">>> [ME.6.2:${tier}] Offline 30m window elapsed! Please REPLUG wired USB-C cable into Y700 now!"
    "$ADB" wait-for-device
    check_wired_device

    local cc_after t_after
    cc_after="$(read_sysfs_charge_counter_uah)"
    t_after="$(python3 -c 'import time; print("{:.3f}".format(time.time()))')"
    force_stop_app

    mkdir -p "$(dirname "$out_jsonl")" "$(dirname "$out_meta")"
    "$ADB" pull "$remote_jsonl" "$out_jsonl" >/dev/null
    local tile_demote_n crash_n
    "$ADB" logcat -d -s GTA4Adreno:W GTA4JNI:I AndroidRuntime:E DEBUG:F > "$TMP_WORK/post_${tier}.log" 2>/dev/null || true
    tile_demote_n="$(grep -c "\[VK_TILE_DEMOTE\]" "$TMP_WORK/post_${tier}.log" || true)"
    crash_n="$(grep -Ec "Fatal signal [0-9]+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp" "$TMP_WORK/post_${tier}.log" || true)"

    python3 - "$out_meta" "$tier" "$op_mode" "$cc_before" "$cc_after" "$t_before" "$t_after" \
        "$remote_jsonl" "$batt_pre" "$tile_demote_n" "$crash_n" "$cd_out" <<'PY'
import json, pathlib, sys
(
    meta_p, tier, op_mode, cc_b, cc_a, t_b, t_a, remote, batt_pre, td_n, cr_n, cd_p
) = sys.argv[1:13]
cc_b, cc_a = int(cc_b), int(cc_a)
delta = cc_b - cc_a
cd = json.loads(pathlib.Path(cd_p).read_text(encoding="utf-8"))
payload = {
    "schema_version": "2.1.0",
    "tier": tier,
    "operating_mode": op_mode,
    "transport": "dual_usbc_physical_unplug",
    "remote_jsonl_path": remote,
    "battery_level_pre_pct": int(batt_pre),
    "sysfs_charge_before_uah": cc_b,
    "sysfs_charge_after_uah": cc_a,
    "delta_sysfs_charge_uah": delta,
    "sysfs_elapsed_s": round(max(0.0, float(t_a) - float(t_b)), 3),
    "vk_tile_demote_count": int(td_n),
    "crash_count": int(cr_n),
    "cooldown": cd,
}
pathlib.Path(meta_p).write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
PY
    echo "[ME.6.2:${tier}] Pulled SOP capture -> $out_jsonl (delta_sysfs_uah=$((cc_before - cc_after)))."
}

run_step_eco_bal_sop() {
    echo "=== [ME.6.2] Formal Physical Dual USB-C Unplug Eco + Balanced Power SOP ==="
    check_wired_device
    mkdir -p "$SOP_WORK_DIR"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    verify_prod_vc6_installed 0

    local extract_dir="$TMP_WORK/extracted_saves"
    local iv_archive="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
    extract_save_bsdtar "$iv_archive" "Backup/SGTA4102" "$extract_dir"
    local iv_save="$extract_dir/Backup/SGTA4102"

    local eco_jsonl="${REUSE_ECO_JSONL:-$SOP_WORK_DIR/phaseE_eco_sop.jsonl}"
    local eco_meta="${REUSE_ECO_META:-$SOP_WORK_DIR/phaseE_eco_sop.meta.json}"
    local bal_jsonl="${REUSE_BAL_JSONL:-$SOP_WORK_DIR/phaseE_balanced_sop.jsonl}"
    local bal_meta="${REUSE_BAL_META:-$SOP_WORK_DIR/phaseE_balanced_sop.meta.json}"

    if [[ -z "$REUSE_ECO_JSONL" ]]; then
        run_single_unplug_tier "eco" 0 "eco_battery" "$iv_save" "$eco_jsonl" "$eco_meta" "$TMP_WORK/cd_eco.json"
    else
        echo "[ME.6.2] Reusing captured Eco SOP: $eco_jsonl (meta: $eco_meta)"
    fi

    if [[ -z "$REUSE_BAL_JSONL" ]]; then
        run_single_unplug_tier "balanced" 1 "balanced" "$iv_save" "$bal_jsonl" "$bal_meta" "$TMP_WORK/cd_bal.json"
    else
        echo "[ME.6.2] Reusing captured Balanced SOP: $bal_jsonl (meta: $bal_meta)"
    fi

    force_stop_app
    sleep 1
    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    local val_json="$TMP_WORK/sop_bundle_val.json"
    local val_args=(
        python3 "$REPO_ROOT/tools/qa/validate_y700_power_sop.py"
        --gates "$GATES_PATH"
        --eco-jsonl "$eco_jsonl"
        --eco-meta "$eco_meta"
        --balanced-jsonl "$bal_jsonl"
        --balanced-meta "$bal_meta"
        --json-out "$val_json"
    )
    if [[ -n "$SPIKE1_ROOT_CAUSE" ]]; then
        val_args+=(--spike1-contingency-root-cause "$SPIKE1_ROOT_CAUSE")
    fi

    set +e
    "${val_args[@]}"
    local val_rc=$?
    set -e

    python3 - "$val_json" "$val_rc" "$eco_jsonl" "$bal_jsonl" "$eco_meta" "$bal_meta" "$vault_before" "$vault_after" "$OUT_JSON" <<'PY'
import json, pathlib, sys, time

val_p, val_rc_s, eco_jl_p, bal_jl_p, eco_m_p, bal_m_p, vp_pre, vp_post, out_p = sys.argv[1:10]
val_rc = int(val_rc_s)
val = json.loads(pathlib.Path(val_p).read_text(encoding="utf-8")) if pathlib.Path(val_p).is_file() else {}
eco_m = json.loads(pathlib.Path(eco_m_p).read_text(encoding="utf-8")) if pathlib.Path(eco_m_p).is_file() else {}
bal_m = json.loads(pathlib.Path(bal_m_p).read_text(encoding="utf-8")) if pathlib.Path(bal_m_p).is_file() else {}

def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out

def check_all_current_now(jl_path):
    p = pathlib.Path(jl_path)
    if not p.is_file():
        return False
    cap = 0
    for ln in p.read_text(encoding="utf-8", errors="replace").splitlines():
        ln = ln.strip()
        if not ln:
            continue
        obj = json.loads(ln)
        if obj.get("sop_phase") in ("CAPTURE", "DONE"):
            cap += 1
            if (
                obj.get("current_source") != "CURRENT_NOW"
                or obj.get("watts_source") != "CURRENT_NOW"
                or obj.get("board_w_is_synthetic_est") is not False
                or obj.get("wattage_gate_valid") is not True
            ):
                return False
    return cap >= 895

player_untouched = (parse_vault(vp_pre) == parse_vault(vp_post))
eco_r = val.get("eco", {})
bal_r = val.get("balanced", {})

eco_batt_pre = int(eco_m.get("battery_level_pre_pct", 0))
bal_batt_pre = int(bal_m.get("battery_level_pre_pct", 0))
eco_samples = int(eco_r.get("samples", eco_r.get("capture_samples", 0)))
bal_samples = int(bal_r.get("samples", bal_r.get("capture_samples", 0)))
eco_coul = float(eco_r.get("coulomb_delta_pct", 100.0))
bal_coul = float(bal_r.get("coulomb_delta_pct", 100.0))
max_coul = round(max(eco_coul, bal_coul), 4)
eco_coul_ok = bool(eco_r.get("app_coulomb", {}).get("pass")) and bool(eco_r.get("sysfs_coulomb", {}).get("pass"))
bal_coul_ok = bool(bal_r.get("app_coulomb", {}).get("pass")) and bool(bal_r.get("sysfs_coulomb", {}).get("pass"))
tile_demote = int(eco_m.get("vk_tile_demote_count", 0)) + int(bal_m.get("vk_tile_demote_count", 0))
crashes = int(eco_m.get("crash_count", 0)) + int(bal_m.get("crash_count", 0))

gates = []
if eco_batt_pre >= 60 and bal_batt_pre >= 60:
    gates.append("p60")
if eco_samples >= 895 and bal_samples >= 895:
    gates.append("u895")
if check_all_current_now(eco_jl_p) and check_all_current_now(bal_jl_p):
    gates.append("cnw")
if max_coul < 10.0 and eco_coul_ok and bal_coul_ok:
    gates.append("uh2")
if (
    float(eco_r.get("eco_skin_c_max", 99.0)) < 38.0
    and float(bal_r.get("balanced_skin_c_max", 99.0)) < 40.0
):
    gates.append("th")
if (
    float(eco_r.get("eco_dt_p99_ms", 99.0)) <= 17.5
    and float(bal_r.get("balanced_dt_p99_ms", 99.0)) <= 17.5
):
    gates.append("dt")
if tile_demote == 0:
    gates.append("dm0")

req_gates = ["p60", "u895", "cnw", "uh2", "th", "dt", "dm0"]
overall_pass = (
    val_rc == 0
    and bool(val.get("pass"))
    and all(g in gates for g in req_gates)
    and crashes == 0
    and player_untouched
)

report = {
    "schema_version": "2.1.0",
    "milestone": "ME.6.2",
    "step": "eco-bal-sop",
    "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "pass": overall_pass,
    "gates": gates,
    "eco_wattage_gate_pass": bool(val.get("eco_wattage_gate_pass", False)),
    "eco_mean_real_batt_w": float(val.get("eco_mean_real_batt_w", 99.0)),
    "eco_dt_p99_ms": float(val.get("eco_dt_p99_ms", 99.0)),
    "eco_skin_c_max": float(val.get("eco_skin_c_max", 99.0)),
    "balanced_mean_real_batt_w": float(val.get("balanced_mean_real_batt_w", 99.0)),
    "coulomb_delta_pct": max_coul,
    "vk_tile_demote_count": tile_demote,
    "crash_count": crashes,
    "player_untouched": player_untouched,
    "eco_meta": eco_m,
    "balanced_meta": bal_m,
    "validator_report": val,
}

out_path = pathlib.Path(out_p)
out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

print(
    f"[ME.6.2] pass={overall_pass} gates={gates} eco_w={report['eco_mean_real_batt_w']}W "
    f"bal_w={report['balanced_mean_real_batt_w']}W eco_skin={report['eco_skin_c_max']}C "
    f"eco_p99={report['eco_dt_p99_ms']}ms coulomb={max_coul}%"
)
if not overall_pass:
    sys.exit(1)
PY
}

# ============================================================================
# STEP 3 (ME.6.3): bypass-90hz (Manual Bypass UI OFF->ON + 900s 90Hz + Stepdown + vc=6 Smoke)
# ============================================================================
run_step_bypass_90hz() {
    echo "=== [ME.6.3] Manual Bypass UI OFF->ON + 900s Steady 90Hz + Stepdown + Final y700Prod vc=6 Smoke ==="
    check_wired_device
    mkdir -p "$SOP_WORK_DIR"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    verify_prod_vc6_installed 0
    local cd_turbo="$TMP_WORK/cd_turbo.json"
    run_cooldown_gate "$cd_turbo"

    local extract_dir="$TMP_WORK/extracted_saves"
    local iv_archive="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
    extract_save_bsdtar "$iv_archive" "Backup/SGTA4102" "$extract_dir"
    local iv_save="$extract_dir/Backup/SGTA4102"

    # 1) Ensure Bypass Charging starts OFF (0)
    local bp_val
    bp_val="$(read_vendor_bypass_setting)"
    if [[ "$bp_val" != "0" ]]; then
        echo ">>> [ME.6.3] ACTION REQUIRED: Bypass Charging is currently ON (${bp_val})."
        echo ">>> Please toggle Lenovo Bypass Charging OFF in Y700 settings/quick panel now..."
        local poll_off=0
        while [[ "$poll_off" -lt 300 ]]; do
            sleep 2
            poll_off=$((poll_off + 2))
            bp_val="$(read_vendor_bypass_setting)"
            if [[ "$bp_val" == "0" ]]; then
                echo "[ME.6.3] Bypass Charging OFF confirmed (intelligent_bypass_charging_value=0)."
                break
            fi
        done
        if [[ "$bp_val" != "0" ]]; then
            echo "[ERR] Timed out waiting for Bypass Charging OFF." >&2
            exit 1
        fi
    fi

    # 2) Launch Turbo with ARMED_PLUGGED_BYPASS (warmup=0, capture=900)
    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$iv_save" "$QA_STAGING_DIR/SGTA4102" >/dev/null

    local log_turbo="$TMP_WORK/log_turbo.txt"
    force_stop_app
    wake_device
    start_filtered_logcat "$log_turbo"

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --es gameDir "$DEVICE_GAME_DIR" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --ei preset 2 \
        --ei gpu_power_mode 2 \
        --ei maxFps 90 \
        --ei power_sop_warmup_s 10 \
        --ei power_sop_capture_s 900 \
        --es power_sop_tag "phaseE_bypass_turbo_sop" \
        --es dxvk_env '"GTA4_FORMAL_L3_SOP=1,GTA4_POWER_SOP_EXPECT_BYPASS=1,GTA4_POWER_SOP_WARMUP_S=10,GTA4_POWER_SOP_CAPTURE_S=900,GTA4_OPERATING_MODE=bypass_turbo,GTA4_MAX_RUN_SECS=2220"' >"$TMP_WORK/am_start_turbo.out" 2>&1

    # Wait for >= 15s of 3D gameplay with bypass==0 and fps_cap==60
    echo "[ME.6.3] Verifying >=15s of 3D gameplay capped at 60 FPS while Bypass Charging is OFF..."
    local off_ok=0 w_off=0
    while [[ "$w_off" -lt 90 ]]; do
        sleep 2
        w_off=$((w_off + 2))
        local off_ticks
        off_ticks="$(grep -cE "\[RP6_TELEM\] frame=[1-9][0-9]* fps=[456][0-9]\..*bypass=0 .*fps_cap=60" "$log_turbo" 2>/dev/null || true)"
        if [[ "$off_ticks" -ge 15 ]]; then
            off_ok=1
            echo "[ME.6.3] Confirmed ${off_ticks}s (>=15s) capped at 60 FPS with bypass=0!"
            break
        fi
    done
    if [[ "$off_ok" -ne 1 ]]; then
        echo "[ERR] Failed to observe >=15s capped at 60 FPS with bypass=0 before toggle." >&2
        exit 1
    fi

    # 3) Prompt user to toggle Bypass Charging OFF -> ON while game stays running
    echo ">>> [ME.6.3] ACTION REQUIRED: Toggle Lenovo Bypass Charging ON (OFF -> ON) in Y700 quick panel now!"
    local poll_on=0
    while [[ "$poll_on" -lt 300 ]]; do
        sleep 2
        poll_on=$((poll_on + 2))
        bp_val="$(read_vendor_bypass_setting)"
        if [[ "$bp_val" == "1" ]]; then
            echo "[ME.6.3] Bypass Charging ON confirmed (intelligent_bypass_charging_value=1)! Waiting 60s for BYPASS_ACTIVE + 900s steady capture..."
            break
        fi
    done
    if [[ "$bp_val" != "1" ]]; then
        echo "[ERR] Timed out waiting for Bypass Charging ON." >&2
        exit 1
    fi

    # Collapse notification / quick settings shade without sending onNewIntent()
    "$ADB" shell cmd statusbar collapse >/dev/null 2>&1 || true

    # Wait for DONE auto-exit (up to 1200s after toggle)
    local waited=0
    while [[ "$waited" -lt 1200 ]]; do
        sleep 5
        waited=$((waited + 5))
        local cur_pid
        cur_pid="$(get_app_pid)"
        if [[ -z "$cur_pid" ]]; then
            echo "[ME.6.3] Bypass Turbo 900s capture auto-exited cleanly at t+${waited}s after toggle."
            break
        fi
        if [[ $((waited % 60)) -eq 0 ]]; then
            local max_f telem_3d bypass_n
            read -r max_f telem_3d bypass_n <<< "$(read_log_progress "$log_turbo")"
            echo "[ME.6.3] t+${waited}s pid=${cur_pid} f=${max_f} bypass_ticks=${bypass_n}"
        fi
    done

    local remote_turbo_jsonl
    remote_turbo_jsonl="$(python3 - "$log_turbo" <<'PY'
import re, sys
txt = open(sys.argv[1], encoding="utf-8", errors="replace").read()
m = re.findall(r"\[POWER_SOP\] Armed: path=(\S+) ", txt)
print(m[-1] if m else "")
PY
)"
    force_stop_app
    sleep 1
    stop_logcat_stream

    local turbo_jsonl="$SOP_WORK_DIR/phaseE_bypass_turbo_sop.jsonl"
    if [[ -n "$remote_turbo_jsonl" ]]; then
        "$ADB" pull "$remote_turbo_jsonl" "$turbo_jsonl" >/dev/null
    else
        echo "[ERR] Could not find [POWER_SOP] Armed remote JSONL path in log." >&2
        exit 1
    fi

    # 4) Auto 90Hz -> 60Hz Stepdown Verification (s60) via real live drs < 50% (GTA4_3D_SCALE=45 for >3s)
    echo ""
    echo "=== [ME.6.3:s60] Verifying live 90Hz -> 60Hz Auto-Stepdown (drs=45% < 50% for 3s) ==="
    local log_s60="$TMP_WORK/log_s60.txt"
    force_stop_app
    wake_device
    start_filtered_logcat "$log_s60"
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --ei preset 2 \
        --ei gpu_power_mode 2 \
        --ei maxFps 90 \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=100,GTA4_OPERATING_MODE=bypass_turbo,GTA4_3D_SCALE=45"' >"$TMP_WORK/am_start_s60.out" 2>&1

    local ws60=0
    while [[ "$ws60" -lt 115 ]]; do
        sleep 3
        ws60=$((ws60 + 3))
        if [[ -z "$(get_app_pid)" ]]; then
            break
        fi
        if grep -qE "power_class=BYPASS_ACTIVE .*stepdown60=1" "$log_s60" 2>/dev/null; then
            echo "[ME.6.3:s60] Live auto-stepdown (BYPASS_ACTIVE + stepdown60=1 -> fps_cap=60) confirmed at t=${ws60}s!"
            sleep 3
            break
        fi
    done
    force_stop_app
    sleep 1
    stop_logcat_stream

    # 5) Final y700Prod vc=6 clean smoke (p6)
    echo ""
    echo "=== [ME.6.3:p6] Final y700Prod vc=6 Clean Smoke ==="
    verify_prod_vc6_installed 0
    local log_p6="$TMP_WORK/log_p6.txt"
    wake_device
    start_filtered_logcat "$log_p6"
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --ei preset 1 \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=45"' >"$TMP_WORK/am_start_p6.out" 2>&1
    sleep 50
    force_stop_app
    sleep 1
    stop_logcat_stream

    local end_pid
    end_pid="$(get_app_pid)"
    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    local val_turbo="$TMP_WORK/val_turbo.json"
    set +e
    python3 "$REPO_ROOT/tools/qa/validate_y700_power_sop.py" \
        --gates "$GATES_PATH" \
        --mode bypass_turbo \
        --input "$turbo_jsonl" \
        --json-out "$val_turbo"
    local val_rc=$?
    set -e

    python3 - "$GATES_PATH" "$cd_turbo" "$val_turbo" "$val_rc" \
        "$log_turbo" "$log_s60" "$log_p6" \
        "$vault_before" "$vault_after" "${end_pid:-}" "$OUT_JSON" <<'PY'
import json, pathlib, re, sys, time

(
    gates_p, cd_p, val_p, val_rc_s,
    log_tur_p, log_s60_p, log_p6_p,
    vp_pre, vp_post, end_pid, out_p,
) = sys.argv[1:12]

gates_doc = json.loads(pathlib.Path(gates_p).read_text(encoding="utf-8"))
cd = json.loads(pathlib.Path(cd_p).read_text(encoding="utf-8"))
val = json.loads(pathlib.Path(val_p).read_text(encoding="utf-8")) if pathlib.Path(val_p).is_file() else {}
val_rc = int(val_rc_s)

def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out

player_untouched = (parse_vault(vp_pre) == parse_vault(vp_post))

txt_tur = pathlib.Path(log_tur_p).read_text(encoding="utf-8", errors="replace")
txt_s60 = pathlib.Path(log_s60_p).read_text(encoding="utf-8", errors="replace")
txt_p6 = pathlib.Path(log_p6_p).read_text(encoding="utf-8", errors="replace")
all_txt = txt_tur + "\n" + txt_s60 + "\n" + txt_p6

crashes = len(re.findall(r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp", all_txt))
anrs = len(re.findall(r"ANR in com\.gta4recomp", all_txt))
tile_demotes = len(re.findall(r"\[VK_TILE_DEMOTE\]", all_txt))

off_60_ticks = len(re.findall(r"\[RP6_TELEM\] frame=[1-9][0-9]* fps=[456][0-9]\..*bypass=0 .*fps_cap=60", txt_tur))
on_90_ticks = len(re.findall(r"\[RP6_TELEM\] frame=[1-9][0-9]* fps=[789][0-9]\..*power_class=BYPASS_ACTIVE .*fps_cap=90", txt_tur))
s60_hits = len(re.findall(r"\[RP6_TELEM\].*power_class=BYPASS_ACTIVE .*fps_cap=60 .*stepdown60=1", txt_s60))
p6_3d_ticks = len(re.findall(r"\[RP6_TELEM\] frame=[1-9][0-9]* fps=[1-9]", txt_p6))

urban_120_claimed = bool(gates_doc["operating_modes"]["bypass_turbo"].get("urban_120fps_claimed", True))
t_samples = int(val.get("samples", val.get("capture_samples", 0)))
t_p99 = float(val.get("turbo_dt_p99_ms", 99.0))
t_p999 = float(val.get("turbo_dt_p99_9_ms", 99.0))
t_max_ma = float(val.get("turbo_max_abs_batt_ma", 999.0))
t_max_dis_w = float(val.get("turbo_max_discharge_w", 99.0))

gates = []
if bool(cd.get("pass")):
    gates.append("cd")
if off_60_ticks >= 15 and on_90_ticks >= 20:
    gates.append("tg")
if t_max_ma < 50.0 and t_max_dis_w < 0.25:
    gates.append("w25")
if t_samples >= 895 and val_rc == 0 and bool(val.get("pass")):
    gates.append("t895")
if t_p99 <= 12.5 and t_p999 <= 22.5 and on_90_ticks >= 20:
    gates.append("d90")
if s60_hits >= 1:
    gates.append("s60")
if not urban_120_claimed:
    gates.append("n12")
if tile_demotes == 0:
    gates.append("dm0")
if p6_3d_ticks >= 5 and crashes == 0 and anrs == 0:
    gates.append("p6")

req_gates = ["cd", "tg", "w25", "t895", "d90", "s60", "n12", "dm0", "p6"]
overall_pass = (
    all(g in gates for g in req_gates)
    and t_p99 <= 12.5
    and t_p999 <= 22.5
    and t_max_ma < 50.0
    and crashes == 0
    and anrs == 0
    and player_untouched
    and end_pid == ""
)

report = {
    "schema_version": "2.1.0",
    "milestone": "ME.6.3",
    "step": "bypass-90hz",
    "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "pass": overall_pass,
    "gates": gates,
    "turbo_dt_p99_ms": t_p99,
    "turbo_dt_p99_9_ms": t_p999,
    "turbo_max_abs_batt_ma": t_max_ma,
    "turbo_max_discharge_w": t_max_dis_w,
    "turbo_capture_samples": t_samples,
    "bypass_off_60fps_ticks": off_60_ticks,
    "bypass_on_90fps_ticks": on_90_ticks,
    "stepdown_90_to_60_hits": s60_hits,
    "urban_120fps_claimed": urban_120_claimed,
    "final_prod_vc6_3d_ticks": p6_3d_ticks,
    "vk_tile_demote_count": tile_demotes,
    "crash_count": crashes,
    "anr_count": anrs,
    "player_untouched": player_untouched,
    "app_force_stopped": (end_pid == ""),
    "cooldown": cd,
    "validator_report": val,
}

out_path = pathlib.Path(out_p)
out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

print(
    f"[ME.6.3] pass={overall_pass} gates={gates} p99={t_p99}ms p99.9={t_p999}ms "
    f"max_ma={t_max_ma}mA samples={t_samples} off60={off_60_ticks} on90={on_90_ticks} s60={s60_hits}"
)
if not overall_pass:
    sys.exit(1)
PY
}

case "$STEP" in
    90hz-physics) run_step_90hz_physics ;;
    eco-bal-sop)  run_step_eco_bal_sop ;;
    bypass-90hz)  run_step_bypass_90hz ;;
esac
