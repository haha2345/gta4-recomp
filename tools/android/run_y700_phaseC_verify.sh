#!/usr/bin/env bash
# tools/android/run_y700_phaseC_verify.sh
#
# Pure macOS (/bin/bash 3.2 + BSD userland) real-device verification harness
# for GTA IV Recomp Phase C (MC.5.1 -> MC.5.2 -> MC.5.3) on Lenovo Legion
# Y700 Gen 5 (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Steps:
#   --step vvl-audit              (MC.5.1): y700VvlAudit dual fault injection + clean trilogy VVL/Sync audit
#   --step tbdr-fdm-mv            (MC.5.2): cooldown -> switch back to y700Prod -> 50% (mask==3) + Tier0 TBDR/FDM/MV
#   --step visual-playable-smoke  (MC.5.3): cooldown -> deterministic IV/SGTA412 A/B (bias & FDM) + trilogy >=180f smoke
#
# Invariants:
#   - Uses tools/android/_env.sh + "$ADB" (never bare adb).
#   - Strictly isolates QA runs under userdata_profile=qa (never touches player saves/).
#   - Auto-exits every session within GTA4_MAX_RUN_SECS <= 240 and force-stops on EXIT trap.
#   - Verifies saves/ SHA-256 bit-for-bit equality (player_untouched == true) in every step.
#
# Usage:
#   bash tools/android/run_y700_phaseC_verify.sh --step <vvl-audit|tbdr-fdm-mv|visual-playable-smoke> --json <out.json>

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
TELEMETRY_DIR="$VAULT_ROOT/telemetry"
PROD_APK="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
VVL_APK="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-vvl-audit.apk"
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
            echo "Usage: $(basename "$0") --step <vvl-audit|tbdr-fdm-mv|visual-playable-smoke> --json <out.json>"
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
    vvl-audit|tbdr-fdm-mv|visual-playable-smoke) ;;
    *)
        echo "[ERR] Invalid --step '$STEP' (expected vvl-audit|tbdr-fdm-mv|visual-playable-smoke)." >&2
        exit 2
        ;;
esac

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_phaseC_${STEP}.XXXXXX")"

force_stop_app() {
    set +e
    "$ADB" shell am force-stop "$PKG_NAME" >/dev/null 2>&1
    set -e
}

ACTIVE_LOGCAT_PID=""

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
    "$ADB" shell svc power stayon false >/dev/null 2>&1
    "$ADB" shell rm -rf "$QA_STAGING_DIR" "/data/local/tmp/gta4_qa_saves" >/dev/null 2>&1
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
    set -e
}

is_app_running() {
    local pid_out=""
    set +e
    pid_out="$("$ADB" shell pidof "$PKG_NAME" 2>/dev/null | tr -d '\r')"
    set -e
    [[ -n "$pid_out" ]]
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

# Read-only SHA-256 snapshot of player saves/ vault.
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
proc = subprocess.run(
    ["/usr/bin/bsdtar", "-xf", archive, "-C", dest, entry],
    capture_output=True,
    text=True,
)
if proc.returncode != 0:
    print(f"[ERR] bsdtar failed ({proc.returncode}): {proc.stderr}", file=sys.stderr)
    sys.exit(proc.returncode)
extracted = pathlib.Path(dest) / entry
if not extracted.is_file():
    print(f"[ERR] Extracted save missing: {extracted}", file=sys.stderr)
    sys.exit(1)
print(f"[OK] Extracted {entry} ({extracted.stat().st_size} bytes)")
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

    # Stage under qa_sandbox/_staging (on /sdcard/Download/GTAIV) so untrusted_app SELinux
    # can read saves in stageTestSceneSaveIfNeeded() -> slot_ready=1 across IV/TLAD/TBoGT.
    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* '/data/local/tmp/gta4_qa_saves' && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$iv_save_local" "$QA_STAGING_DIR/SGTA412" >/dev/null
    "$ADB" push "$extract_dir/TLAD-Backup/SGTA411" "$QA_STAGING_DIR/SGTA411" >/dev/null
    "$ADB" push "$extract_dir/TBoGT-Backup/SGTA414" "$QA_STAGING_DIR/SGTA414" >/dev/null
}

read_session_telemetry_from_log() {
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
    r"|Present\(\) frame #(\d+)"
)
bb3d_pat = re.compile(r"\[VK_FRAME_DIAG\]\s+f=(\d+).*?\bbb3d=1\b|\[VK_UI_DIAG\]\s+frame=(\d+).*?\bbb3d_drawn=1\b")
summary_pat = re.compile(
    r"\[VK_AUDIT_SUMMARY\].*?f=(\d+).*?qcom_mask_50pct=(\d+).*?qcom_mask_tier0=(\d+).*?fdm_passes=(\d+)"
)
steady_pat = re.compile(r"\[rgsc/QA\]\s+Outdoor steady confirmed:.*?frame=#(\d+)")
mx = 0
for m in frame_pat.finditer(txt):
    for g in m.groups():
        if g is not None:
            v = int(g)
            if v > mx:
                mx = v
bb3d_frames = set()
for m in bb3d_pat.finditer(txt):
    for g in m.groups():
        if g is not None:
            bb3d_frames.add(int(g))
mask_50 = 0
mask_t0 = 0
fdm_p = 0
for m in summary_pat.finditer(txt):
    sf, s50, st0, sfdm = int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))
    mask_50 = max(mask_50, s50)
    mask_t0 = max(mask_t0, st0)
    fdm_p = max(fdm_p, sfdm)
    if s50 > 0 or st0 > 0 or sfdm > 0:
        bb3d_frames.add(sf)
