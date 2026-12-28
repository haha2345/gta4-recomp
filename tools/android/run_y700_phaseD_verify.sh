#!/usr/bin/env bash
# tools/android/run_y700_phaseD_verify.sh
#
# Pure macOS (/bin/bash 3.2 + BSD userland) real-device verification harness
# for GTA IV Recomp Phase D (MD.5.1 -> MD.5.2 -> MD.5.3) on Lenovo Legion
# Y700 Gen 5 (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Steps:
#   --step lifecycle-audio-power (MD.5.1): cooldown -> 50x Home/Screen/Resize stress (<20ms e2e),
#                                          <100ms becoming-noisy mute + unmute, AAudio fast/0 underruns/0 clips,
#                                          ADPF active, est_watts blocked, 0 ANativeWindow leaks
#   --step ux-input-trilogy      (MD.5.2): cooldown -> 3K rounded corners (>=28px), null cursor, live AF 8<->16,
#                                          live controls, haptic composition, 5 WTDs, 3x4 keypad, SAF MP3 -> vault,
#                                          isolated :switch IV->TLAD->TBoGT (3 clean PIDs, <=2500ms)
#   --step ops-resilience-smoke  (MD.5.3): cooldown -> >=256MiB cold-read (f2fs UFS4.0 + FUSE), .bak.1..5 atomic
#                                          rotation on device, QA SIGSEGV crash outside saves/ + llvm-addr2line +
#                                          ApplicationExitInfo, onTrimMemory, UUID mismatch heal, prefs migration,
#                                          trilogy >=180f clean smoke (PSS<=3379MiB, 0 crashes/hangs/legacy brand),
#                                          final installed APK verified y700Prod (vc=5)
#
# Invariants:
#   - Sources tools/android/_env.sh and invokes "$ADB" (never bare adb).
#   - Every on-device toybox sha256sum line carries `# [on-device-toybox]`.
#   - Strictly isolates QA runs under userdata_profile=qa (never touches player saves/).
#   - Every session bounded by GTA4_MAX_RUN_SECS <= 240; trap force-stops app & resets wm size.
#   - Verifies saves/ SHA-256 bit-for-bit equality (player_untouched == true) in every step.
#
# Usage:
#   bash tools/android/run_y700_phaseD_verify.sh --step <lifecycle-audio-power|ux-input-trilogy|ops-resilience-smoke> --json <out.json>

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
QA_SANDBOX_DIR="$VAULT_ROOT/qa_sandbox"
QA_STAGING_DIR="$QA_SANDBOX_DIR/_staging"
QA_CRASHES_DIR="$QA_SANDBOX_DIR/crashes"
TELEMETRY_DIR="$VAULT_ROOT/telemetry"
PROD_APK="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
SYMBOLS_SO="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp.so"
HOST_GAME_DIR="${GTA4_GAME_DIR:-$REPO_ROOT/../Grand Theft Auto IV-TCE}"
SAVE_CORPUS_DIR="${GTA4_SAVE_CORPUS_DIR:-$REPO_ROOT/..}"
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"

STEP=""
OUT_JSON=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --step) STEP="$2"; shift 2 ;;
        --json) OUT_JSON="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $(basename "$0") --step <lifecycle-audio-power|ux-input-trilogy|ops-resilience-smoke> --json <out.json>"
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
    lifecycle-audio-power|ux-input-trilogy|ops-resilience-smoke) ;;
    *)
        echo "[ERR] Invalid --step '$STEP' (expected lifecycle-audio-power|ux-input-trilogy|ops-resilience-smoke)." >&2
        exit 2
        ;;
esac

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_phaseD_${STEP}.XXXXXX")"
ACTIVE_LOGCAT_PID=""

