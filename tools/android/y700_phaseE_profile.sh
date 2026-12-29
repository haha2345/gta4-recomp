#!/usr/bin/env bash
# tools/android/y700_phaseE_profile.sh
#
# Pure macOS (/bin/bash 3.2 + BSD userland) on-device Y700 Gen 5 (TB323FU)
# profiling harness for Phase E:
#   --step ic-ab       (ME.4.1): Stage-1 IC 256K (16384) vs 128K (8192) A/B PMU
#                                adjudication via simpleperf stat --app (60s 3D)
#                                -> writes docs/phases/evidence/phaseE/ic_ab_decision.json
#   --step harvest-pgo (ME.4.2): Trilogy 3-episode PGO .profraw harvest
#                                (IV SGTA4102 165s / TLAD SGTA424 135s / TBoGT SGTA428 135s)
#                                -> merges build/pgo/gta4_y700_full.profdata via NDK llvm-profdata
#
# Invariants:
#   - Sources tools/android/_env.sh and invokes "$ADB" (never bare adb).
#   - Never uses app_profiler.py, Homebrew tools, or ic_winner.env.
#   - Every on-device toybox sha256sum carries '# [on-device-toybox]'.
#   - Strictly runs with userdata_profile=qa and verifies player_untouched == true.
#   - Every run is <= 180s with trap am force-stop com.gta4recomp and HIL cooldown gate.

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
QA_STAGING_DIR="$QA_SANDBOX_DIR/_staging_phaseE"
SAVE_CORPUS_DIR="${GTA4_SAVE_CORPUS_DIR:-$REPO_ROOT/..}"
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"

APK_IC256K="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-ic256k.apk"
APK_IC128K="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-ic128k.apk"
APK_PGOGEN="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-pgo-gen.apk"
SYM_IC256K="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp-ic256k.so"
SYM_IC128K="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp-ic128k.so"
IC_DECISION_JSON="$REPO_ROOT/docs/phases/evidence/phaseE/ic_ab_decision.json"
PGO_OUT_DIR="$REPO_ROOT/build/pgo"
PGO_MERGED_PATH="$PGO_OUT_DIR/gta4_y700_full.profdata"

STEP=""
OUT_JSON=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --step) STEP="$2"; shift 2 ;;
        --json) OUT_JSON="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $(basename "$0") --step <ic-ab|harvest-pgo> --json <out.json>"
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
    ic-ab|harvest-pgo) ;;
    *)
        echo "[ERR] Invalid --step '$STEP' (expected ic-ab or harvest-pgo)." >&2
        exit 2
        ;;
esac

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_phaseE_${STEP}.XXXXXX")"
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
    "$ADB" shell svc power stayon false >/dev/null 2>&1
    "$ADB" shell rm -rf "$QA_STAGING_DIR" "$QA_SANDBOX_DIR"/SGTA4* >/dev/null 2>&1
    set -e
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT

ensure_out_dir() {
    mkdir -p "$(dirname "$OUT_JSON")"
}