steady_m = steady_pat.findall(txt)
steady_f = int(steady_m[-1]) if steady_m else 0
print(f"{mx} {len(bb3d_frames)} {mask_50} {mask_t0} {fdm_p} {steady_f}")
PY
}

TOTAL_HANG_COUNT=0
LAST_SESSION_FRAME=0
LAST_SESSION_BB3D=0
LAST_SESSION_HANGS=0

# Launch a single QA session (enforcing GTA4_MAX_RUN_SECS <= 240 and userdata_profile=qa).
# require_mode: vvl | tbdr_50 | tbdr_tier0 | ab_fdm_off | ab_fdm_on | smoke | inject
run_qa_session() {
    local label="$1"
    local episode="$2"
    local load_save_dev="$3"
    local dxvk_env="$4"
    local benchmark_flag="$5"
    local target_frames="$6"
    local target_bb3d="$7"
    local require_mode="$8"
    local max_wait="$9"
    local log_out="${10}"
    local png_out="${11}"
    local upscaler_mode="${12:-}"

    if [[ "$max_wait" -gt 240 ]]; then
        echo "[ERR] Session '$label' max_wait=${max_wait} exceeds 240s safety cap." >&2
        exit 2
    fi

    echo "--- [$STEP/$label] episode=$episode bench=$benchmark_flag mode=$require_mode upscaler=${upscaler_mode:-default} target_f=$target_frames target_bb3d=$target_bb3d max_wait=${max_wait}s ---"
    force_stop_app
    stop_logcat_stream
    # Clear prior episode SGTA4* files inside qa_sandbox (never touching _staging or player saves/)
    "$ADB" shell "rm -f '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$TELEMETRY_DIR' && rm -f '$TELEMETRY_DIR'/hang_dump_*.json" >/dev/null
    wake_device
    set +e
    "$ADB" logcat -c >/dev/null 2>&1
    set -e

    # Stream unfiltered logcat continuously so [VK_VVL_ERR], SYNC-*, and [VK_AUDIT_SUMMARY]
    # lines can never rotate out of Android's ring buffer during long sessions.
    : > "$log_out"
    "$ADB" logcat -v time > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    local start_args=(-W -n "$ACTIVITY_NAME" --ez auto_launch true --es userdata_profile qa --es episode "$episode")
    if [[ "$benchmark_flag" == "1" ]]; then
        start_args+=(--ez benchmark true)
    fi
    if [[ -n "$upscaler_mode" ]]; then
        start_args+=(--ei upscaler_mode "$upscaler_mode")
    fi
    if [[ -n "$load_save_dev" ]]; then
        start_args+=(--es load_save "$load_save_dev")
    fi
    start_args+=(--es dxvk_env "\"$dxvk_env\"")

    set +e
    "$ADB" shell am start "${start_args[@]}" >"$TMP_WORK/${label}_am_start.out" 2>&1
    set -e

    local elapsed_ds=0 max_wait_ds=$((max_wait * 10))
    local max_frame=0 bb3d_cnt=0 mask_50=0 mask_t0=0 fdm_p=0 steady_f=0
    local seen_pid=0 captured=0 ready=0 sleep_s="1.5" step_ds=15
    while [[ "$elapsed_ds" -lt "$max_wait_ds" ]]; do
        sleep "$sleep_s"
        elapsed_ds=$((elapsed_ds + step_ds))
        if is_app_running; then
            seen_pid=1
        fi
        read -r max_frame bb3d_cnt mask_50 mask_t0 fdm_p steady_f <<< "$(read_session_telemetry_from_log "$log_out")"

        # Tighten polling cadence once real 3D frames begin on A/B captures.
        if [[ ( "$require_mode" == "ab_fdm_off" || "$require_mode" == "ab_fdm_on" ) && "$steady_f" -gt 0 ]]; then
            sleep_s="0.5"
            step_ds=5
        fi

        ready=0
        if [[ "$max_frame" -ge "$target_frames" && "$bb3d_cnt" -ge "$target_bb3d" ]]; then
            case "$require_mode" in
                tbdr_50)
                    if [[ "$mask_50" -eq 3 ]]; then ready=1; fi
                    ;;
                tbdr_tier0)
                    if [[ "$mask_t0" -ge 1 && "$fdm_p" -gt 0 ]]; then ready=1; fi
                    ;;
                ab_fdm_off)
                    if [[ "$steady_f" -gt 0 && "$max_frame" -ge $((steady_f + 120)) ]]; then ready=1; fi
                    ;;
                ab_fdm_on)
                    if [[ "$steady_f" -gt 0 && "$max_frame" -ge $((steady_f + 120)) && "$fdm_p" -gt 0 ]]; then ready=1; fi
                    ;;
                vvl|smoke|inject)
                    ready=1
                    ;;
            esac
        fi

        if [[ "$ready" -eq 1 ]]; then
            if [[ -n "$png_out" && "$captured" -eq 0 ]]; then
                "$ADB" exec-out screencap -p > "$png_out"
                captured=1
            fi
            echo "[$STEP/$label] Ready mode=$require_mode f=${max_frame} steady=${steady_f} bb3d=${bb3d_cnt} m50=${mask_50} mt0=${mask_t0} fdm=${fdm_p} at t=$((elapsed_ds / 10))s."
            break
        fi
        if [[ "$seen_pid" -eq 1 && "$elapsed_ds" -ge 150 ]] && ! is_app_running; then
            echo "[$STEP/$label] Process exited at t=$((elapsed_ds / 10))s (f=${max_frame} bb3d=${bb3d_cnt})."
            break
        fi
    done

    if [[ -n "$png_out" && "$captured" -eq 0 ]] && is_app_running; then
        set +e
        "$ADB" exec-out screencap -p > "$png_out"
        set -e
    fi

    force_stop_app
    sleep 1
    stop_logcat_stream

    # Accumulate hang dumps at the end of EVERY session so subsequent sessions cannot wipe them.
    local sess_hangs="0"
    set +e
    sess_hangs="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json 2>/dev/null | wc -l" | tr -d '\r ')"
    set -e
    sess_hangs="${sess_hangs:-0}"
    if [[ "$sess_hangs" -gt 0 ]]; then
        mkdir -p /tmp/phaseC_ab
        echo "[$STEP/$label] WARNING: detected ${sess_hangs} hang_dump file(s); pulling to /tmp/phaseC_ab/"
        local hlist=""
        set +e
        hlist="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json 2>/dev/null" | tr -d '\r')"
        set -e
        for hf in $hlist; do
            set +e
            "$ADB" pull "$hf" "/tmp/phaseC_ab/${label}_$(basename "$hf")" >/dev/null 2>&1
            set -e
        done
    fi
    echo "[$STEP/$label] session_hang_count=${sess_hangs}"
    LAST_SESSION_HANGS="$sess_hangs"
    LAST_SESSION_FRAME="$max_frame"
    LAST_SESSION_BB3D="$bb3d_cnt"
    TOTAL_HANG_COUNT=$((TOTAL_HANG_COUNT + sess_hangs))
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json" >/dev/null
}