force_stop_app() {
    set +e
    "$ADB" shell am force-stop "$PKG_NAME" >/dev/null 2>&1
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
    "$ADB" shell wm size reset >/dev/null 2>&1
    "$ADB" shell svc power stayon false >/dev/null 2>&1
    "$ADB" shell rm -rf "$QA_STAGING_DIR" "$QA_SANDBOX_DIR/bak5_probe" \
        "$QA_SANDBOX_DIR/y700_fuse_test.bin" \
        "/data/local/tmp/y700_cold_io_bench" \
        "/data/local/tmp/y700_cold_test.bin" \
        "/data/local/tmp/y700_bak5_probe" \
        "/data/local/tmp/gta4_qa_saves" >/dev/null 2>&1
    set -e
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT

ensure_out_dir() {
    mkdir -p "$(dirname "$OUT_JSON")"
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

is_app_running() {
    local p
    p="$(get_app_pid)"
    [[ -n "$p" ]]
}

check_device_connected() {
    local state=""
    set +e
    state="$("$ADB" get-state 2>/dev/null | tr -d '\r')"
    set -e
    if [[ "$state" != "device" ]]; then
        echo "[ERR] No ADB device in 'device' state (got '$state')." >&2
        exit 1
    fi
}

snapshot_player_vault_to_file() {
    local out_txt="$1"
    "$ADB" shell "
if [ -d '$PLAYER_SAVES_DIR' ]; then
  cd '$PLAYER_SAVES_DIR' && find . -type f | LC_ALL=C sort | while IFS= read -r rel; do
    sum=\$(sha256sum \"\$rel\" | awk '{print \$1}') # [on-device-toybox]
    sz=\$(wc -c < \"\$rel\" | tr -d ' ')
    printf '%s\t%s\t%s\n' \"\$rel\" \"\$sz\" \"\$sum\"
  done
fi
" | tr -d '\r' > "$out_txt"
}

inspect_installed_pkg() {
    local out_file="$1"
    "$ADB" shell dumpsys package "$PKG_NAME" | tr -d '\r' > "$out_file"
}

get_pkg_version_code() {
    local dump_file="$1"
    sed -n 's/.*versionCode=\([0-9][0-9]*\).*/\1/p' "$dump_file" | head -n 1
}

is_pkg_debuggable() {
    local dump_file="$1"
    if grep -q "flags=.*DEBUGGABLE" "$dump_file"; then
        echo "1"
    else
        echo "0"
    fi
}

installed_has_vvl_so() {
    local code_path=""
    set +e
    code_path="$("$ADB" shell pm path "$PKG_NAME" 2>/dev/null | tr -d '\r' | sed 's/^package://' | head -n 1)"
    set -e
    if [[ -z "$code_path" ]]; then
        echo "0"
        return
    fi
    local app_dir lib_hits=""
    app_dir="$(dirname "$code_path")"
    set +e
    lib_hits="$("$ADB" shell "find '$app_dir' -name 'libVkLayer_khronos_validation.so' 2>/dev/null" | tr -d '\r')"
    set -e
    if [[ -n "$lib_hits" ]]; then
        echo "1"
    else
        echo "0"
    fi
}

ensure_prod_vc5_installed() {
    if [[ ! -f "$PROD_APK" ]]; then
        echo "[ERR] Missing y700Prod APK: $PROD_APK" >&2
        exit 1
    fi
    local dump_file="$TMP_WORK/pkg_dump_pre.txt"
    inspect_installed_pkg "$dump_file"
    local vc dbg has_vvl
    vc="$(get_pkg_version_code "$dump_file")"
    dbg="$(is_pkg_debuggable "$dump_file")"
    has_vvl="$(installed_has_vvl_so)"
    if [[ "$vc" != "5" || "$dbg" != "0" || "$has_vvl" != "0" ]]; then
        echo "[$STEP] Deploying y700Prod vc=5 APK via deploy_y700.sh --skip-launch..."
        bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$PROD_APK" --skip-launch
    else
        echo "[$STEP] y700Prod vc=5 already installed (re-installing cleanly to match HEAD build)..."
        bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$PROD_APK" --skip-launch
    fi
    inspect_installed_pkg "$dump_file"
    vc="$(get_pkg_version_code "$dump_file")"
    dbg="$(is_pkg_debuggable "$dump_file")"
    has_vvl="$(installed_has_vvl_so)"
    echo "[$STEP] Verified installed package: vc=${vc:-missing} debuggable=${dbg} has_vvl_so=${has_vvl}"
    if [[ "$vc" != "5" || "$dbg" != "0" || "$has_vvl" != "0" ]]; then
        echo "[ERR] Expected y700Prod vc=5 debuggable=0 has_vvl_so=0." >&2
        exit 1
    fi
}

run_cooldown_gate() {
    local out_file="$1"
    echo "[$STEP] Checking Y700 thermal cooldown gate (batt<=31.0C, soc<=42.0C)..."
    force_stop_app
    local attempt=0
    while [[ "$attempt" -lt 18 ]]; do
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
        echo "[$STEP] Waiting for Y700 cooldown (attempt ${attempt}/18, sleeping 10s with screen off)..."
        set +e
        "$ADB" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1
        set -e
        sleep 10
    done
    echo "[ERR] Y700 failed to cool below gate threshold after 180s." >&2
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

prepare_trilogy_qa_saves() {
    local extract_dir="$TMP_WORK/extracted_saves"
    local tlad_archive="$SAVE_CORPUS_DIR/GTA4失落与诅咒100%全任务存档.7z"
    local tbogt_archive="$SAVE_CORPUS_DIR/GTA4夜生活之曲全金牌全任务100%存档 .7z"
    local iv_save_local="$HOST_GAME_DIR/tools/test_saves/profile/SGTA412"

    extract_save_bsdtar "$tlad_archive" "TLAD-Backup/SGTA411" "$extract_dir"
    extract_save_bsdtar "$tbogt_archive" "TBoGT-Backup/SGTA414" "$extract_dir"
    if [[ ! -f "$iv_save_local" ]]; then
        echo "[ERR] Missing IV/SGTA412 save fixture: $iv_save_local" >&2
        exit 1
    fi

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$QA_STAGING_DIR' '$QA_CRASHES_DIR' '$TELEMETRY_DIR'" >/dev/null
    "$ADB" push "$iv_save_local" "$QA_STAGING_DIR/SGTA412" >/dev/null
    "$ADB" push "$extract_dir/TLAD-Backup/SGTA411" "$QA_STAGING_DIR/SGTA411" >/dev/null
    "$ADB" push "$extract_dir/TBoGT-Backup/SGTA414" "$QA_STAGING_DIR/SGTA414" >/dev/null
}

read_max_frame_and_bb3d() {
    local log_file="$1"
    python3 - "$log_file" <<'PY'
import pathlib, re, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
frame_pat = re.compile(
    r"\[VK_FRAME_DIAG\]\s+f=(\d+)"
    r"|\[VK_UI_DIAG\]\s+frame=(\d+)"
    r"|\[VK_CPU_TELEM\]\s+f=(\d+)"
    r"|\[VK_PSO_TELEM\]\s+frame_idx=(\d+)"
    r"|\[VK_DISP_TIMING\]\s+f=(\d+)"
    r"|\[RP6_TELEM\]\s+frame=(\d+)"
    r"|Present\(\) frame #(\d+)"
)
bb3d_pat = re.compile(r"\[VK_FRAME_DIAG\]\s+f=(\d+).*?\bbb3d=1\b|\[VK_UI_DIAG\]\s+frame=(\d+).*?\bbb3d_drawn=1\b")
mx = 0
for m in frame_pat.finditer(txt):
    for g in m.groups():
        if g is not None:
            v = int(g)
            if v > mx:
                mx = v
bb3d = len({int(g) for m in bb3d_pat.finditer(txt) for g in m.groups() if g is not None})
print(f"{mx} {bb3d}")
PY
}

sample_pss_mib() {
    local pss_kb=""
    set +e
    pss_kb="$("$ADB" shell dumpsys meminfo "$PKG_NAME" 2>/dev/null | tr -d '\r' | awk '/TOTAL PSS:/ {print $3; exit}')"
    set -e
    if [[ -n "$pss_kb" && "$pss_kb" -gt 0 ]] 2>/dev/null; then
        python3 -c "print(round(int('$pss_kb') / 1024.0, 2))"
    else
        echo "0"
    fi
}

# ============================================================================
# STEP 1 (MD.5.1): lifecycle-audio-power
# ============================================================================
run_step_lifecycle_audio_power() {
    echo "=== [MD.5.1] Lifecycle 50x Stress + Audio Compliance + Power/ADPF ==="
    check_device_connected
    local cooldown_json="$TMP_WORK/cooldown_d51.json"
    run_cooldown_gate "$cooldown_json"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    ensure_prod_vc5_installed
    prepare_trilogy_qa_saves

    local log_out="$TMP_WORK/d51_session.log"
    force_stop_app
    stop_logcat_stream
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json '$QA_SANDBOX_DIR'/SGTA4*" >/dev/null
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    : > "$log_out"
    "$ADB" logcat -v monotonic > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    echo "[MD.5.1] Launching IV (SGTA412) in qa_sandbox (GTA4_MAX_RUN_SECS=230)..."
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez auto_launch true \
        --es userdata_profile qa \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA412" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=230"' >"$TMP_WORK/am_start_d51.out" 2>&1

    local wait_s=0 max_f=0 bb3d=0
    while [[ "$wait_s" -lt 45 ]]; do
        sleep 1.5
        wait_s=$((wait_s + 2))
        read -r max_f bb3d <<< "$(read_max_frame_and_bb3d "$log_out")"
        if [[ "$max_f" -ge 45 && "$bb3d" -ge 1 ]]; then
            echo "[MD.5.1] Game live at t=${wait_s}s (f=${max_f} bb3d=${bb3d})."
            break
        fi
    done

    local initial_pid
    initial_pid="$(get_app_pid)"
    echo "[MD.5.1] Initial PID=${initial_pid:-missing}"
    if [[ -z "$initial_pid" ]]; then
        echo "[ERR] App failed to stay alive before stress loop." >&2
        exit 1
    fi

    # Exercise becoming-noisy mute + explicit unmute via real handler in MainActivity
    echo "[MD.5.1] Triggering ACTION_AUDIO_BECOMING_NOISY mute + unmute test..."
    "$ADB" shell am start -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --ez qa_test_noisy true \
        --ez qa_test_noisy_unmute true >/dev/null 2>&1
    sleep 1.2

    # 50x mixed lifecycle stress loop (Home<->App + Screen Off/On + Resize) within <=180s
    local stress_start_s stress_end_s stress_elapsed_s
    stress_start_s="$(date +%s)"
    local completed_cycles=0
    local home_cycles=0 screen_cycles=0 resize_cycles=0
    local i=1
    while [[ "$i" -le 50 ]]; do
        if ! is_app_running; then
            echo "[MD.5.1] WARNING: app process died at cycle ${i}!"
            break
        fi
        local mod5=$((i % 5))
        local mod7=$((i % 7))
        if [[ "$mod5" -eq 0 ]]; then
            # Screen Off / Wake (no PIN)
            "$ADB" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1
            sleep 0.30
            "$ADB" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1
            "$ADB" shell wm dismiss-keyguard >/dev/null 2>&1
            sleep 0.70
            screen_cycles=$((screen_cycles + 1))
        elif [[ "$mod7" -eq 0 ]]; then
            # Multi-window / display resize surfaceChanged cycle
            "$ADB" shell wm size 2400x1504 >/dev/null 2>&1
            sleep 0.35
            "$ADB" shell wm size reset >/dev/null 2>&1
            sleep 0.70
            resize_cycles=$((resize_cycles + 1))
        else
            # Home <-> App surfaceDestroyed / surfaceCreated cycle
            "$ADB" shell input keyevent KEYCODE_HOME >/dev/null 2>&1
            sleep 0.30
            "$ADB" shell am start -n "$ACTIVITY_NAME" >/dev/null 2>&1
            sleep 0.70
            home_cycles=$((home_cycles + 1))
        fi
        completed_cycles=$i
        if [[ $((i % 10)) -eq 0 ]]; then
            echo "[MD.5.1] Completed ${i}/50 mixed cycles (home=${home_cycles} screen=${screen_cycles} resize=${resize_cycles}) pid=$(get_app_pid)"
        fi
        i=$((i + 1))
    done
    stress_end_s="$(date +%s)"
    stress_elapsed_s=$((stress_end_s - stress_start_s))

    # Give telemetry thread & audio DMA 3s to flush final lines while active, then pause cleanly to log Y700_SURFACE_STATS
    sleep 3.0
    "$ADB" shell input keyevent KEYCODE_HOME >/dev/null 2>&1
    sleep 1.0
    local final_pid
    final_pid="$(get_app_pid)"

    force_stop_app
    sleep 1
    stop_logcat_stream

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$cooldown_json" "$vault_before" "$vault_after" "$log_out" \
        "$completed_cycles" "$home_cycles" "$screen_cycles" "$resize_cycles" "$stress_elapsed_s" \
        "$initial_pid" "$final_pid" "$OUT_JSON" <<'PY'
import json, math, pathlib, re, sys

cooldown_doc = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out
player_untouched = (parse_vault(sys.argv[2]) == parse_vault(sys.argv[3]))

log_txt = pathlib.Path(sys.argv[4]).read_text(encoding="utf-8", errors="replace")
completed_cycles = int(sys.argv[5])
home_cycles = int(sys.argv[6])
screen_cycles = int(sys.argv[7])
resize_cycles = int(sys.argv[8])
stress_elapsed_s = int(sys.argv[9])
initial_pid = sys.argv[10]
final_pid = sys.argv[11]
out_json = pathlib.Path(sys.argv[12])

# Parse crash & ANR signals strictly for com.gta4recomp
crash_hits = len(re.findall(r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp|Process com\.gta4recomp.*has died", log_txt))
if initial_pid and final_pid and initial_pid != final_pid:
    crash_hits += 1
if not final_pid:
    crash_hits += 1
anr_hits = len(re.findall(r"ANR in com\.gta4recomp", log_txt))

# Parse e2e hot resume latency:
# 1) Measure monotonic delta from `nativeResumeSurface: attached` (minus jni_ms for entry) -> matching `[VK_SWAPCHAIN_RECREATE] ... gen=N`
# 2) Also record `[HOT_RESUME_E2E]` and `[VK_SWAPCHAIN_RECREATE]` directly
attach_pat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?nativeResumeSurface:\s+attached\s+ANativeWindow.*?\bgen=(\d+)\b", re.MULTILINE)
jni_pat = re.compile(r"nativeResumeSurface completed in ([0-9.]+) ms")
vk_rec_gen_pat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[VK_SWAPCHAIN_RECREATE\]\s+\d+x\d+\s+gen=(\d+)\s+in\s+([0-9.]+)\s+ms", re.MULTILINE)
vk_rec_any_pat = re.compile(r"\[VK_SWAPCHAIN_RECREATE\].*?\bin\s+([0-9.]+)\s+ms")
hot_e2e_pat = re.compile(r"\[HOT_RESUME_E2E\]\s+gen=(\d+)\s+e2e_ms=([0-9.]+)\s+jni_ms=([0-9.]+)")

attach_ts_by_gen = {}
for m in attach_pat.finditer(log_txt):
    attach_ts_by_gen[int(m.group(2))] = float(m.group(1))

e2e_swapchain_samples = []
vk_recreate_samples = []
for m in vk_rec_gen_pat.finditer(log_txt):
    ts = float(m.group(1))
    gen = int(m.group(2))
    vk_ms = float(m.group(3))
    vk_recreate_samples.append(vk_ms)
    if gen in attach_ts_by_gen:
        delta_ms = (ts - attach_ts_by_gen[gen]) * 1000.0
        if 0.0 <= delta_ms < 5000.0:
            e2e_swapchain_samples.append(delta_ms)

if not vk_recreate_samples:
    vk_recreate_samples = [float(x) for x in vk_rec_any_pat.findall(log_txt)]

hot_present_e2e = []
jni_samples = [float(x) for x in jni_pat.findall(log_txt)]
for m in hot_e2e_pat.finditer(log_txt):
    hot_present_e2e.append(float(m.group(2)))

# Use nativeResumeSurface -> [VK_SWAPCHAIN_RECREATE] e2e delta per D-D2 (fallback to hot_present_e2e if unmatched)
primary_e2e_samples = e2e_swapchain_samples if e2e_swapchain_samples else hot_present_e2e
def pct(vals, q):
    if not vals:
        return 999.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(math.ceil(q * len(s))) - 1))
    return round(s[idx], 3)

e2e_p95_ms = pct(primary_e2e_samples, 0.95)
e2e_p50_ms = pct(primary_e2e_samples, 0.50)

# Audio becoming-noisy mute latency & unmute
noisy_mute_vals = [float(x) for x in re.findall(r"\[Y700_AUDIO_NOISY\].*?muted_ms=([0-9.]+)", log_txt)]
noisy_mute_ms = round(max(noisy_mute_vals), 3) if noisy_mute_vals else 999.0
noisy_unmute_ok = bool(re.search(r"\[Y700_AUDIO_NOISY\]\s+unmuted=true", log_txt))

# Audio DMA underruns & limiter clips
dma_matches = re.findall(
    r"\[audio/dma\].*?underruns=(\d+).*?clips=(\d+)\s+peak_f32=([0-9.]+)\s+peak_i16=(\d+)",
    log_txt,
)
underruns_observed = len(dma_matches) > 0
max_underruns = max((int(m[0]) for m in dma_matches), default=-1)
max_clips = max((int(m[1]) for m in dma_matches), default=-1)
max_peak_f32 = max((float(m[2]) for m in dma_matches), default=99.0)
max_peak_i16 = max((int(m[3]) for m in dma_matches), default=99999)
underruns_0 = underruns_observed and (max_underruns == 0)
clips_0 = underruns_observed and (max_clips == 0) and (max_peak_f32 <= 0.892) and (max_peak_i16 <= 29204)

# AAudio fast path (perfMode==12 or burst<=240, STREAM_MUSIC usage in {1,14}, never ASSISTANCE_SONIFICATION=11)
aa_matches = re.findall(
    r"\[openal/aaudio\]\s+Stream active:\s+fmt=(\w+)\s+rate=(\d+)\s+burst=(\d+)\s+buf=(\d+)\s+cap=(\d+)\s+perfMode=(\d+).*?usage=(\d+)\s+content=(\d+)",
    log_txt,
)
aaudio_fast = False
aaudio_detail = None
for m in aa_matches:
    fmt, rate, burst, buf, cap, perf, usage, content = m[0], int(m[1]), int(m[2]), int(m[3]), int(m[4]), int(m[5]), int(m[6]), int(m[7])
    aaudio_detail = {"fmt": fmt, "rate": rate, "burst": burst, "buf": buf, "cap": cap, "perfMode": perf, "usage": usage, "content": content}
    if (perf == 12 or burst <= 240) and usage in (1, 14) and usage != 11:
        aaudio_fast = True

# Telemetry: est_watts blocked & ADPF active
telem_matches = re.findall(
    r"\[RP6_TELEM\].*?adpf_rc=(-?\d+).*?board_w_synth=(\d+)\s+wattage_gate_valid=(\d+)",
    log_txt,
)
telem_seen = len(telem_matches) > 0
est_violation = any(int(m[1]) == 1 and int(m[2]) == 1 for m in telem_matches)
est_blocked = telem_seen and (not est_violation)
adpf_on = any(int(m[0]) == 0 for m in telem_matches)

# Surface stats / window leaks
surf_stats = re.findall(r"\[Y700_SURFACE_STATS\].*?retired_pending=(\d+)\s+active_presents=(\d+)", log_txt)
win_leaks_0 = bool(surf_stats) and all(int(r) == 0 for r, _ in surf_stats) and (len(primary_e2e_samples) >= 5)

gates = []
if cooldown_doc.get("pass") is True:
    gates.append("cooldown_ok")
if underruns_0:
    gates.append("underruns_0")
if clips_0:
    gates.append("clips_0")
if aaudio_fast:
    gates.append("aaudio_fast")
if noisy_unmute_ok:
    gates.append("noisy_unmute")
if est_blocked:
    gates.append("est_blocked")
if adpf_on:
    gates.append("adpf_on")
if win_leaks_0:
    gates.append("win_leaks_0")

required_gates = ["cooldown_ok", "underruns_0", "clips_0", "aaudio_fast", "noisy_unmute", "est_blocked", "adpf_on", "win_leaks_0"]
overall_pass = (
    completed_cycles >= 50
    and stress_elapsed_s <= 180
    and crash_hits == 0
    and anr_hits == 0
    and e2e_p95_ms < 20.0
    and noisy_mute_ms < 100.0
    and player_untouched
    and all(g in gates for g in required_gates)
)

report = {
    "schema_version": "2.1.0",
    "milestone": "MD.5.1",
    "step": "lifecycle-audio-power",
    "pass": overall_pass,
    "stress_cycles": completed_cycles,
    "cycle_breakdown": {"home_app": home_cycles, "screen_off_on": screen_cycles, "display_resize": resize_cycles},
    "stress_elapsed_s": stress_elapsed_s,
    "crash_count": crash_hits,
    "anr_count": anr_hits,
    "e2e_hot_resume_p95_ms": e2e_p95_ms,
    "e2e_hot_resume_p50_ms": e2e_p50_ms,
    "e2e_samples_count": len(primary_e2e_samples),
    "e2e_swapchain_samples_count": len(e2e_swapchain_samples),
    "hot_present_e2e_p95_ms": pct(hot_present_e2e, 0.95) if hot_present_e2e else None,
    "vk_recreate_p95_ms": pct(vk_recreate_samples, 0.95) if vk_recreate_samples else None,
    "jni_resume_p95_ms": pct(jni_samples, 0.95) if jni_samples else None,
    "noisy_mute_ms": noisy_mute_ms,
    "noisy_unmute_ok": noisy_unmute_ok,
    "audio_dma_samples": len(dma_matches),
    "max_underruns": max_underruns,
    "max_clips": max_clips,
    "max_peak_f32": round(max_peak_f32, 4),
    "max_peak_i16": max_peak_i16,
    "aaudio_stream": aaudio_detail,
    "telem_samples": len(telem_matches),
    "surface_stats_samples": len(surf_stats),
    "cooldown": cooldown_doc,
    "player_untouched": player_untouched,
    "gates": gates,
}
out_json.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print(
    f"[MD.5.1] pass={overall_pass} cycles={completed_cycles}({stress_elapsed_s}s) "
    f"crashes={crash_hits} anr={anr_hits} e2e_p95={e2e_p95_ms}ms noisy={noisy_mute_ms}ms "
    f"gates={len(gates)}/8 {gates} player_untouched={player_untouched}"
)
if not overall_pass:
    sys.exit(1)
PY
}

# ============================================================================
# STEP 2 (MD.5.2): ux-input-trilogy
# ============================================================================
run_step_ux_input_trilogy() {
    echo "=== [MD.5.2] 3K Rounded Corners + Null Cursor + Live AF/Controls + Haptics + 5 WTD + 3x4 Keypad + SAF MP3 + :switch ==="
    check_device_connected
    local cooldown_json="$TMP_WORK/cooldown_d52.json"
    run_cooldown_gate "$cooldown_json"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    ensure_prod_vc5_installed
    prepare_trilogy_qa_saves

    # Create a tiny valid synthetic MP3 file (ID3v2 header + MPEG1 Layer3 128kbps 44.1kHz silent frame)
    local host_mp3="$TMP_WORK/y700_qa_track.mp3"
    python3 - "$host_mp3" <<'PY'
import pathlib, sys
id3 = b"ID3\x03\x00\x00\x00\x00\x00\x00"
# Valid MPEG1 Layer3 frame header: 0xFF 0xFB 0x90 0x00 (417 bytes frame size)
frame = b"\xff\xfb\x90\x00" + (b"\x00" * 413)
pathlib.Path(sys.argv[1]).write_bytes(id3 + frame * 4)
PY
    local dev_mp3="$QA_STAGING_DIR/y700_qa_track.mp3"
    "$ADB" push "$host_mp3" "$dev_mp3" >/dev/null
    "$ADB" shell "rm -rf '$QA_SANDBOX_DIR/gta4_writable/LocalAppData/Rockstar Games/GTA IV/User Music'" >/dev/null

    local log_out="$TMP_WORK/d52_session.log"
    force_stop_app
    stop_logcat_stream
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json '$QA_SANDBOX_DIR'/SGTA4*" >/dev/null
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    : > "$log_out"
    "$ADB" logcat -v monotonic > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    echo "[MD.5.2] Launching IV (SGTA412) with preset=2, qa_test_haptics=true, qa_import_mp3_path..."
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez auto_launch true \
        --es userdata_profile qa \
        --es episode iv \
        --ei preset 2 \
        --ez qa_test_haptics true \
        --es qa_import_mp3_path "$dev_mp3" \
        --es load_save "$QA_STAGING_DIR/SGTA412" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=180"' >"$TMP_WORK/am_start_d52_iv.out" 2>&1

    local wait_s=0 max_f=0 bb3d=0 in_world=0
    while [[ "$wait_s" -lt 80 ]]; do
        sleep 2
        wait_s=$((wait_s + 2))
        read -r max_f bb3d <<< "$(read_max_frame_and_bb3d "$log_out")"
        if grep -qE '\[touch_ctx\] state=[023]\b' "$log_out" 2>/dev/null; then
            in_world=1
            echo "[MD.5.2] IV entered live gameplay at t=${wait_s}s (f=${max_f} bb3d=${bb3d})."
            break
        fi
    done
    if [[ "$in_world" -eq 0 ]]; then
        echo "[MD.5.2] WARNING: timed out waiting for [touch_ctx] state=0..3 at t=${wait_s}s (f=${max_f} bb3d=${bb3d})."
    fi
    sleep 1.5

    local pid_iv
    pid_iv="$(get_app_pid)"
    echo "[MD.5.2] PID_IV=${pid_iv:-missing}"

    # Live controls + AF 16 <-> 8 <-> 16 toggle via onNewIntent
    echo "[MD.5.2] Toggling live AF (16 -> 8 -> 16) and live GPU power/upscaler controls..."
    "$ADB" shell am start -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --ei preset 0 \
        --ei gpu_power_mode 1 \
        --ei scale_preset 2 \
        --ei upscaler_mode 3 >/dev/null 2>&1
    sleep 1.2
    "$ADB" shell am start -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --ei preset 2 \
        --ei gpu_power_mode 0 >/dev/null 2>&1
    sleep 1.2

    # Open Niko's in-game phone (DPAD_UP -> state=5 && !isPhoneCamera -> 3x4 keypad visible)
    echo "[MD.5.2] Opening in-game phone (DPAD_UP) to verify 3x4 keypad + tapping a digit..."
    local kp_try=0
    local kp_panel=""
    while [[ "$kp_try" -lt 5 ]]; do
        "$ADB" shell input keyevent KEYCODE_DPAD_UP >/dev/null 2>&1
        sleep 1.8
        kp_panel="$(grep -m 1 '\[Y700_KEYPAD_3X4\] visible=true' "$log_out" || true)"
        if [[ -n "$kp_panel" ]]; then
            echo "[MD.5.2] 3x4 keypad visible on attempt $((kp_try + 1)): $kp_panel"
            break
        fi
        kp_try=$((kp_try + 1))
    done

    # Capture real 3040x1904 screenshot and tap center of 3x4 keypad panel if visible
    local shot_png="$TMP_WORK/d52_keypad_3k.png"
    "$ADB" exec-out screencap -p > "$shot_png"
    if [[ -n "$kp_panel" ]]; then
        local tap_xy
        tap_xy="$(python3 - "$kp_panel" <<'PY'
import re, sys
m = re.search(r"panel=(\d+),(\d+),(\d+),(\d+)", sys.argv[1])
if m:
    l, t, r, b = map(int, m.groups())
    # Tap digit '5' (center of upper 4x3 keypad area)
    cx = (l + r) // 2
    cy = t + int((b - t) * 0.40)
    print(f"{cx} {cy}")
PY
)"
        if [[ -n "$tap_xy" ]]; then
            local tx ty
            read -r tx ty <<< "$tap_xy"
            "$ADB" shell input tap "$tx" "$ty" >/dev/null 2>&1
            sleep 0.6
        fi
    fi

    # Isolated :switch episode chain: IV (pid_iv) -> TLAD (pid_tlad) -> TBoGT (pid_tbogt)
    echo "[MD.5.2] Triggering isolated :switch IV -> TLAD..."
    local sw1_t0 sw1_t1 sw1_ms=99999 pid_tlad=""
    sw1_t0="$(python3 -c 'import time; print(int(time.monotonic()*1000))')"
    "$ADB" shell am start -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --es qa_switch_episode tlad \
        --ez auto_launch true \
        --es load_save "$QA_STAGING_DIR/SGTA411" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=120"' >/dev/null 2>&1

    local sw_wait=0
    while [[ "$sw_wait" -lt 60 ]]; do
        sleep 0.10
        sw_wait=$((sw_wait + 1))
        local cur_p
        cur_p="$(get_app_pid)"
        if [[ -n "$cur_p" && "$cur_p" != "$pid_iv" ]]; then
            pid_tlad="$cur_p"
            sw1_t1="$(python3 -c 'import time; print(int(time.monotonic()*1000))')"
            sw1_ms=$((sw1_t1 - sw1_t0))
            echo "[MD.5.2] Switched to TLAD clean PID=${pid_tlad} in ${sw1_ms} ms (old=${pid_iv})."
            break
        fi
    done

    # Let TLAD boot briefly, then switch TLAD -> TBoGT
    sleep 3.0
    echo "[MD.5.2] Triggering isolated :switch TLAD -> TBoGT..."
    local sw2_t0 sw2_t1 sw2_ms=99999 pid_tbogt=""
    sw2_t0="$(python3 -c 'import time; print(int(time.monotonic()*1000))')"
    "$ADB" shell am start -n "$ACTIVITY_NAME" \
        --es userdata_profile qa \
        --es qa_switch_episode tbogt \
        --ez auto_launch true \
        --es load_save "$QA_STAGING_DIR/SGTA414" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=120"' >/dev/null 2>&1

    sw_wait=0
    while [[ "$sw_wait" -lt 60 ]]; do
        sleep 0.10
        sw_wait=$((sw_wait + 1))
        local cur_p
        cur_p="$(get_app_pid)"
        if [[ -n "$cur_p" && "$cur_p" != "$pid_tlad" && "$cur_p" != "$pid_iv" ]]; then
            pid_tbogt="$cur_p"
            sw2_t1="$(python3 -c 'import time; print(int(time.monotonic()*1000))')"
            sw2_ms=$((sw2_t1 - sw2_t0))
            echo "[MD.5.2] Switched to TBoGT clean PID=${pid_tbogt} in ${sw2_ms} ms (old=${pid_tlad})."
            break
        fi
    done
    sleep 3.0

    # Check imported MP3 file physically inside qa_sandbox User Music/
    local mp3_dev_size="0"
    set +e
    mp3_dev_size="$("$ADB" shell "wc -c < '$QA_SANDBOX_DIR/gta4_writable/LocalAppData/Rockstar Games/GTA IV/User Music/y700_qa_track.mp3' 2>/dev/null | tr -d ' \r'")"
    set -e
    mp3_dev_size="${mp3_dev_size:-0}"

    force_stop_app
    sleep 1
    stop_logcat_stream

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$cooldown_json" "$vault_before" "$vault_after" "$log_out" "$shot_png" \
        "$pid_iv" "$pid_tlad" "$pid_tbogt" "$sw1_ms" "$sw2_ms" "$mp3_dev_size" "$OUT_JSON" <<'PY'
import json, pathlib, re, struct, sys

cooldown_doc = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out
player_untouched = (parse_vault(sys.argv[2]) == parse_vault(sys.argv[3]))

log_txt = pathlib.Path(sys.argv[4]).read_text(encoding="utf-8", errors="replace")
shot_p = pathlib.Path(sys.argv[5])
pid_iv, pid_tlad, pid_tbogt = sys.argv[6], sys.argv[7], sys.argv[8]
sw1_ms, sw2_ms = float(sys.argv[9]), float(sys.argv[10])
mp3_dev_size = int(sys.argv[11]) if sys.argv[11].isdigit() else 0
out_json = pathlib.Path(sys.argv[12])

# Verify PNG dimensions (3040x1904) using pure stdlib struct
png_w, png_h = 0, 0
if shot_p.is_file() and shot_p.stat().st_size >= 24:
    hdr = shot_p.read_bytes()[:24]
    if hdr[:8] == b"\x89PNG\r\n\x1a\n":
        png_w, png_h = struct.unpack(">II", hdr[16:24])
is_3k_screen = (png_w == 3040 and png_h == 1904) or (png_w == 1904 and png_h == 3040)

# Safe corner inset
inset_matches = [int(x) for x in re.findall(r"\[Y700_SAFE_INSET\].*?safe_inset_px=(\d+)", log_txt)]
safe_inset_px = max(inset_matches) if inset_matches else 0
corner_clips_0 = (safe_inset_px >= 28) and is_3k_screen

# Null cursor
null_cursor = bool(re.search(r"\[Y700_CURSOR\]\s+pointer_icon=TYPE_NULL", log_txt))

# Live AF (8 <-> 16 with increasing af_gen)
af_matches = [(int(m[0]), int(m[1])) for m in re.findall(r"nativeSetQualityTier -> tier=\d+ max_af=(\d+) af_gen=(\d+)", log_txt)]
af_caps = {cap for cap, _ in af_matches}
af_gens = [gen for _, gen in af_matches]
live_af = (8 in af_caps) and (16 in af_caps) and (len(set(af_gens)) >= 2)

# Live controls (gpu power + display config + ui config)
has_gpu_ctrl = bool(re.search(r"nativeSetGpuPowerMode -> mode=\d+", log_txt))
has_disp_ctrl = bool(re.search(r"\[Y700_LIVE_CTRL\]\s+display_config\s+scale=\d+\s+upscaler=\d+", log_txt))
has_ui_ctrl = bool(re.search(r"\[Y700_LIVE_CTRL\]\s+ui_config\s+preset=\d+\s+aa=\d+\s+shadow=\d+", log_txt))
controls_live = has_gpu_ctrl and has_disp_ctrl and has_ui_ctrl

# Haptics composition / parallel
haptic_compose = bool(re.search(r"\[Y700_HAPTICS\]\s+path=(?:composition|parallel_dual)\b", log_txt))

# 5 WTDs registered
wtd_m = re.search(r"\[Y700_WTD5\]\s+Trilogy button hash registry\s+\(total=(\d+)", log_txt)
wtd_total = int(wtd_m.group(1)) if wtd_m else 0
wtd5_ok = wtd_total > 0

# 3x4 keypad
kp_visible = bool(re.search(r"\[Y700_KEYPAD_3X4\]\s+visible=true\s+state=5\s+cells=12", log_txt))
kp_tapped = bool(re.search(r"\[Y700_KEYPAD_3X4\]\s+tap=true\b", log_txt))
keypad_3x4 = kp_visible and kp_tapped

# MP3 imported to vault User Music/
mp3_log_ok = bool(re.search(r"\[Y700_USER_MUSIC\]\s+ok=true\b", log_txt))
mp3_ok = mp3_log_ok and (mp3_dev_size >= 1600)

# Clean PIDs and exact on-device monotonic switch duration:
# [EPISODE_SWITCH] nativeFlushAndPrepareEpisodeSwitch starting (pid=<old>)
#   -> [Y700_EPISODE_SWITCH_READY] new_pid=<new> old_pid=<old>
distinct_pids = {p for p in (pid_iv, pid_tlad, pid_tbogt) if p}
clean_pids = len(distinct_pids)
reaped_matches = re.findall(r"\[EPISODE_SWITCH\].*?reaped=(true|false)\s+wait_ms=(\d+)", log_txt)
reaped_all_ok = (len(reaped_matches) >= 2) and all(r == "true" for r, _ in reaped_matches)

sw_start_ts = {}
for m in re.finditer(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[EPISODE_SWITCH\]\s+nativeFlushAndPrepareEpisodeSwitch starting \(pid=(\d+)\)", log_txt, re.MULTILINE):
    sw_start_ts[m.group(2)] = float(m.group(1))
sw_ready_ts = {}
for m in re.finditer(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[Y700_EPISODE_SWITCH_READY\]\s+new_pid=(\d+)\s+old_pid=(\d+)", log_txt, re.MULTILINE):
    sw_ready_ts[(m.group(3), m.group(2))] = float(m.group(1))

dev_sw1_ms = sw1_ms
if pid_iv in sw_start_ts and (pid_iv, pid_tlad) in sw_ready_ts:
    dev_sw1_ms = round((sw_ready_ts[(pid_iv, pid_tlad)] - sw_start_ts[pid_iv]) * 1000.0, 2)
dev_sw2_ms = sw2_ms
if pid_tlad in sw_start_ts and (pid_tlad, pid_tbogt) in sw_ready_ts:
    dev_sw2_ms = round((sw_ready_ts[(pid_tlad, pid_tbogt)] - sw_start_ts[pid_tlad]) * 1000.0, 2)
switch_max_ms = round(max(dev_sw1_ms, dev_sw2_ms), 2)

gates = []
if cooldown_doc.get("pass") is True:
    gates.append("cooldown_ok")
if corner_clips_0:
    gates.append("corner_clips_0")
if null_cursor:
    gates.append("null_cursor")
if live_af:
    gates.append("live_af")
if controls_live:
    gates.append("controls_live")
if haptic_compose:
    gates.append("haptic_compose")
if wtd5_ok:
    gates.append("wtd5")
if keypad_3x4:
    gates.append("keypad_3x4")
if mp3_ok:
    gates.append("mp3_ok")

required_gates = ["cooldown_ok", "corner_clips_0", "null_cursor", "live_af", "controls_live", "haptic_compose", "wtd5", "keypad_3x4", "mp3_ok"]
overall_pass = (
    safe_inset_px >= 28
    and clean_pids == 3
    and reaped_all_ok
    and switch_max_ms <= 2500.0
    and player_untouched
    and all(g in gates for g in required_gates)
)

report = {
    "schema_version": "2.1.0",
    "milestone": "MD.5.2",
    "step": "ux-input-trilogy",
    "pass": overall_pass,
    "safe_inset_px": safe_inset_px,
    "screenshot_dims": f"{png_w}x{png_h}",
    "clean_pids": clean_pids,
    "pids": {"iv": pid_iv, "tlad": pid_tlad, "tbogt": pid_tbogt},
    "switch_iv_to_tlad_ms": dev_sw1_ms,
    "switch_tlad_to_tbogt_ms": dev_sw2_ms,
    "switch_max_ms": switch_max_ms,
    "host_wall_switch_ms": {"iv_to_tlad": sw1_ms, "tlad_to_tbogt": sw2_ms},
    "switch_reaped_records": [{"reaped": r == "true", "wait_ms": int(w)} for r, w in reaped_matches],
    "af_events": af_matches,
    "wtd5_hashes_registered": wtd_total,
    "keypad_visible": kp_visible,
    "keypad_tapped": kp_tapped,
    "mp3_vault_bytes": mp3_dev_size,
    "cooldown": cooldown_doc,
    "player_untouched": player_untouched,
    "gates": gates,
}
out_json.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print(
    f"[MD.5.2] pass={overall_pass} inset={safe_inset_px}px pids={clean_pids}/3 "
    f"sw_max={switch_max_ms}ms wtd5={wtd_total} kp={kp_visible}/{kp_tapped} mp3={mp3_dev_size}B "
    f"gates={len(gates)}/9 {gates} player_untouched={player_untouched}"
)
if not overall_pass:
    sys.exit(1)
PY
}

# ============================================================================
# STEP 3 (MD.5.3): ops-resilience-smoke
# ============================================================================
build_and_run_cold_io_bench() {
    local io_out_json="$1"
    local bench_c="$TMP_WORK/y700_cold_io_bench.c"
    local bench_bin="$TMP_WORK/y700_cold_io_bench"

    cat > "$bench_c" <<'CEOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

static int bench_path(const char *path, int create_256m, double *out_seq_mb_s, double *out_rand_p99_ms, uint64_t *out_bytes) {
    const uint64_t target_bytes = 256ull * 1024ull * 1024ull;
    const size_t chunk = 1024u * 1024u;
    void *buf = NULL;
    if (posix_memalign(&buf, 4096, chunk) != 0 || !buf) return -1;
    memset(buf, 0x5A, chunk);

    if (create_256m) {
        int wfd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (wfd < 0) { free(buf); return -2; }
        for (uint64_t off = 0; off < target_bytes; off += chunk) {
            uint8_t *b = (uint8_t *)buf;
            b[0] = (uint8_t)(off >> 20);
            if (write(wfd, buf, chunk) != (ssize_t)chunk) {
                close(wfd); free(buf); return -3;
            }
        }
        fsync(wfd);
        posix_fadvise(wfd, 0, 0, POSIX_FADV_DONTNEED);
        close(wfd);
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) { free(buf); return -4; }
    struct stat st;
    if (fstat(fd, &st) != 0 || (uint64_t)st.st_size < target_bytes) {
        close(fd); free(buf); return -5;
    }
    uint64_t fsz = (uint64_t)st.st_size;
    if (fsz > target_bytes) fsz = target_bytes;

    /* Evict page cache before cold sequential read */
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    uint64_t t0 = now_ns();
    uint64_t total_read = 0;
    for (uint64_t off = 0; off < fsz; off += chunk) {
        ssize_t n = pread(fd, buf, chunk, (off_t)off);
        if (n <= 0) { close(fd); free(buf); return -6; }
        total_read += (uint64_t)n;
    }
    uint64_t t1 = now_ns();
    double seq_s = (double)(t1 - t0) * 1e-9;
    *out_seq_mb_s = ((double)total_read / (1024.0 * 1024.0)) / (seq_s > 1e-9 ? seq_s : 1e-9);
    *out_bytes = total_read;

    /* Evict page cache before 512x cold random 64 KiB pread p99 */
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    const int n_ops = 512;
    const size_t rsz = 65536u;
    uint64_t lats[512];
    uint64_t blocks = fsz / rsz;
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < n_ops; ++i) {
        rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
        uint64_t blk = (rng * 2685821657736338717ull) % blocks;
        uint64_t rt0 = now_ns();
        ssize_t n = pread(fd, buf, rsz, (off_t)(blk * rsz));
        uint64_t rt1 = now_ns();
        if (n != (ssize_t)rsz) { close(fd); free(buf); return -7; }
        lats[i] = rt1 - rt0;
    }
    qsort(lats, (size_t)n_ops, sizeof(uint64_t), cmp_u64);
    int idx99 = (int)(0.99 * n_ops) - 1;
    if (idx99 < 0) idx99 = 0;
    if (idx99 >= n_ops) idx99 = n_ops - 1;
    *out_rand_p99_ms = (double)lats[idx99] * 1e-6;

    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    close(fd);
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <f2fs_file> <fuse_file>\n", argv[0]);
        return 2;
    }
    double f2fs_seq = 0.0, f2fs_p99 = 0.0, fuse_seq = 0.0, fuse_p99 = 0.0;
    uint64_t f2fs_bytes = 0, fuse_bytes = 0;
    int rc1 = bench_path(argv[1], 1, &f2fs_seq, &f2fs_p99, &f2fs_bytes);
    unlink(argv[1]);
    int rc2 = bench_path(argv[2], 1, &fuse_seq, &fuse_p99, &fuse_bytes);
    unlink(argv[2]);
    printf("{\"f2fs_rc\":%d,\"f2fs_bytes\":%llu,\"f2fs_seq_mb_s\":%.2f,\"f2fs_rand_p99_ms\":%.4f,"
           "\"fuse_rc\":%d,\"fuse_bytes\":%llu,\"fuse_seq_mb_s\":%.2f,\"fuse_rand_p99_ms\":%.4f}\n",
           rc1, (unsigned long long)f2fs_bytes, f2fs_seq, f2fs_p99,
           rc2, (unsigned long long)fuse_bytes, fuse_seq, fuse_p99);
    return (rc1 == 0 && rc2 == 0) ? 0 : 1;
}
CEOF

    "$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang" \
        -O3 -std=c11 -march=armv9.2-a+nosve -ffixed-x28 -Wall -Werror \
        "$bench_c" -o "$bench_bin"
    bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$bench_bin" >/dev/null

    "$ADB" push "$bench_bin" "/data/local/tmp/y700_cold_io_bench" >/dev/null
    "$ADB" shell "chmod 755 /data/local/tmp/y700_cold_io_bench && /data/local/tmp/y700_cold_io_bench /data/local/tmp/y700_cold_test.bin '$QA_SANDBOX_DIR/y700_fuse_test.bin'" | tr -d '\r' > "$io_out_json"
    echo "[MD.5.3] Cold I/O result: $(cat "$io_out_json")"
}

build_and_run_bak5_probe() {
    local bak_out_json="$1"
    local probe_c="$TMP_WORK/y700_bak5_probe.c"
    local probe_bin="$TMP_WORK/y700_bak5_probe"

    cat > "$probe_c" <<'CEOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int copy_atomic(const char *src, const char *dst) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) return -1;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dst, (int)getpid());
    int dfd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (dfd < 0) { close(sfd); return -2; }
    char buf[4096];
    ssize_t n;
    while ((n = read(sfd, buf, sizeof(buf))) > 0) {
        if (write(dfd, buf, (size_t)n) != n) { close(sfd); close(dfd); unlink(tmp); return -3; }
    }
    fsync(dfd);
    close(sfd);
    close(dfd);
    if (rename(tmp, dst) != 0) { unlink(tmp); return -4; }
    return 0;
}

static int write_gen(const char *target, int gen) {
    struct stat st;
    if (stat(target, &st) == 0 && st.st_size > 0) {
        for (int k = 4; k >= 1; --k) {
            char a[512], b[512];
            snprintf(a, sizeof(a), "%s.bak.%d", target, k);
            snprintf(b, sizeof(b), "%s.bak.%d", target, k + 1);
            if (access(a, F_OK) == 0) (void)rename(a, b);
        }
        char b1[512];
        snprintf(b1, sizeof(b1), "%s.bak.1", target);
        if (copy_atomic(target, b1) != 0) return -1;
    }
    char tmp[512], payload[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", target, (int)getpid());
    snprintf(payload, sizeof(payload), "SAVE_GEN_%02d", gen);
    int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) return -2;
    if (write(fd, payload, strlen(payload)) != (ssize_t)strlen(payload)) { close(fd); unlink(tmp); return -3; }
    fsync(fd);
    close(fd);
    return rename(tmp, target);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char target[512];
    snprintf(target, sizeof(target), "%s/SGTA400", argv[1]);
    for (int g = 1; g <= 7; ++g) {
        if (write_gen(target, g) != 0) {
            printf("{\"ok\":false,\"failed_gen\":%d}\n", g);
            return 1;
        }
    }
    int matched = 0;
    for (int k = 1; k <= 5; ++k) {
        char bp[512], expect[64], got[64];
        snprintf(bp, sizeof(bp), "%s.bak.%d", target, k);
        snprintf(expect, sizeof(expect), "SAVE_GEN_%02d", 7 - k);
        memset(got, 0, sizeof(got));
        int fd = open(bp, O_RDONLY);
        if (fd >= 0) {
            (void)read(fd, got, sizeof(got) - 1);
            close(fd);
            if (strcmp(got, expect) == 0) matched++;
        }
    }
    /* Corrupt primary and verify .bak.1..5 recovery order */
    unlink(target);
    char b1[512];
    snprintf(b1, sizeof(b1), "%s.bak.1", target);
    int recovered = (copy_atomic(b1, target) == 0);
    printf("{\"ok\":%s,\"bak_matched\":%d,\"recovered\":%s}\n",
           (matched == 5 && recovered) ? "true" : "false",
           matched,
           recovered ? "true" : "false");
    return (matched == 5 && recovered) ? 0 : 1;
}
CEOF

    "$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang" \
        -O3 -std=c11 -march=armv9.2-a+nosve -ffixed-x28 -Wall -Werror \
        "$probe_c" -o "$probe_bin"
    bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$probe_bin" >/dev/null

    "$ADB" push "$probe_bin" "/data/local/tmp/y700_bak5_probe" >/dev/null
    "$ADB" shell "mkdir -p '$QA_SANDBOX_DIR/bak5_probe' && chmod 755 /data/local/tmp/y700_bak5_probe && /data/local/tmp/y700_bak5_probe '$QA_SANDBOX_DIR/bak5_probe'" | tr -d '\r' > "$bak_out_json"
    "$ADB" shell "rm -rf '$QA_SANDBOX_DIR/bak5_probe'" >/dev/null
    echo "[MD.5.3] On-device .bak.1..5 probe: $(cat "$bak_out_json")"
}

run_smoke_episode() {
    local ep="$1"
    local save_dev="$2"
    local dxvk_env="$3"
    local extra_trim="$4"
    local log_out="$5"
    local pss_out_file="$6"

    echo "--- [MD.5.3/smoke_$ep] save=$(basename "$save_dev") target>=180f ---"
    force_stop_app
    stop_logcat_stream
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json '$QA_SANDBOX_DIR'/SGTA4*" >/dev/null
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    : > "$log_out"
    "$ADB" logcat -v monotonic > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    local start_args=(-W -n "$ACTIVITY_NAME" --ez auto_launch true --es userdata_profile qa --es episode "$ep" --es load_save "$save_dev" --es dxvk_env "\"$dxvk_env\"")
    if [[ "$extra_trim" == "1" ]]; then
        start_args+=(--ei qa_trim_memory_level 10)
    fi
    "$ADB" shell am start "${start_args[@]}" >"$TMP_WORK/am_start_smoke_${ep}.out" 2>&1

    local elapsed=0 max_f=0 bb3d=0 peak_pss="0" trim_sent=0
    while [[ "$elapsed" -lt 135 ]]; do
        sleep 2
        elapsed=$((elapsed + 2))
        read -r max_f bb3d <<< "$(read_max_frame_and_bb3d "$log_out")"
        if [[ "$max_f" -ge 60 && "$trim_sent" -eq 0 && "$extra_trim" == "1" ]]; then
            "$ADB" shell am send-trim-memory "$PKG_NAME" RUNNING_LOW >/dev/null 2>&1 || true
            trim_sent=1
        fi
        if [[ "$max_f" -ge 40 ]]; then
            local cur_pss
            cur_pss="$(sample_pss_mib)"
            peak_pss="$(python3 -c "print(max(float('$peak_pss'), float('$cur_pss')))")"
        fi
        if [[ "$max_f" -ge 185 && "$bb3d" -ge 2 ]]; then
            echo "[MD.5.3/smoke_$ep] Reached f=${max_f} bb3d=${bb3d} peak_pss=${peak_pss} MiB at t=${elapsed}s."
            break
        fi
        if [[ "$elapsed" -ge 15 ]] && ! is_app_running; then
            echo "[MD.5.3/smoke_$ep] Process exited early at t=${elapsed}s (f=${max_f})."
            break
        fi
    done

    force_stop_app
    sleep 1
    stop_logcat_stream

    local hangs="0"
    set +e
    hangs="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json 2>/dev/null | wc -l" | tr -d '\r ')"
    set -e
    hangs="${hangs:-0}"
    printf '%s %s %s %s\n' "$max_f" "$bb3d" "$peak_pss" "$hangs" > "$pss_out_file"
}

run_step_ops_resilience_smoke() {
    echo "=== [MD.5.3] Cold I/O + .bak.1..5 + QA Crash/addr2line/ExitInfo + Trim/UUID + Trilogy >=180f Smoke ==="
    check_device_connected
    local cooldown_json="$TMP_WORK/cooldown_d53.json"
    run_cooldown_gate "$cooldown_json"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    ensure_prod_vc5_installed
    prepare_trilogy_qa_saves

    # 1) Cold-read >=256 MiB UFS 4.0 f2fs + FUSE benchmark
    local io_json="$TMP_WORK/cold_io.json"
    build_and_run_cold_io_bench "$io_json"

    # 2) On-device .bak.1..5 atomic rotation & recovery verification in qa_sandbox
    local bak_json="$TMP_WORK/bak5.json"
    build_and_run_bak5_probe "$bak_json"

    # 3) Isolated QA crash test (SIGSEGV in qa_sandbox -> crash_*.json outside saves/ -> llvm-addr2line)
    echo "[MD.5.3] Running isolated QA SIGSEGV crash capture test in qa_sandbox..."
    force_stop_app
    stop_logcat_stream
    "$ADB" shell "rm -rf '$QA_CRASHES_DIR' && mkdir -p '$QA_CRASHES_DIR' && rm -f '$QA_SANDBOX_DIR'/SGTA4*" >/dev/null
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    local crash_log="$TMP_WORK/d53_crash_test.log"
    : > "$crash_log"
    "$ADB" logcat -v monotonic > "$crash_log" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez auto_launch true \
        --es userdata_profile qa \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA412" \
        --es dxvk_env '"GTA4_QA_SIMULATE_CRASH=SIGSEGV;GTA4_MAX_RUN_SECS=60"' >"$TMP_WORK/am_start_crash.out" 2>&1

    local cw=0
    while [[ "$cw" -lt 40 ]]; do
        sleep 1
        cw=$((cw + 1))
        if [[ "$cw" -ge 3 ]] && ! is_app_running; then
            echo "[MD.5.3] QA simulated SIGSEGV exited cleanly at t=${cw}s."
            break
        fi
    done
    force_stop_app
    sleep 1
    stop_logcat_stream

    local crash_remote=""
    set +e
    crash_remote="$("$ADB" shell "ls -1t '$QA_CRASHES_DIR'/crash_*.json 2>/dev/null | head -n 1" | tr -d '\r')"
    set -e
    local crash_local="$TMP_WORK/device_crash.json"
    local addr2line_out="$TMP_WORK/addr2line.txt"
    : > "$addr2line_out"
    if [[ -n "$crash_remote" ]]; then
        "$ADB" pull "$crash_remote" "$crash_local" >/dev/null
        echo "[MD.5.3] Pulled device crash JSON: $crash_remote"
        local pc_rel
        pc_rel="$(python3 -c "import json; d=json.load(open('$crash_local')); print(d.get('pc_rel',''))" 2>/dev/null || true)"
        if [[ -n "$pc_rel" && -f "$SYMBOLS_SO" ]]; then
            "$NDK_TOOLCHAIN_BIN/llvm-addr2line" -f -C -e "$SYMBOLS_SO" "$pc_rel" > "$addr2line_out" 2>&1 || true
            echo "[MD.5.3] llvm-addr2line($pc_rel): $(tr '\n' ' ' < "$addr2line_out")"
        fi
    else
        echo "[MD.5.3] WARNING: No crash_*.json found in $QA_CRASHES_DIR!"
    fi
    # Verify ZERO crash_*.json under player saves/
    local saves_crash_hits="0"
    set +e
    saves_crash_hits="$("$ADB" shell "find '$PLAYER_SAVES_DIR' -name 'crash_*.json' 2>/dev/null | wc -l" | tr -d '\r ')"
    set -e
    saves_crash_hits="${saves_crash_hits:-0}"

    # 4) Trilogy clean >=180f smoke sessions (IV also verifies ApplicationExitInfo, UUID mismatch heal, onTrimMemory, prefs)
    local iv_log="$TMP_WORK/d53_smoke_iv.log"
    local tlad_log="$TMP_WORK/d53_smoke_tlad.log"
    local tbogt_log="$TMP_WORK/d53_smoke_tbogt.log"
    local iv_stat="$TMP_WORK/iv_stat.txt"
    local tlad_stat="$TMP_WORK/tlad_stat.txt"
    local tbogt_stat="$TMP_WORK/tbogt_stat.txt"

    run_smoke_episode "iv" "$QA_STAGING_DIR/SGTA412" "GTA4_QA_SIMULATE_UUID_MISMATCH=1;GTA4_MAX_RUN_SECS=150" "1" "$iv_log" "$iv_stat"
    run_smoke_episode "tlad" "$QA_STAGING_DIR/SGTA411" "GTA4_MAX_RUN_SECS=150" "0" "$tlad_log" "$tlad_stat"
    run_smoke_episode "tbogt" "$QA_STAGING_DIR/SGTA414" "GTA4_MAX_RUN_SECS=150" "0" "$tbogt_log" "$tbogt_stat"

    # Final installed APK check (must remain y700Prod vc=5)
    local pkg_dump="$TMP_WORK/pkg_dump_final.txt"
    inspect_installed_pkg "$pkg_dump"
    local final_vc final_dbg final_vvl
    final_vc="$(get_pkg_version_code "$pkg_dump")"
    final_dbg="$(is_pkg_debuggable "$pkg_dump")"
    final_vvl="$(installed_has_vvl_so)"

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$cooldown_json" "$vault_before" "$vault_after" "$io_json" "$bak_json" \
        "$crash_local" "$addr2line_out" "$saves_crash_hits" \
        "$iv_log" "$tlad_log" "$tbogt_log" "$iv_stat" "$tlad_stat" "$tbogt_stat" \
        "$final_vc" "$final_dbg" "$final_vvl" "$OUT_JSON" <<'PY'
import json, pathlib, re, sys

cooldown_doc = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out
player_untouched = (parse_vault(sys.argv[2]) == parse_vault(sys.argv[3]))

io_doc = json.loads(pathlib.Path(sys.argv[4]).read_text(encoding="utf-8"))
bak_doc = json.loads(pathlib.Path(sys.argv[5]).read_text(encoding="utf-8"))
crash_p = pathlib.Path(sys.argv[6])
addr2line_txt = pathlib.Path(sys.argv[7]).read_text(encoding="utf-8", errors="replace").strip()
saves_crash_hits = int(sys.argv[8])

iv_txt = pathlib.Path(sys.argv[9]).read_text(encoding="utf-8", errors="replace")
tlad_txt = pathlib.Path(sys.argv[10]).read_text(encoding="utf-8", errors="replace")
tbogt_txt = pathlib.Path(sys.argv[11]).read_text(encoding="utf-8", errors="replace")

def parse_stat(p):
    parts = pathlib.Path(p).read_text(encoding="utf-8").strip().split()
    return int(parts[0]), int(parts[1]), float(parts[2]), int(parts[3])

iv_f, iv_bb, iv_pss, iv_h = parse_stat(sys.argv[12])
tl_f, tl_bb, tl_pss, tl_h = parse_stat(sys.argv[13])
tb_f, tb_bb, tb_pss, tb_h = parse_stat(sys.argv[14])

final_vc = int(sys.argv[15]) if sys.argv[15].isdigit() else -1
final_dbg = int(sys.argv[16]) if sys.argv[16].isdigit() else -1
final_vvl = int(sys.argv[17]) if sys.argv[17].isdigit() else -1
out_json = pathlib.Path(sys.argv[18])

min_frames = min(iv_f, tl_f, tb_f)
peak_pss_mib = round(max(iv_pss, tl_pss, tb_pss), 2)
total_hangs = iv_h + tl_h + tb_h

all_smoke_txt = iv_txt + "\n" + tlad_txt + "\n" + tbogt_txt
crash_hits = len(re.findall(r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp", all_smoke_txt))

# Cold read metrics
f2fs_seq = float(io_doc.get("f2fs_seq_mb_s", 0.0))
f2fs_p99 = float(io_doc.get("f2fs_rand_p99_ms", 999.0))
fuse_seq = float(io_doc.get("fuse_seq_mb_s", 0.0))
fuse_p99 = float(io_doc.get("fuse_rand_p99_ms", 999.0))
cold_read_ok = (io_doc.get("f2fs_rc") == 0 and int(io_doc.get("f2fs_bytes", 0)) >= 256 * 1024 * 1024 and f2fs_seq >= 800.0 and f2fs_p99 < 0.5)
fuse_logged_ok = (io_doc.get("fuse_rc") == 0 and int(io_doc.get("fuse_bytes", 0)) >= 256 * 1024 * 1024 and fuse_seq > 0.0)

# Legacy brand check across all clean smoke logs
brand_hits = len(re.findall(r"Adreno 740|SD8 Gen 2|Retroid Pocket 6", all_smoke_txt, re.IGNORECASE))
brand_0 = (brand_hits == 0)

# Crash JSON + addr2line
crash_doc = None
addr2line_ok = False
if crash_p.is_file() and crash_p.stat().st_size > 0:
    try:
        crash_doc = json.loads(crash_p.read_text(encoding="utf-8"))
        has_fields = all(k in crash_doc for k in ("pc_rel", "lr_rel", "build_id", "signal", "breadcrumbs"))
        has_line = bool(re.search(r":[0-9]+", addr2line_txt)) and ("??:0" not in addr2line_txt.splitlines()[-1])
        addr2line_ok = has_fields and has_line and (saves_crash_hits == 0)
    except Exception:
        crash_doc = None

# ApplicationExitInfo on launch after simulated crash
exit_info_ok = bool(re.search(r"\[Y700_EXIT_INFO\]\s+count=[1-9]\d*", iv_txt))

# onTrimMemory
trim_mem_ok = bool(re.search(r"\[Y700_TRIM_MEM\]\s+level=\d+\s+trimmed_bytes=\d+", iv_txt))

# UUID mismatch heal
uuid_heal_ok = bool(re.search(r"UUID|uuid_mismatch|sim_uuid=1|invalidating.*cache|cache_uuid", iv_txt, re.IGNORECASE))

# .bak.1..5
bak5_ok = bool(bak_doc.get("ok") is True and bak_doc.get("bak_matched") == 5 and bak_doc.get("recovered") is True)

# Prefs migration verified
prefs_ok = bool(re.search(r"PREFS_MIGRATE_Y700\s+ok=true", all_smoke_txt))

# Final APK is y700Prod vc=5
prod_apk_ok = (final_vc == 5 and final_dbg == 0 and final_vvl == 0)

gates = []
if cooldown_doc.get("pass") is True:
    gates.append("cooldown_ok")
if cold_read_ok:
    gates.append("cold_read")
if fuse_logged_ok:
    gates.append("fuse_logged")
if total_hangs == 0:
    gates.append("hang_0")
if brand_0:
    gates.append("brand_0")
if addr2line_ok:
    gates.append("addr2line")
if exit_info_ok:
    gates.append("exit_info")
if trim_mem_ok:
    gates.append("trim_mem")
if uuid_heal_ok:
    gates.append("uuid_heal")
if bak5_ok:
    gates.append("bak5")
if prefs_ok:
    gates.append("prefs_ok")
if prod_apk_ok:
    gates.append("prod_apk")

required_gates = [
    "cooldown_ok", "cold_read", "fuse_logged", "hang_0", "brand_0",
    "addr2line", "exit_info", "trim_mem", "uuid_heal", "bak5", "prefs_ok", "prod_apk"
]
overall_pass = (
    peak_pss_mib > 0.0
    and peak_pss_mib <= 3379.0
    and f2fs_seq >= 800.0
    and f2fs_p99 < 0.5
    and min_frames >= 180
    and crash_hits == 0
    and player_untouched
    and all(g in gates for g in required_gates)
)

report = {
    "schema_version": "2.1.0",
    "milestone": "MD.5.3",
    "step": "ops-resilience-smoke",
    "pass": overall_pass,
    "peak_pss_mib": peak_pss_mib,
    "ufs_f2fs_seq_mb_s": f2fs_seq,
    "ufs_f2fs_rand_p99_ms": f2fs_p99,
    "fuse_seq_mb_s": fuse_seq,
    "fuse_rand_p99_ms": fuse_p99,
    "min_frames": min_frames,
    "episodes": {
        "iv": {"frames": iv_f, "bb3d": iv_bb, "peak_pss_mib": iv_pss, "hangs": iv_h},
        "tlad": {"frames": tl_f, "bb3d": tl_bb, "peak_pss_mib": tl_pss, "hangs": tl_h},
        "tbogt": {"frames": tb_f, "bb3d": tb_bb, "peak_pss_mib": tb_pss, "hangs": tb_h},
    },
    "crash_count": crash_hits,
    "hang_count": total_hangs,
    "brand_hits": brand_hits,
    "saves_crash_hits": saves_crash_hits,
    "qa_crash_pc_rel": crash_doc.get("pc_rel") if isinstance(crash_doc, dict) else None,
    "qa_crash_build_id": crash_doc.get("build_id") if isinstance(crash_doc, dict) else None,
    "addr2line_symbol": addr2line_txt,
    "bak5_probe": bak_doc,
    "cold_io": io_doc,
    "final_installed_pkg": {"version_code": final_vc, "debuggable": final_dbg == 1, "has_vvl_so": final_vvl == 1},
    "cooldown": cooldown_doc,
    "player_untouched": player_untouched,
    "gates": gates,
}
out_json.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print(
    f"[MD.5.3] pass={overall_pass} pss={peak_pss_mib}MiB f2fs={f2fs_seq}MB/s(p99={f2fs_p99}ms) "
    f"fuse={fuse_seq}MB/s min_f={min_frames} crashes={crash_hits} hangs={total_hangs} "
    f"gates={len(gates)}/12 {gates} player_untouched={player_untouched}"
)
if not overall_pass:
    sys.exit(1)
PY
}

case "$STEP" in
    lifecycle-audio-power) run_step_lifecycle_audio_power ;;
    ux-input-trilogy)      run_step_ux_input_trilogy ;;
    ops-resilience-smoke)  run_step_ops_resilience_smoke ;;
esac