check_device_connected() {
    local state="" model=""
    set +e
    state="$("$ADB" get-state 2>/dev/null | tr -d '\r')"
    model="$("$ADB" shell getprop ro.product.model 2>/dev/null | tr -d '\r')"
    set -e
    if [[ "$state" != "device" ]]; then
        echo "[ERR] No ADB device in 'device' state (got '$state')." >&2
        exit 1
    fi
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

run_cooldown_gate() {
    local out_file="$1"
    echo "[$STEP] Checking Y700 HIL cooldown gate (batt<=31.0C, soc<=42.0C)..."
    force_stop_app
    local attempt=0
    while [[ "$attempt" -lt 30 ]]; do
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
        echo "[$STEP] Cooling down (attempt ${attempt}/30, sleeping 10s with screen off)..."
        set +e
        "$ADB" shell svc power stayon false >/dev/null 2>&1
        "$ADB" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1
        set -e
        sleep 10
    done
    echo "[ERR] Y700 failed to cool below gate threshold after 300s." >&2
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

read_3d_status_from_log() {
    local log_file="$1"
    python3 - "$log_file" <<'PY'
import pathlib, re, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
frame_pat = re.compile(
    r"\[VK_FRAME_DIAG\]\s+f=(\d+)"
    r"|\[RP6_TELEM\]\s+frame=(\d+)"
    r"|\[VK_DISP_TIMING\]\s+f=(\d+)"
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
telem_3d = len(re.findall(r"\[RP6_TELEM\]\s+frame=[1-9]\d*\s+fps=[1-9]", txt))
print(f"{mx} {bb3d} {telem_3d}")
PY
}

verify_sentinel_in_sym() {
    local sym_so="$1"
    local want_slots="$2"
    local hit=""
    hit="$("$NDK_TOOLCHAIN_BIN/llvm-nm" "$sym_so" 2>/dev/null | grep -E "gta4_abi_ic_slots_${want_slots}$" || true)"
    if [[ -z "$hit" ]]; then
        echo "[ERR] Expected ABI sentinel gta4_abi_ic_slots_${want_slots} not found in $sym_so" >&2
        exit 1
    fi
}

# ============================================================================
# STEP 1 (ME.4.1): ic-ab
# ============================================================================
run_ic_variant() {
    local label="$1"
    local slots="$2"
    local apk_path="$3"
    local sym_path="$4"
    local save_local="$5"
    local cooldown_out="$6"
    local log_out="$7"
    local sp_out="$8"
    local sp_bin_out="$9"

    echo ""
    echo "=== [ME.4.1] Running IC A/B arm: ${label} (slots=${slots}) ==="
    verify_sentinel_in_sym "$sym_path" "$slots"
    run_cooldown_gate "$cooldown_out"

    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$apk_path" --skip-launch

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$save_local" "$QA_STAGING_DIR/SGTA4102" >/dev/null

    force_stop_app
    stop_logcat_stream
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    : > "$log_out"
    "$ADB" logcat -v monotonic -s GTA4JNI:I GTA4Native:I GTA4Adreno:I GTA4Sched:I GTA4PhaseE:I AndroidRuntime:E DEBUG:F ActivityManager:W > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    echo "[ME.4.1:${label}] Launching IV (SGTA4102) in qa_sandbox (preset=1 Balanced, GTA4_MAX_RUN_SECS=180)..."
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es userdata_profile qa \
        --ei preset 1 \
        --es episode iv \
        --es load_save "$QA_STAGING_DIR/SGTA4102" \
        --es dxvk_env '"GTA4_MAX_RUN_SECS=180,GTA4_OPERATING_MODE=balanced"' >"$TMP_WORK/am_start_${label}.out" 2>&1

    local wait_s=0 max_f=0 bb3d=0 telem_3d=0
    while [[ "$wait_s" -lt 60 ]]; do
        sleep 2
        wait_s=$((wait_s + 2))
        read -r max_f bb3d telem_3d <<< "$(read_3d_status_from_log "$log_out")"
        if [[ "$max_f" -ge 120 && "$bb3d" -ge 1 && "$telem_3d" -ge 3 ]]; then
            echo "[ME.4.1:${label}] 3D gameplay active at t=${wait_s}s (f=${max_f} bb3d=${bb3d} telem3d=${telem_3d})."
            break
        fi
    done

    local pid_before
    pid_before="$(get_app_pid)"
    if [[ -z "$pid_before" || "$bb3d" -lt 1 ]]; then
        echo "[ERR] ${label} failed to enter 3D gameplay (pid=${pid_before:-none} f=${max_f} bb3d=${bb3d})." >&2
        exit 1
    fi

    # Settle 5s in steady 3D before starting the 60s PMU window
    sleep 5

    # Probe NDK simpleperf first, falling back to /system/bin/simpleperf on Android 16 SELinux
    # where /system/bin/simpleperf delegates cleanly through simpleperf_app_runner for profileable apps.
    local events="cpu-cycles,instructions,branch-misses,raw-l1d-cache,raw-l1d-cache-refill"
    local active_sp="/data/local/tmp/simpleperf"
    set +e
    "$ADB" shell "$active_sp stat --app $PKG_NAME -e $events --duration 1" >"$TMP_WORK/sp_probe_${label}.txt" 2>&1
    local probe_rc=$?
    set -e
    if [[ "$probe_rc" -ne 0 ]] || ! grep -q "cpu-cycles" "$TMP_WORK/sp_probe_${label}.txt"; then
        active_sp="/system/bin/simpleperf"
        set +e
        "$ADB" shell "$active_sp stat --app $PKG_NAME -e $events --duration 1" >"$TMP_WORK/sp_probe_sys_${label}.txt" 2>&1
        local sys_rc=$?
        set -e
        if [[ "$sys_rc" -ne 0 ]] || ! grep -q "cpu-cycles" "$TMP_WORK/sp_probe_sys_${label}.txt"; then
            # Fallback to L1-dcache-loads / L1-dcache-load-misses if raw-l1d names unavailable
            events="cpu-cycles,instructions,branch-misses,L1-dcache-loads,L1-dcache-load-misses"
        fi
    fi
    printf '%s|%s\n' "$active_sp" "$events" > "$sp_bin_out"
    echo "[ME.4.1:${label}] Profiling 60s with $active_sp -e $events (pid=$pid_before)..."

    local t0_marker="PHASEE_IC_AB_WINDOW_START_${label}"
    local t1_marker="PHASEE_IC_AB_WINDOW_END_${label}"
    "$ADB" shell log -t GTA4PhaseE "$t0_marker" >/dev/null 2>&1 || true

    "$ADB" shell "$active_sp stat --app $PKG_NAME -e $events --duration 60" > "$sp_out" 2>&1

    "$ADB" shell log -t GTA4PhaseE "$t1_marker" >/dev/null 2>&1 || true
    sleep 1.5

    local pid_after
    pid_after="$(get_app_pid)"
    echo "[ME.4.1:${label}] 60s PMU window complete (pid_before=${pid_before} pid_after=${pid_after:-none})."
    printf '%s|%s\n' "$pid_before" "${pid_after:-}" > "$TMP_WORK/pids_${label}.txt"

    force_stop_app
    sleep 1
    stop_logcat_stream
}

run_step_ic_ab() {
    echo "=== [ME.4.1] Stage-1 IC 256K (16384) vs 128K (8192) A/B PMU Adjudication ==="
    check_device_connected

    for req in "$APK_IC256K" "$APK_IC128K" "$SYM_IC256K" "$SYM_IC128K"; do
        if [[ ! -f "$req" ]]; then
            echo "[ERR] Missing Stage-1 artifact: $req (run build_phaseE_stage1.sh first)." >&2
            exit 1
        fi
    done

    local ndk_sp="$ANDROID_NDK_HOME/simpleperf/bin/android/arm64/simpleperf"
    if [[ ! -f "$ndk_sp" ]]; then
        echo "[ERR] Missing NDK simpleperf binary: $ndk_sp" >&2
        exit 1
    fi

    echo "[ME.4.1] Pushing NDK simpleperf -> /data/local/tmp/simpleperf and probing events..."
    "$ADB" push "$ndk_sp" /data/local/tmp/simpleperf >/dev/null
    "$ADB" shell "chmod 755 /data/local/tmp/simpleperf"
    "$ADB" shell "/data/local/tmp/simpleperf list hw cache raw" > "$TMP_WORK/ndk_sp_list.txt" 2>&1 || true
    "$ADB" shell "/system/bin/simpleperf list hw cache raw" > "$TMP_WORK/sys_sp_list.txt" 2>&1 || true

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    local extract_dir="$TMP_WORK/extracted_saves"
    local iv_archive="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
    extract_save_bsdtar "$iv_archive" "Backup/SGTA4102" "$extract_dir"
    local iv_save="$extract_dir/Backup/SGTA4102"

    run_ic_variant "ic256k" "16384" "$APK_IC256K" "$SYM_IC256K" "$iv_save" \
        "$TMP_WORK/cd_ic256k.json" "$TMP_WORK/log_ic256k.txt" "$TMP_WORK/sp_ic256k.txt" "$TMP_WORK/sp_meta_ic256k.txt"

    run_ic_variant "ic128k" "8192" "$APK_IC128K" "$SYM_IC128K" "$iv_save" \
        "$TMP_WORK/cd_ic128k.json" "$TMP_WORK/log_ic128k.txt" "$TMP_WORK/sp_ic128k.txt" "$TMP_WORK/sp_meta_ic128k.txt"

    force_stop_app
    sleep 1
    local final_pid
    final_pid="$(get_app_pid)"
    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - \
        "$TMP_WORK/cd_ic256k.json" "$TMP_WORK/cd_ic128k.json" \
        "$TMP_WORK/log_ic256k.txt" "$TMP_WORK/log_ic128k.txt" \
        "$TMP_WORK/sp_ic256k.txt" "$TMP_WORK/sp_ic128k.txt" \
        "$TMP_WORK/sp_meta_ic256k.txt" "$TMP_WORK/sp_meta_ic128k.txt" \
        "$TMP_WORK/pids_ic256k.txt" "$TMP_WORK/pids_ic128k.txt" \
        "$vault_before" "$vault_after" "${final_pid:-}" \
        "$IC_DECISION_JSON" "$OUT_JSON" <<'PY'
import json, pathlib, re, statistics, sys, time

(
    cd256_p, cd128_p,
    log256_p, log128_p,
    sp256_p, sp128_p,
    meta256_p, meta128_p,
    pids256_p, pids128_p,
    vault_pre_p, vault_post_p, final_pid,
    decision_out_p, e41_out_p,
) = sys.argv[1:16]

def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out

player_untouched = (parse_vault(vault_pre_p) == parse_vault(vault_post_p))

def parse_simpleperf_stat(p):
    txt = pathlib.Path(p).read_text(encoding="utf-8", errors="replace")
    counters = {}
    for m in re.finditer(r"^\s*([0-9,]+)\s+([A-Za-z0-9_-]+)\s+#", txt, re.MULTILINE):
        val = int(m.group(1).replace(",", ""))
        ev = m.group(2)
        counters[ev] = val
    dur_m = re.search(r"Total test time:\s*([0-9.]+)\s*seconds", txt)
    dur_s = float(dur_m.group(1)) if dur_m else 0.0
    cycles = counters.get("cpu-cycles", 0)
    insns = counters.get("instructions", 0)
    br_miss = counters.get("branch-misses", 0)
    l1d_acc = counters.get("raw-l1d-cache", counters.get("L1-dcache-loads", 0))
    l1d_ref = counters.get("raw-l1d-cache-refill", counters.get("L1-dcache-load-misses", 0))
    ipc = (insns / cycles) if cycles > 0 else 0.0
    l1d_refill_rate = (l1d_ref / l1d_acc) if l1d_acc > 0 else 0.0
    l1d_refill_mpki = (1000.0 * l1d_ref / insns) if insns > 0 else 0.0
    branch_mpki = (1000.0 * br_miss / insns) if insns > 0 else 0.0
    return {
        "duration_s": round(dur_s, 3),
        "raw_counters": counters,
        "cpu_cycles": cycles,
        "instructions": insns,
        "branch_misses": br_miss,
        "l1d_cache": l1d_acc,
        "l1d_cache_refill": l1d_ref,
        "ipc": round(ipc, 4),
        "l1d_refill_rate": round(l1d_refill_rate, 6),
        "l1d_refill_mpki": round(l1d_refill_mpki, 4),
        "branch_mpki": round(branch_mpki, 4),
    }

def parse_telem_window(log_p, label, pids_p):
    txt = pathlib.Path(log_p).read_text(encoding="utf-8", errors="replace")
    pid_before, pid_after = pathlib.Path(pids_p).read_text(encoding="utf-8").strip().split("|")
    start_tok = f"PHASEE_IC_AB_WINDOW_START_{label}"
    end_tok = f"PHASEE_IC_AB_WINDOW_END_{label}"
    i0 = txt.find(start_tok)
    i1 = txt.find(end_tok)
    win_txt = txt[i0:i1] if (i0 >= 0 and i1 > i0) else txt

    telem_pat = re.compile(
        r"\[RP6_TELEM\]\s+frame=(\d+)\s+fps=([0-9.]+)\s+p99_ms=([0-9.]+).*?"
        r"soc_c=([0-9.]+)\s+skin_c=([0-9.]+).*?render_cpu_ms=([0-9.]+)"
    )
    fps_vals, p99_vals, cpu_vals, soc_vals, skin_vals = [], [], [], [], []
    frames = []
    for m in telem_pat.finditer(win_txt):
        f = int(m.group(1))
        fps = float(m.group(2))
        p99 = float(m.group(3))
        soc = float(m.group(4))
        skin = float(m.group(5))
        rcpu = float(m.group(6))
        if f > 0 and fps > 1.0:
            frames.append(f)
            fps_vals.append(fps)
            p99_vals.append(p99)
            soc_vals.append(soc)
            skin_vals.append(skin)
            cpu_vals.append(rcpu)

    crash_hits = len(re.findall(
        r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp|Process com\.gta4recomp.*has died",
        txt,
    ))
    if not pid_before or not pid_after or pid_before != pid_after:
        crash_hits += 1
    anr_hits = len(re.findall(r"ANR in com\.gta4recomp", txt))

    def mean_or_zero(xs):
        return round(statistics.mean(xs), 3) if xs else 0.0

    def p95_or_zero(xs):
        if not xs:
            return 0.0
        s = sorted(xs)
        return round(s[min(len(s) - 1, int(0.95 * (len(s) - 1)))], 3)

    return {
        "pid_before": pid_before,
        "pid_after": pid_after,
        "window_telem_samples": len(fps_vals),
        "frame_start": frames[0] if frames else 0,
        "frame_end": frames[-1] if frames else 0,
        "fps_mean": mean_or_zero(fps_vals),
        "p99_ms_mean": mean_or_zero(p99_vals),
        "p99_ms_p95": p95_or_zero(p99_vals),
        "render_cpu_ms_mean": mean_or_zero(cpu_vals),
        "soc_c_max": round(max(soc_vals), 2) if soc_vals else 0.0,
        "skin_c_max": round(max(skin_vals), 2) if skin_vals else 0.0,
        "crash_count": crash_hits,
        "anr_count": anr_hits,
    }

cd256 = json.loads(pathlib.Path(cd256_p).read_text(encoding="utf-8"))
cd128 = json.loads(pathlib.Path(cd128_p).read_text(encoding="utf-8"))
sp256 = parse_simpleperf_stat(sp256_p)
sp128 = parse_simpleperf_stat(sp128_p)
tel256 = parse_telem_window(log256_p, "ic256k", pids256_p)
tel128 = parse_telem_window(log128_p, "ic128k", pids128_p)
meta256 = pathlib.Path(meta256_p).read_text(encoding="utf-8").strip().split("|")
meta128 = pathlib.Path(meta128_p).read_text(encoding="utf-8").strip().split("|")

# Adjudication rule (D-E1):
# 8192 (128K) wins ONLY IF it improves PMU efficiency (lower L1D refill MPKI OR higher IPC
# with non-worse L1D refill rate) AND incurs zero P99 / FPS regression vs 16384 (256K).
pmu_128_better = (
    (sp128["l1d_refill_mpki"] < sp256["l1d_refill_mpki"] and sp128["ipc"] >= sp256["ipc"] * 0.995)
    or (sp128["ipc"] > sp256["ipc"] * 1.005 and sp128["l1d_refill_rate"] <= sp256["l1d_refill_rate"] * 1.01)
)
p99_no_regression = (
    tel128["p99_ms_mean"] <= tel256["p99_ms_mean"] + 0.35
    and tel128["p99_ms_p95"] <= tel256["p99_ms_p95"] + 0.50
    and tel128["fps_mean"] >= tel256["fps_mean"] - 0.50
)

if pmu_128_better and p99_no_regression and tel128["crash_count"] == 0:
    selected_ic_slots = 8192
    winner_tag = "ic128k"
    decision_reason = (
        f"8192 (128K) improved PMU (l1d_refill_mpki {sp256['l1d_refill_mpki']}->{sp128['l1d_refill_mpki']}, "
        f"ipc {sp256['ipc']}->{sp128['ipc']}) with zero P99 regression "
        f"(p99_mean {tel256['p99_ms_mean']}->{tel128['p99_ms_mean']} ms)."
    )
else:
    selected_ic_slots = 16384
    winner_tag = "ic256k"
    decision_reason = (
        f"16384 (256K) retained: pmu_128_better={pmu_128_better}, p99_no_regression={p99_no_regression} "
        f"(l1d_refill_mpki 256k={sp256['l1d_refill_mpki']} vs 128k={sp128['l1d_refill_mpki']}, "
        f"ipc 256k={sp256['ipc']} vs 128k={sp128['ipc']}, "
        f"p99_mean 256k={tel256['p99_ms_mean']} vs 128k={tel128['p99_ms_mean']} ms)."
    )

gates = []
cd_ok = bool(cd256.get("pass")) and bool(cd128.get("pass"))
if cd_ok:
    gates.append("cd")

st60_ok = (
    sp256["duration_s"] >= 58.0
    and sp128["duration_s"] >= 58.0
    and tel256["window_telem_samples"] >= 40
    and tel128["window_telem_samples"] >= 40
    and tel256["crash_count"] == 0
    and tel128["crash_count"] == 0
    and tel256["anr_count"] == 0
    and tel128["anr_count"] == 0
)
if st60_ok:
    gates.append("st60")

pmu_ok = (
    sp256["cpu_cycles"] > 0 and sp256["instructions"] > 0 and sp256["l1d_cache"] > 0 and sp256["l1d_cache_refill"] > 0
    and sp128["cpu_cycles"] > 0 and sp128["instructions"] > 0 and sp128["l1d_cache"] > 0 and sp128["l1d_cache_refill"] > 0
    and sp256["branch_misses"] > 0 and sp128["branch_misses"] > 0
)
if pmu_ok:
    gates.append("pmu")

bs_ok = (
    selected_ic_slots in (8192, 16384)
    and tel256["fps_mean"] > 10.0
    and tel128["fps_mean"] > 10.0
    and tel256["p99_ms_mean"] > 0.0
    and tel128["p99_ms_mean"] > 0.0
)
if bs_ok:
    gates.append("bs")

sf_ok = player_untouched and (final_pid == "")
if sf_ok:
    gates.append("sf")

required_gates = ["cd", "st60", "pmu", "bs", "sf"]
overall_pass = all(g in gates for g in required_gates)

ts_iso = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())

decision_doc = {
    "schema_version": "2.1.0",
    "milestone": "ME.4.1",
    "generated_utc": ts_iso,
    "device_model": "TB323FU",
    "selected_ic_slots": selected_ic_slots,
    "winner_tag": winner_tag,
    "decision_reason": decision_reason,
    "pmu_128_better": pmu_128_better,
    "p99_no_regression": p99_no_regression,
    "ic256k": {
        "ic_slots": 16384,
        "simpleperf_bin": meta256[0],
        "events": meta256[1] if len(meta256) > 1 else "",
        "pmu": sp256,
        "telemetry": tel256,
    },
    "ic128k": {
        "ic_slots": 8192,
        "simpleperf_bin": meta128[0],
        "events": meta128[1] if len(meta128) > 1 else "",
        "pmu": sp128,
        "telemetry": tel128,
    },
}

e41_doc = {
    "schema_version": "2.1.0",
    "milestone": "ME.4.1",
    "step": "ic-ab",
    "generated_utc": ts_iso,
    "pass": overall_pass,
    "gates": gates,
    "selected_ic_slots": selected_ic_slots,
    "winner_tag": winner_tag,
    "decision_reason": decision_reason,
    "decision_file": "docs/phases/evidence/phaseE/ic_ab_decision.json",
    "player_untouched": player_untouched,
    "app_force_stopped": (final_pid == ""),
    "cooldown_ic256k": cd256,
    "cooldown_ic128k": cd128,
    "ic256k": decision_doc["ic256k"],
    "ic128k": decision_doc["ic128k"],
}

dec_p = pathlib.Path(decision_out_p)
dec_p.parent.mkdir(parents=True, exist_ok=True)
dec_p.write_text(json.dumps(decision_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

e41_p = pathlib.Path(e41_out_p)
e41_p.parent.mkdir(parents=True, exist_ok=True)
e41_p.write_text(json.dumps(e41_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

print(
    f"[ME.4.1] pass={overall_pass} gates={gates} selected_ic_slots={selected_ic_slots} "
    f"256k(ipc={sp256['ipc']},l1d_mpki={sp256['l1d_refill_mpki']},p99={tel256['p99_ms_mean']}ms) "
    f"128k(ipc={sp128['ipc']},l1d_mpki={sp128['l1d_refill_mpki']},p99={tel128['p99_ms_mean']}ms)"
)
if not overall_pass:
    sys.exit(1)
PY
}

# ============================================================================
# STEP 2 (ME.4.2): harvest-pgo
# ============================================================================
run_pgo_episode() {
    local ep="$1"
    local save_name="$2"
    local save_local="$3"
    local max_run_secs="$4"
    local min_3d_secs="$5"
    local scene_tag="$6"
    local cooldown_out="$7"
    local log_out="$8"
    local profraw_local="$9"

    echo ""
    echo "=== [ME.4.2] Harvesting PGO: episode=${ep} save=${save_name} max_run_secs=${max_run_secs} min_3d_s=${min_3d_secs} ==="
    run_cooldown_gate "$cooldown_out"

    local dev_pgo_primary="/sdcard/Android/data/${PKG_NAME}/files/pgo/gta4_y700_${scene_tag}.profraw"
    local dev_pgo_fallback="${DEVICE_GAME_DIR}/pgo/gta4_y700_${scene_tag}.profraw"

    "$ADB" shell "rm -rf '$QA_STAGING_DIR' '$QA_SANDBOX_DIR'/SGTA4* '$dev_pgo_primary' '${dev_pgo_primary}.tmp' '$dev_pgo_fallback' '${dev_pgo_fallback}.tmp' && mkdir -p '$QA_STAGING_DIR'" >/dev/null
    "$ADB" push "$save_local" "$QA_STAGING_DIR/$save_name" >/dev/null

    force_stop_app
    stop_logcat_stream
    wake_device
    "$ADB" logcat -c >/dev/null 2>&1 || true

    : > "$log_out"
    "$ADB" logcat -v monotonic -s GTA4JNI:I GTA4Native:I GTA4Adreno:I GTA4Sched:I GTA4PhaseE:I AndroidRuntime:E DEBUG:F ActivityManager:W > "$log_out" 2>/dev/null &
    ACTIVE_LOGCAT_PID=$!

    echo "[ME.4.2:${ep}] Launching pgo-gen APK (userdata_profile=qa, GTA4_MAX_RUN_SECS=${max_run_secs}, tag=${scene_tag})..."
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es userdata_profile qa \
        --ei preset 1 \
        --es episode "$ep" \
        --es load_save "$QA_STAGING_DIR/$save_name" \
        --es dxvk_env "\"GTA4_MAX_RUN_SECS=${max_run_secs},GTA4_PGO_SCENE_TAG=${scene_tag}\"" >"$TMP_WORK/am_start_${ep}.out" 2>&1

    # Wait for clean watchdog exit (up to max_run_secs + 45s)
    local waited=0
    local hard_cap=$((max_run_secs + 45))
    local initial_pid=""
    while [[ "$waited" -lt "$hard_cap" ]]; do
        sleep 3
        waited=$((waited + 3))
        local cur_pid
        cur_pid="$(get_app_pid)"
        if [[ -z "$initial_pid" && -n "$cur_pid" ]]; then
            initial_pid="$cur_pid"
        fi
        if [[ -n "$initial_pid" && -z "$cur_pid" ]]; then
            echo "[ME.4.2:${ep}] Process exited cleanly at t=${waited}s."
            break
        fi
        if grep -q "Reached max_run_secs=" "$log_out" 2>/dev/null; then
            sleep 2
            echo "[ME.4.2:${ep}] Watchdog auto-exit observed at t=${waited}s."
            break
        fi
        if [[ $((waited % 30)) -eq 0 ]]; then
            local max_f bb3d telem_3d
            read -r max_f bb3d telem_3d <<< "$(read_3d_status_from_log "$log_out")"
            echo "[ME.4.2:${ep}] t=${waited}/${max_run_secs}s pid=${cur_pid:-none} f=${max_f} bb3d=${bb3d}"
        fi
    done

    force_stop_app
    sleep 1.5
    stop_logcat_stream

    # Pull .profraw from primary or fallback device path
    mkdir -p "$(dirname "$profraw_local")"
    rm -f "$profraw_local"
    local pulled_from=""
    if "$ADB" shell "[ -s '$dev_pgo_primary' ]" >/dev/null 2>&1; then
        "$ADB" pull "$dev_pgo_primary" "$profraw_local" >/dev/null
        pulled_from="$dev_pgo_primary"
    elif "$ADB" shell "[ -s '$dev_pgo_fallback' ]" >/dev/null 2>&1; then
        "$ADB" pull "$dev_pgo_fallback" "$profraw_local" >/dev/null
        pulled_from="$dev_pgo_fallback"
    else
        echo "[ERR] Missing .profraw on device for ${ep} (${dev_pgo_primary} / ${dev_pgo_fallback})." >&2
        exit 1
    fi
    local fsz
    fsz="$(stat -f '%z' "$profraw_local")"
    echo "[ME.4.2:${ep}] Pulled $pulled_from -> $profraw_local (${fsz} bytes)."
}

run_step_harvest_pgo() {
    echo "=== [ME.4.2] Trilogy 3-Episode PGO .profraw Harvest & Merge ==="
    check_device_connected

    if [[ ! -f "$APK_PGOGEN" ]]; then
        echo "[ERR] Missing pgo-gen APK: $APK_PGOGEN (run build_phaseE_stage1.sh first)." >&2
        exit 1
    fi

    local vault_before="$TMP_WORK/vault_before.tsv"
    local vault_after="$TMP_WORK/vault_after.tsv"
    snapshot_player_vault_to_file "$vault_before"

    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$APK_PGOGEN" --skip-launch

    local extract_dir="$TMP_WORK/extracted_saves"
    local iv_archive="$SAVE_CORPUS_DIR/GTA4全任务100%存档.7z"
    local tlad_archive="$SAVE_CORPUS_DIR/GTA4失落与诅咒100%全任务存档.7z"
    local tbogt_archive="$SAVE_CORPUS_DIR/GTA4夜生活之曲全金牌全任务100%存档 .7z"

    extract_save_bsdtar "$iv_archive" "Backup/SGTA4102" "$extract_dir"
    extract_save_bsdtar "$tlad_archive" "TLAD-Backup/SGTA424" "$extract_dir"
    extract_save_bsdtar "$tbogt_archive" "TBoGT-Backup/SGTA428" "$extract_dir"

    mkdir -p "$PGO_OUT_DIR"
    local pgo_iv="$PGO_OUT_DIR/gta4_y700_iv_sgta4102.profraw"
    local pgo_tlad="$PGO_OUT_DIR/gta4_y700_tlad_sgta424.profraw"
    local pgo_tbogt="$PGO_OUT_DIR/gta4_y700_tbogt_sgta428.profraw"

    run_pgo_episode "iv" "SGTA4102" "$extract_dir/Backup/SGTA4102" 180 120 "iv_sgta4102" \
        "$TMP_WORK/cd_iv.json" "$TMP_WORK/log_iv.txt" "$pgo_iv"

    run_pgo_episode "tlad" "SGTA424" "$extract_dir/TLAD-Backup/SGTA424" 150 90 "tlad_sgta424" \
        "$TMP_WORK/cd_tlad.json" "$TMP_WORK/log_tlad.txt" "$pgo_tlad"

    run_pgo_episode "tbogt" "SGTA428" "$extract_dir/TBoGT-Backup/SGTA428" 150 90 "tbogt_sgta428" \
        "$TMP_WORK/cd_tbogt.json" "$TMP_WORK/log_tbogt.txt" "$pgo_tbogt"

    echo "[ME.4.2] Merging 3 .profraw files -> $PGO_MERGED_PATH via NDK llvm-profdata..."
    local llvm_profdata="$NDK_TOOLCHAIN_BIN/llvm-profdata"
    rm -f "$PGO_MERGED_PATH"
    "$llvm_profdata" merge -output="$PGO_MERGED_PATH" "$pgo_iv" "$pgo_tlad" "$pgo_tbogt"
    "$llvm_profdata" show --topn=15 "$PGO_MERGED_PATH" > "$TMP_WORK/profdata_show.txt"

    force_stop_app
    sleep 1
    local final_pid
    final_pid="$(get_app_pid)"
    snapshot_player_vault_to_file "$vault_after"
    ensure_out_dir

    python3 - \
        "$TMP_WORK/cd_iv.json" "$TMP_WORK/cd_tlad.json" "$TMP_WORK/cd_tbogt.json" \
        "$TMP_WORK/log_iv.txt" "$TMP_WORK/log_tlad.txt" "$TMP_WORK/log_tbogt.txt" \
        "$pgo_iv" "$pgo_tlad" "$pgo_tbogt" "$PGO_MERGED_PATH" "$TMP_WORK/profdata_show.txt" \
        "$vault_before" "$vault_after" "${final_pid:-}" "$OUT_JSON" <<'PY'
import hashlib, json, pathlib, re, sys, time

(
    cd_iv_p, cd_tlad_p, cd_tbogt_p,
    log_iv_p, log_tlad_p, log_tbogt_p,
    raw_iv_p, raw_tlad_p, raw_tbogt_p, merged_p, show_p,
    vault_pre_p, vault_post_p, final_pid, out_json_p,
) = sys.argv[1:16]

def parse_vault(p):
    out = {}
    for ln in pathlib.Path(p).read_text(encoding="utf-8").splitlines():
        parts = ln.split("\t")
        if len(parts) == 3:
            out[parts[0]] = (int(parts[1]), parts[2])
    return out

player_untouched = (parse_vault(vault_pre_p) == parse_vault(vault_post_p))

def sha256_file(p):
    return hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()

def audit_episode(ep, save, max_s, min_3d_s, cd_p, log_p, raw_p):
    cd = json.loads(pathlib.Path(cd_p).read_text(encoding="utf-8"))
    txt = pathlib.Path(log_p).read_text(encoding="utf-8", errors="replace")
    reset_pat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[PGO\]\s+Reset counters", re.MULTILINE)
    flush_rc0_pat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[PGO\]\s+Flushed\s+\S+\s+\(rc=0,\s+reason=([^)]+)\)", re.MULTILINE)
    flush_fail_pat = re.compile(r"\[PGO\]\s+Flushed\s+\S+\s+\(rc=([^0][^,]*),")
    wdg_pat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+\w\s+.*?\[THERM_GUARD\]\s+Reached max_run_secs=(\d+)", re.MULTILINE)

    reset_m = reset_pat.search(txt)
    flushes = list(flush_rc0_pat.finditer(txt))
    flush_fails = len(flush_fail_pat.findall(txt))
    wdg_m = wdg_pat.search(txt)

    t_reset = float(reset_m.group(1)) if reset_m else None
    t_last_flush = float(flushes[-1].group(1)) if flushes else None
    t_wdg = float(wdg_m.group(1)) if wdg_m else None
    t_end = max([t for t in (t_last_flush, t_wdg) if t is not None], default=None)
    active_3d_s = round(t_end - t_reset, 2) if (t_reset is not None and t_end is not None and t_end >= t_reset) else 0.0

    crash_hits = len(re.findall(
        r"Fatal signal \d+.*com\.gta4recomp|FATAL EXCEPTION.*com\.gta4recomp",
        txt,
    ))
    anr_hits = len(re.findall(r"ANR in com\.gta4recomp", txt))
    raw_path = pathlib.Path(raw_p)
    raw_bytes = raw_path.stat().st_size if raw_path.is_file() else 0

    return {
        "episode": ep,
        "save": save,
        "max_run_secs": max_s,
        "min_3d_secs": min_3d_s,
        "cooldown_pass": bool(cd.get("pass")),
        "cooldown": cd,
        "pgo_reset_seen": reset_m is not None,
        "pgo_flush_rc0_count": len(flushes),
        "pgo_flush_nonzero_count": flush_fails,
        "pgo_flush_reasons": [m.group(2) for m in flushes[-5:]],
        "watchdog_exit_seen": wdg_m is not None,
        "active_3d_s": active_3d_s,
        "meets_min_3d_s": active_3d_s >= float(min_3d_s),
        "profraw_bytes": raw_bytes,
        "profraw_sha256": sha256_file(raw_path) if raw_bytes > 0 else "",
        "crash_count": crash_hits,
        "anr_count": anr_hits,
    }

eps = [
    audit_episode("iv", "IV/SGTA4102", 180, 120, cd_iv_p, log_iv_p, raw_iv_p),
    audit_episode("tlad", "TLAD/SGTA424", 150, 90, cd_tlad_p, log_tlad_p, raw_tlad_p),
    audit_episode("tbogt", "TBoGT/SGTA428", 150, 90, cd_tbogt_p, log_tbogt_p, raw_tbogt_p),
]

show_txt = pathlib.Path(show_p).read_text(encoding="utf-8", errors="replace")
total_fn_m = re.search(r"Total functions:\s*(\d+)", show_txt)
max_fn_m = re.search(r"Maximum function count:\s*(\d+)", show_txt)
max_int_m = re.search(r"Maximum internal block count:\s*(\d+)", show_txt)
total_fns = int(total_fn_m.group(1)) if total_fn_m else 0
max_fn_cnt = int(max_fn_m.group(1)) if max_fn_m else 0
max_int_cnt = int(max_int_m.group(1)) if max_int_m else 0

merged_path = pathlib.Path(merged_p)
merged_bytes = merged_path.stat().st_size if merged_path.is_file() else 0
merged_sha = sha256_file(merged_path) if merged_bytes > 0 else ""

total_3d_s = round(sum(e["active_3d_s"] for e in eps), 2)
total_crashes = sum(e["crash_count"] for e in eps)
total_anrs = sum(e["anr_count"] for e in eps)

gates = []
if all(e["cooldown_pass"] for e in eps):
    gates.append("cd")
if all(e["profraw_bytes"] > 0 and e["pgo_reset_seen"] for e in eps):
    gates.append("sv3")
if all(e["meets_min_3d_s"] for e in eps) and total_3d_s >= 300.0:
    gates.append("300s")
if all(e["pgo_flush_rc0_count"] >= 1 and e["pgo_flush_nonzero_count"] == 0 for e in eps) and total_crashes == 0 and total_anrs == 0:
    gates.append("rc0")
if merged_bytes > 0 and total_fns > 1000 and (max_fn_cnt > 0 or max_int_cnt > 0):
    gates.append("mrg")
if player_untouched and (final_pid == ""):
    gates.append("sf")

required_gates = ["cd", "sv3", "300s", "rc0", "mrg", "sf"]
overall_pass = all(g in gates for g in required_gates)

report = {
    "schema_version": "2.1.0",
    "milestone": "ME.4.2",
    "step": "harvest-pgo",
    "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "pass": overall_pass,
    "gates": gates,
    "total_3d_s": total_3d_s,
    "crash_count": total_crashes,
    "anr_count": total_anrs,
    "player_untouched": player_untouched,
    "app_force_stopped": (final_pid == ""),
    "merged_profdata": {
        "path": "build/pgo/gta4_y700_full.profdata",
        "bytes": merged_bytes,
        "sha256": merged_sha,
        "total_functions": total_fns,
        "max_function_count": max_fn_cnt,
        "max_internal_block_count": max_int_cnt,
    },
    "episodes": eps,
}

out_p = pathlib.Path(out_json_p)
out_p.parent.mkdir(parents=True, exist_ok=True)
out_p.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

print(
    f"[ME.4.2] pass={overall_pass} gates={gates} total_3d_s={total_3d_s} "
    f"merged_bytes={merged_bytes} total_fns={total_fns} max_fn={max_fn_cnt} max_blk={max_int_cnt}"
)
if not overall_pass:
    sys.exit(1)
PY
}

if [[ "$STEP" == "ic-ab" ]]; then
    run_step_ic_ab
else
    run_step_harvest_pgo
fi