run_cooldown_gate() {
    local out_file="$1"
    echo "[$STEP] Checking Y700 thermal cooldown gate (batt<=31.0C, soc<=42.0C)..."
    bash "$REPO_ROOT/tools/android/y700_hil_cooldown_wrapper.sh" \
        --check-only \
        --gates "$GATES_PATH" \
        --out "$out_file"
}

run_step_vvl_audit() {
    echo "=== [MC.5.1] y700VvlAudit Dual Injection + Trilogy 0 VVL/Sync Audit ==="
    check_device_connected
    if [[ ! -f "$VVL_APK" ]]; then
        echo "[ERR] Missing VVL audit APK: $VVL_APK" >&2
        exit 1
    fi

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    echo "[MC.5.1] Deploying y700VvlAudit APK via deploy_y700.sh --skip-launch..."
    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$VVL_APK" --skip-launch

    local dump_file="$TMP_WORK/pkg_dump.txt"
    inspect_installed_pkg "$dump_file"
    local vc dbg has_vvl
    vc="$(get_pkg_version_code "$dump_file")"
    dbg="$(is_pkg_debuggable "$dump_file")"
    has_vvl="$(installed_has_vvl_so)"
    echo "[MC.5.1] Installed vc=${vc:-missing} debuggable=${dbg} has_vvl_so=${has_vvl}"
    if [[ "$vc" != "4" || "$dbg" != "1" || "$has_vvl" != "1" ]]; then
        echo "[ERR] Expected y700VvlAudit vc=4 debuggable=1 has_vvl_so=1." >&2
        exit 1
    fi

    prepare_trilogy_qa_saves

    # 1) Dual fault injection run: must actively catch >=1 VUID error AND >=1 SYNC-* hazard
    local inj_log="$TMP_WORK/vvl_inject.log"
    run_qa_session "vvl_inject" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_VK_ENABLE_VVL=1;GTA4_QA_INJECT_VVL_ERROR=1;GTA4_MAX_RUN_SECS=60" "0" "30" "1" "inject" "75" "$inj_log" ""

    # 2) Clean trilogy VVL + SyncVal sessions (gated on real 3D bb3d=1 frames)
    local iv_log="$TMP_WORK/vvl_iv.log"
    local tlad_log="$TMP_WORK/vvl_tlad.log"
    local tbogt_log="$TMP_WORK/vvl_tbogt.log"

    run_qa_session "vvl_iv" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_VK_ENABLE_VVL=1;GTA4_MAX_RUN_SECS=150" "0" "120" "3" "vvl" "165" "$iv_log" ""
    run_qa_session "vvl_tlad" "tlad" "$QA_STAGING_DIR/SGTA411" \
        "GTA4_VK_ENABLE_VVL=1;GTA4_MAX_RUN_SECS=150" "0" "120" "3" "vvl" "165" "$tlad_log" ""
    run_qa_session "vvl_tbogt" "tbogt" "$QA_STAGING_DIR/SGTA414" \
        "GTA4_VK_ENABLE_VVL=1;GTA4_MAX_RUN_SECS=150" "0" "120" "3" "vvl" "165" "$tbogt_log" ""

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$REPO_ROOT" "$GATES_PATH" "$vault_before" "$vault_after" \
        "$inj_log" "$iv_log" "$tlad_log" "$tbogt_log" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, re, sys

repo_root = pathlib.Path(sys.argv[1])
gates = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
sys.path.insert(0, str(repo_root / "tools" / "qa"))
import mac_y700_shard_runner as sr

def parse_vault(path_s):
    out = {}
    for ln in pathlib.Path(path_s).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = {"size_bytes": int(parts[1]), "sha256": parts[2]}
    return out

before_v = parse_vault(sys.argv[3])
after_v = parse_vault(sys.argv[4])
player_untouched = (before_v == after_v)

inj_txt = pathlib.Path(sys.argv[5]).read_text(encoding="utf-8", errors="replace")
inj_layer = [int(x) for x in sr.VVL_LAYER_PAT.findall(inj_txt)]
inj_sync_act = [int(x) for x in sr.VVL_SYNC_ACT_PAT.findall(inj_txt)]
inj_cb = [int(x) for x in sr.VVL_CB_PAT.findall(inj_txt)]
inj_err = [int(x) for x in sr.VVL_ERR_PAT.findall(inj_txt)]
inj_sync = [int(x) for x in sr.VVL_SYNC_PAT.findall(inj_txt)]
injected_caught = bool(
    (max(inj_layer) if inj_layer else 0) == 1
    and (max(inj_sync_act) if inj_sync_act else 0) == 1
    and (max(inj_cb) if inj_cb else 0) > 0
    and (max(inj_err) if inj_err else 0) >= 1
    and (max(inj_sync) if inj_sync else 0) >= 1
)

ep_results = {}
shard_spec = gates["shards"][0]
all_eps_ok = True
layer_ok_all = True
sync_ok_all = True
max_err = -1
max_sync = -1
max_unk = -1
episodes_verified = 0
seen_err = []
seen_sync = []
seen_unk = []

for ep, lp in (("iv", sys.argv[6]), ("tlad", sys.argv[7]), ("tbogt", sys.argv[8])):
    res = sr.evaluate_y700_shard(shard_spec=shard_spec, gates=gates, log_path=pathlib.Path(lp), vvl_variant=True)
    vvl = res.get("vvl") or {}
    ep_txt = pathlib.Path(lp).read_text(encoding="utf-8", errors="replace")
    has_bb3d = bool(
        re.search(r"\[VK_FRAME_DIAG\].*?\bbb3d=1\b|\[VK_UI_DIAG\].*?\bbb3d_drawn=1\b", ep_txt)
        or re.search(r"\[VK_AUDIT_SUMMARY\].*?(?:qcom_tile_mask_dec=[1-9]\d*|fdm_passes=[1-9]\d*)", ep_txt)
    )
    ep_ok = (res["status"] == "PASS" and res["vvl_status"] == "PASS" and has_bb3d)
    if ep_ok:
        episodes_verified += 1
    else:
        all_eps_ok = False
    if vvl.get("layer_active") != 1:
        layer_ok_all = False
    if vvl.get("sync_active") != 1:
        sync_ok_all = False
    if "errors" in vvl:
        seen_err.append(int(vvl["errors"]))
    if "sync_hazards" in vvl:
        seen_sync.append(int(vvl["sync_hazards"]))
    if "unknown_structs" in vvl:
        seen_unk.append(int(vvl["unknown_structs"]))
    ep_results[ep] = {
        "status": res["status"],
        "vvl_status": res["vvl_status"],
        "has_bb3d_3d_frame": has_bb3d,
        "vvl": vvl,
        "errors": res["errors"],
    }

if seen_err:
    max_err = max(seen_err)
if seen_sync:
    max_sync = max(seen_sync)
if seen_unk:
    max_unk = max(seen_unk)

passed = bool(
    layer_ok_all
    and sync_ok_all
    and injected_caught
    and max_err == 0
    and max_sync == 0
    and max_unk == 0
    and episodes_verified == 3
    and player_untouched
)

report = {
    "milestone": "MC.5.1",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": passed,
    "vvl_layer_active": layer_ok_all,
    "vvl_sync_active": sync_ok_all,
    "injected_vuid_and_sync_caught": injected_caught,
    "vvl_error_count": max_err,
    "vvl_sync_hazard_count": max_sync,
    "unknown_struct_count": max_unk,
    "trilogy_episodes_verified": episodes_verified,
    "player_untouched": player_untouched,
    "injection_counts": {
        "layer_active": max(inj_layer) if inj_layer else 0,
        "sync_active": max(inj_sync_act) if inj_sync_act else 0,
        "callbacks": max(inj_cb) if inj_cb else 0,
        "errors": max(inj_err) if inj_err else 0,
        "sync_hazards": max(inj_sync) if inj_sync else 0,
    },
    "episodes": ep_results,
    "player_vault_baseline": {
        "device_dir": "/sdcard/Download/GTAIV/_y700_userdata/saves",
        "file_count": len(before_v),
        "files": before_v,
    },
}
pathlib.Path(sys.argv[9]).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({k: report[k] for k in (
    "milestone", "pass", "vvl_layer_active", "vvl_sync_active",
    "injected_vuid_and_sync_caught", "vvl_error_count", "vvl_sync_hazard_count",
    "unknown_struct_count", "trilogy_episodes_verified", "player_untouched",
)}, indent=2))
sys.exit(0 if passed else 1)
PY
}

run_step_tbdr_fdm_mv() {
    echo "=== [MC.5.2] Cooldown -> Switch Back to y700Prod -> 50% & Tier0 TBDR/FDM/MV ==="
    check_device_connected
    if [[ ! -f "$PROD_APK" ]]; then
        echo "[ERR] Missing production APK: $PROD_APK" >&2
        exit 1
    fi

    local cooldown_json="$TMP_WORK/cooldown_c52.json"
    run_cooldown_gate "$cooldown_json"

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    echo "[MC.5.2] Switching back to y700Prod APK via deploy_y700.sh --skip-launch..."
    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$PROD_APK" --skip-launch

    local dump_file="$TMP_WORK/pkg_dump.txt"
    inspect_installed_pkg "$dump_file"
    local vc dbg has_vvl
    vc="$(get_pkg_version_code "$dump_file")"
    dbg="$(is_pkg_debuggable "$dump_file")"
    has_vvl="$(installed_has_vvl_so)"
    echo "[MC.5.2] Installed vc=${vc:-missing} debuggable=${dbg} has_vvl_so=${has_vvl}"
    if [[ "$vc" != "4" || "$dbg" != "0" || "$has_vvl" != "0" ]]; then
        echo "[ERR] Expected y700Prod vc=4 debuggable=0 has_vvl_so=0." >&2
        exit 1
    fi

    prepare_trilogy_qa_saves

    local log_50="$TMP_WORK/tbdr_50pct.log"
    local log_tier0="$TMP_WORK/tbdr_tier0.log"

    run_qa_session "tbdr_50pct" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_3D_SCALE=50;GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=150" "0" "90" "1" "tbdr_50" "165" "$log_50" ""
    run_qa_session "tbdr_tier0" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=150" "0" "90" "1" "tbdr_tier0" "165" "$log_tier0" "" "3"

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$cooldown_json" "$vault_before" "$vault_after" "$vc" "$dbg" "$has_vvl" \
        "$log_50" "$log_tier0" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, re, sys

cool = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
def parse_vault(path_s):
    out = {}
    for ln in pathlib.Path(path_s).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = {"size_bytes": int(parts[1]), "sha256": parts[2]}
    return out

before_v = parse_vault(sys.argv[2])
after_v = parse_vault(sys.argv[3])
player_untouched = (before_v == after_v)
prod_apk_active = (int(sys.argv[4]) == 4 and sys.argv[5] == "0" and sys.argv[6] == "0")

SUMMARY_RE = re.compile(
    r"\[VK_AUDIT_SUMMARY\].*?drs_pct=(\d+).*?qcom_tile_mask_dec=(\d+)"
    r".*?qcom_mask_50pct=(\d+).*?qcom_mask_tier0=(\d+)"
    r".*?fdm_passes=(\d+).*?mv_bytes_saved=(\d+)"
    r".*?create_image_fail=(\d+).*?vk_tile_demote=(\d+)"
)

def parse_summaries(path_s):
    txt = pathlib.Path(path_s).read_text(encoding="utf-8", errors="replace")
    rows = []
    for m in SUMMARY_RE.finditer(txt):
        rows.append({
            "drs_pct": int(m.group(1)),
            "qcom_tile_mask_dec": int(m.group(2)),
            "qcom_mask_50pct": int(m.group(3)),
            "qcom_mask_tier0": int(m.group(4)),
            "fdm_passes": int(m.group(5)),
            "mv_bytes_saved": int(m.group(6)),
            "create_image_fail": int(m.group(7)),
            "vk_tile_demote": int(m.group(8)),
        })
    return rows

rows_50 = parse_summaries(sys.argv[7])
rows_t0 = parse_summaries(sys.argv[8])

mask_50 = max((r["qcom_mask_50pct"] for r in rows_50), default=0)
mask_t0 = max((r["qcom_mask_tier0"] for r in rows_t0), default=0)
fdm_passes = max((r["fdm_passes"] for r in rows_t0), default=0)
mv_saved = max((r["mv_bytes_saved"] for r in rows_t0), default=0)
cimg_fail = max((r["create_image_fail"] for r in (rows_50 + rows_t0)), default=-1)
demote = max((r["vk_tile_demote"] for r in (rows_50 + rows_t0)), default=-1)
cooldown_ok = bool(cool.get("pass") is True)

passed = bool(
    cooldown_ok
    and prod_apk_active
    and mask_50 == 3
    and mask_t0 >= 1
    and fdm_passes > 0
    and mv_saved >= 19922944
    and cimg_fail == 0
    and demote == 0
    and player_untouched
)

report = {
    "milestone": "MC.5.2",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": passed,
    "cooldown_gate_pass": cooldown_ok,
    "cooldown": cool,
    "prod_apk_active": prod_apk_active,
    "qcom_tile_mask_50pct": mask_50,
    "qcom_tile_mask_tier0": mask_t0,
    "fdm_passes": fdm_passes,
    "mv_bytes_saved": mv_saved,
    "create_image_fail": cimg_fail,
    "vk_tile_demote": demote,
    "player_untouched": player_untouched,
    "summary_samples_50pct": rows_50[-3:],
    "summary_samples_tier0": rows_t0[-3:],
}
pathlib.Path(sys.argv[9]).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({k: report[k] for k in (
    "milestone", "pass", "cooldown_gate_pass", "prod_apk_active",
    "qcom_tile_mask_50pct", "qcom_tile_mask_tier0", "fdm_passes",
    "mv_bytes_saved", "create_image_fail", "vk_tile_demote", "player_untouched",
)}, indent=2))
sys.exit(0 if passed else 1)
PY
}

run_step_visual_playable_smoke() {
    echo "=== [MC.5.3] Cooldown -> Daytime Striping & FDM A/B + Trilogy >=180f Smoke ==="
    check_device_connected

    local cooldown_json="$TMP_WORK/cooldown_c53.json"
    run_cooldown_gate "$cooldown_json"

    if [[ ! -f "$PROD_APK" ]]; then
        echo "[ERR] Missing production APK: $PROD_APK" >&2
        exit 1
    fi
    echo "[MC.5.3] Deploying latest y700Prod APK via deploy_y700.sh --skip-launch..."
    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$PROD_APK" --skip-launch

    local dump_file="$TMP_WORK/pkg_dump.txt"
    inspect_installed_pkg "$dump_file"
    local vc dbg has_vvl
    vc="$(get_pkg_version_code "$dump_file")"
    dbg="$(is_pkg_debuggable "$dump_file")"
    has_vvl="$(installed_has_vvl_so)"
    if [[ "$vc" != "4" || "$dbg" != "0" || "$has_vvl" != "0" ]]; then
        echo "[ERR] Expected y700Prod vc=4 debuggable=0 has_vvl_so=0 before MC.5.3." >&2
        exit 1
    fi

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    prepare_trilogy_qa_saves

    # Deterministic daytime A/B captures on IV/SGTA412 (star_junction_day)
    TOTAL_HANG_COUNT=0
    local log_bias_off="$TMP_WORK/ab_bias_off.log"
    local png_bias_off="$TMP_WORK/ab_bias_off.png"
    local log_bias_on="$TMP_WORK/ab_bias_on.log"
    local png_bias_on="$TMP_WORK/ab_bias_on.png"
    local log_fdm_off="$TMP_WORK/ab_fdm_off.log"
    local png_fdm_off="$TMP_WORK/ab_fdm_off.png"
    local log_fdm_on="$TMP_WORK/ab_fdm_on.log"
    local png_fdm_on="$TMP_WORK/ab_fdm_on.png"

    # 1) Daytime outdoor shadow striping A/B (IV/SGTA412 + star_junction_day, zero traffic, locked camera, DRS=56%)
    run_qa_session "ab_bias_off" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_QA_SCENE=star_junction_day;GTA4_QA_DENSITY_MULT=0.0;GTA4_QA_LOCK_CAMERA=1;GTA4_3D_SCALE=56;GTA4_VK_R32F_BIAS_UNIT=0.0;GTA4_VK_ENABLE_FDM=0;GTA4_VK_DISABLE_FDM=1;GTA4_MAX_RUN_SECS=140" "0" "1200" "4" "ab_fdm_off" "160" "$log_bias_off" "$png_bias_off"
    local f_bias_off="$LAST_SESSION_FRAME"
    run_qa_session "ab_bias_on" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_QA_SCENE=star_junction_day;GTA4_QA_DENSITY_MULT=0.0;GTA4_QA_LOCK_CAMERA=1;GTA4_3D_SCALE=56;GTA4_VK_ENABLE_FDM=0;GTA4_VK_DISABLE_FDM=1;GTA4_MAX_RUN_SECS=140" "0" "1200" "4" "ab_fdm_off" "160" "$log_bias_on" "$png_bias_on"
    local f_bias_on="$LAST_SESSION_FRAME"

    # 2) Deterministic zero-sway FDM=OFF vs FDM=ON A/B (static IV/SGTA412, bench=0, DRS=56%, exact frame aligned)
    run_qa_session "ab_fdm_off" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_3D_SCALE=56;GTA4_VK_ENABLE_FDM=0;GTA4_VK_DISABLE_FDM=1;GTA4_MAX_RUN_SECS=120" "0" "1260" "4" "vvl" "140" "$log_fdm_off" "$png_fdm_off"
    local f_fdm_off="$LAST_SESSION_FRAME"
    run_qa_session "ab_fdm_on" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_3D_SCALE=56;GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=120" "0" "1260" "4" "tbdr_tier0" "140" "$log_fdm_on" "$png_fdm_on"
    local f_fdm_on="$LAST_SESSION_FRAME"

    mkdir -p /tmp/phaseC_ab
    cp -f "$png_bias_off" /tmp/phaseC_ab/mc53_bias_off.png
    cp -f "$png_bias_on" /tmp/phaseC_ab/mc53_bias_on.png
    cp -f "$png_fdm_off" /tmp/phaseC_ab/mc53_fdm_off.png
    cp -f "$png_fdm_on" /tmp/phaseC_ab/mc53_fdm_on.png

    # 3) Trilogy >=180-frame playable smoke (real 3D frames required)
    local smoke_iv_log="$TMP_WORK/smoke_iv.log"
    local smoke_tlad_log="$TMP_WORK/smoke_tlad.log"
    local smoke_tbogt_log="$TMP_WORK/smoke_tbogt.log"

    run_qa_session "smoke_iv" "iv" "$QA_STAGING_DIR/SGTA412" \
        "GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=180" "0" "180" "3" "smoke" "195" "$smoke_iv_log" ""
    run_qa_session "smoke_tlad" "tlad" "$QA_STAGING_DIR/SGTA411" \
        "GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=180" "0" "180" "3" "smoke" "195" "$smoke_tlad_log" ""
    run_qa_session "smoke_tbogt" "tbogt" "$QA_STAGING_DIR/SGTA414" \
        "GTA4_VK_ENABLE_FDM=1;GTA4_MAX_RUN_SECS=180" "0" "180" "3" "smoke" "195" "$smoke_tbogt_log" ""

    local hang_count="$TOTAL_HANG_COUNT"

    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - "$REPO_ROOT" "$cooldown_json" "$vault_before" "$vault_after" \
        "$png_bias_off" "$png_bias_on" "$png_fdm_off" "$png_fdm_on" \
        "$log_fdm_off" "$log_fdm_on" \
        "$f_bias_off" "$f_bias_on" "$f_fdm_off" "$f_fdm_on" \
        "$smoke_iv_log" "$smoke_tlad_log" "$smoke_tbogt_log" \
        "$hang_count" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, re, sys

repo_root = pathlib.Path(sys.argv[1])
sys.path.insert(0, str(repo_root / "tools" / "qa"))
import img_compare as ic
import audit_shadow_striping as ass

cool = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))

def parse_vault(path_s):
    out = {}
    for ln in pathlib.Path(path_s).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = {"size_bytes": int(parts[1]), "sha256": parts[2]}
    return out

before_v = parse_vault(sys.argv[3])
after_v = parse_vault(sys.argv[4])
player_untouched = (before_v == after_v)

p_bias_off = pathlib.Path(sys.argv[5])
p_bias_on = pathlib.Path(sys.argv[6])
p_fdm_off = pathlib.Path(sys.argv[7])
p_fdm_on = pathlib.Path(sys.argv[8])
l_fdm_off = pathlib.Path(sys.argv[9]).read_text(encoding="utf-8", errors="replace")
l_fdm_on = pathlib.Path(sys.argv[10]).read_text(encoding="utf-8", errors="replace")
f_bias_off, f_bias_on, f_fdm_off, f_fdm_on = (
    int(sys.argv[11]), int(sys.argv[12]), int(sys.argv[13]), int(sys.argv[14])
)

FDM_SUMMARY_RE = re.compile(r"\[VK_AUDIT_SUMMARY\].*?fdm_passes=(\d+)")
def max_fdm_passes(log_txt):
    vals = [int(m.group(1)) for m in FDM_SUMMARY_RE.finditer(log_txt)]
    return max(vals) if vals else -1

fdm_off_passes = max_fdm_passes(l_fdm_off)
fdm_on_passes = max_fdm_passes(l_fdm_on)
fdm_toggle_verified = bool(fdm_off_passes == 0 and fdm_on_passes > 0)
fdm_spread = abs(f_fdm_on - f_fdm_off)
bias_spread = abs(f_bias_on - f_bias_off)
frames_aligned = bool(min(f_fdm_off, f_fdm_on) >= 180 and fdm_spread <= 30 and min(f_bias_off, f_bias_on) >= 180 and bias_spread <= 30)

def striping_ratio_native_roi(png_p, x0f, x1f, y0f, y1f):
    # Measure at native 3040x1904 (no 4x box downsample that erases 1-2px shadow striping).
    w, h, rgb = ic.decode_png_rgb(png_p)
    x0, x1 = int(w * x0f), int(w * x1f)
    y0, y1 = int(h * y0f), int(h * y1f)
    stride = w * 3
    rows = []
    for y in range(y0, y1):
        base = y * stride
        row = []
        for x in range(x0, x1):
            idx = base + x * 3
            row.append(0.299 * rgb[idx] + 0.587 * rgb[idx + 1] + 0.114 * rgb[idx + 2])
        rows.append(row)
    return ass.compute_vertical_striping_ratio(rows)

def nonzero_diff_count(a_p, b_p):
    aw, ah, argb = ic.decode_png_rgb(a_p)
    bw, bh, brgb = ic.decode_png_rgb(b_p)
    aws, ahs, argbs = ic.downsample_rgb(aw, ah, argb, max_width=760)
    bws, bhs, brgbs = ic.downsample_rgb(bw, bh, brgb, max_width=760)
    if (aws, ahs) != (bws, bhs):
        return -1
    cnt = 0
    for i in range(0, len(argbs), 3):
        if argbs[i] != brgbs[i] or argbs[i + 1] != brgbs[i + 1] or argbs[i + 2] != brgbs[i + 2]:
            cnt += 1
    return cnt

bias_ab_cmp = ic.compare_images(p_bias_on, golden_path=p_bias_off, ssim_min=0.92, psnr_min=28.0)
fdm_ab_cmp = ic.compare_images(p_fdm_on, golden_path=p_fdm_off, ssim_min=0.92, psnr_min=28.0)

bias_diff_px = nonzero_diff_count(p_bias_off, p_bias_on)
fdm_diff_px = nonzero_diff_count(p_fdm_off, p_fdm_on)

# Native 3040x1904 sunlit Star Junction pavement ROI (excluding top/side HUD pills & Niko center)
ratio_off = round(striping_ratio_native_roi(p_bias_off, 0.33, 0.44, 0.58, 0.92), 6)
ratio_on = round(striping_ratio_native_roi(p_bias_on, 0.33, 0.44, 0.58, 0.92), 6)
ratio_off_world = round(striping_ratio_native_roi(p_bias_off, 0.18, 0.78, 0.12, 0.92), 6)
ratio_on_world = round(striping_ratio_native_roi(p_bias_on, 0.18, 0.78, 0.12, 0.92), 6)

# Daytime shadow striping strictly eliminated (never passes if ratio_on > 0.0005)
striping_eliminated = bool(
    bias_diff_px > 0
    and ratio_on <= 0.0005
    and (ratio_on <= ratio_off or (ratio_off <= 0.0001 and ratio_on <= 0.0001))
)

# Forbid self-compare, zero-diff fake green, dead FDM toggle, or drifted capture frames
cross_config_ab_compared = bool(
    frames_aligned
    and fdm_toggle_verified
    and bias_diff_px > 0
    and fdm_diff_px > 0
    and bias_ab_cmp["psnr_db"] < 99.0
    and fdm_ab_cmp["psnr_db"] < 99.0
)
subrect_clip = bool(bias_ab_cmp["subrect_clip"] or fdm_ab_cmp["subrect_clip"])
min_ssim = float(fdm_ab_cmp["ssim"])
min_psnr = float(fdm_ab_cmp["psnr_db"])

frame_pat = re.compile(
    r"\[VK_FRAME_DIAG\]\s+f=(\d+)"
    r"|\[VK_UI_DIAG\]\s+frame=(\d+)"
    r"|\[VK_CPU_TELEM\]\s+f=(\d+)"
    r"|\[VK_PSO_TELEM\]\s+frame_idx=(\d+)"
    r"|\[VK_DISP_TIMING\]\s+f=(\d+)"
    r"|Present\(\) frame #(\d+)"
)

def parse_smoke(ep, lp):
    txt = pathlib.Path(lp).read_text(encoding="utf-8", errors="replace")
    mx = 0
    for m in frame_pat.finditer(txt):
        for g in m.groups():
            if g is not None:
                v = int(g)
                if v > mx:
                    mx = v
    has_bb3d = bool(
        re.search(r"\[VK_FRAME_DIAG\].*?\bbb3d=1\b|\[VK_UI_DIAG\].*?\bbb3d_drawn=1\b", txt)
        or re.search(r"\[VK_AUDIT_SUMMARY\].*?(?:qcom_tile_mask_dec=[1-9]\d*|fdm_passes=[1-9]\d*)", txt)
    )
    crashes = [
        ln for ln in txt.splitlines()
        if (
            "FATAL EXCEPTION" in ln
            or "Fatal signal " in ln
            or "ANR in com.gta4recomp" in ln
            or "signal 4 (" in ln
            or "signal 11 (" in ln
            or "signal 6 (" in ln
            or "signal 7 (" in ln
        )
    ]
    demotes = len(re.findall(r"\[VK_TILE_DEMOTE\]", txt))
    return {
        "episode": ep,
        "frames_rendered": mx,
        "has_bb3d_3d_frame": has_bb3d,
        "crash_count": len(crashes),
        "vk_tile_demote": demotes,
    }

smokes = [
    parse_smoke("iv", sys.argv[15]),
    parse_smoke("tlad", sys.argv[16]),
    parse_smoke("tbogt", sys.argv[17]),
]
min_frames = min(s["frames_rendered"] for s in smokes)
all_smokes_3d = all(s["has_bb3d_3d_frame"] for s in smokes)
crash_count = sum(s["crash_count"] for s in smokes)
hang_count = int(sys.argv[18])
cooldown_ok = bool(cool.get("pass") is True)
smoke_tile_demote = sum(s["vk_tile_demote"] for s in smokes)

passed = bool(
    cooldown_ok
    and striping_eliminated
    and cross_config_ab_compared
    and not subrect_clip
    and min_ssim >= 0.92
    and min_psnr >= 28.0
    and min_frames >= 180
    and all_smokes_3d
    and crash_count == 0
    and hang_count == 0
    and smoke_tile_demote == 0
    and player_untouched
)

report = {
    "milestone": "MC.5.3",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": passed,
    "cooldown_gate_pass": cooldown_ok,
    "cooldown": cool,
    "facial_shadow_striping_eliminated": striping_eliminated,
    "cross_config_ab_compared": cross_config_ab_compared,
    "frames_aligned": frames_aligned,
    "capture_frames": {
        "bias_off": f_bias_off,
        "bias_on": f_bias_on,
        "bias_spread": bias_spread,
        "fdm_off": f_fdm_off,
        "fdm_on": f_fdm_on,
        "fdm_spread": fdm_spread,
    },
    "fdm_toggle_verified": fdm_toggle_verified,
    "fdm_passes_by_run": {"fdm_off": fdm_off_passes, "fdm_on": fdm_on_passes},
    "all_smokes_3d": all_smokes_3d,
    "subrect_clip": subrect_clip,
    "min_ssim": min_ssim,
    "min_psnr_db": min_psnr,
    "min_frames_rendered": min_frames,
    "crash_count": crash_count,
    "hang_count": hang_count,
    "vk_tile_demote": smoke_tile_demote,
    "player_untouched": player_untouched,
    "bias_ab": {
        "scene": "star_junction_day_zero_traffic_locked_cam",
        "measurement_resolution": "native_3040x1904",
        "sunlit_roi": [0.33, 0.44, 0.58, 0.92],
        "striping_ratio_off": ratio_off,
        "striping_ratio_on": ratio_on,
        "world_roi_striping_off": ratio_off_world,
        "world_roi_striping_on": ratio_on_world,
        "nonzero_diff_pixels": bias_diff_px,
        "compare": bias_ab_cmp,
    },
    "fdm_ab": {
        "scene": "iv_sgta412_static_locked_drs56",
        "nonzero_diff_pixels": fdm_diff_px,
        "compare": fdm_ab_cmp,
    },
    "trilogy_smoke": smokes,
}
pathlib.Path(sys.argv[19]).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({k: report[k] for k in (
    "milestone", "pass", "cooldown_gate_pass", "facial_shadow_striping_eliminated",
    "cross_config_ab_compared", "subrect_clip", "min_ssim", "min_psnr_db",
    "min_frames_rendered", "crash_count", "hang_count", "player_untouched",
)}, indent=2))
sys.exit(0 if passed else 1)
PY
}

case "$STEP" in
    vvl-audit)             run_step_vvl_audit ;;
    tbdr-fdm-mv)           run_step_tbdr_fdm_mv ;;
    visual-playable-smoke) run_step_visual_playable_smoke ;;
esac
