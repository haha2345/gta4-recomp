#!/usr/bin/env bash
# tools/android/run_y700_phaseB_verify.sh
#
# Pure macOS (/bin/bash 3.2 + BSD userland) real-device verification harness
# for GTA IV Recomp Phase B Wave 4 (MB.6.1 -> MB.6.2 -> MB.6.3) on
# Lenovo Legion Y700 Gen 5 (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Usage:
#   bash tools/android/run_y700_phaseB_verify.sh \
#     --step <tso-litmus|blackbox-inject|playable-smoke> \
#     [--baseline-json <path>] \
#     --json <out.json>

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
TELEMETRY_DIR="$VAULT_ROOT/telemetry"
APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
SYM_SO="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp.so"
SAVE_CORPUS_DIR="${GTA4_SAVE_CORPUS_DIR:-$REPO_ROOT/..}"

STEP=""
BASELINE_JSON=""
OUT_JSON=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --step)          STEP="$2"; shift 2 ;;
        --baseline-json) BASELINE_JSON="$2"; shift 2 ;;
        --json)          OUT_JSON="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 --step <tso-litmus|blackbox-inject|playable-smoke> [--baseline-json <path>] --json <out.json>"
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
    tso-litmus|blackbox-inject|playable-smoke) ;;
    *)
        echo "[ERR] Invalid --step '$STEP' (expected tso-litmus|blackbox-inject|playable-smoke)." >&2
        exit 2
        ;;
esac

if [[ "$STEP" == "playable-smoke" && -z "$BASELINE_JSON" ]]; then
    echo "[ERR] --baseline-json is required for --step playable-smoke." >&2
    exit 2
fi

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_phaseB_${STEP}.XXXXXX")"

cleanup() {
    "$ADB" shell am force-stop "$PKG_NAME" >/dev/null 2>&1 || true
    "$ADB" shell svc power stayon false >/dev/null 2>&1 || true
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT

ensure_out_dir() {
    local out_dir
    out_dir="$(dirname "$OUT_JSON")"
    mkdir -p "$out_dir"
}

wake_device() {
    "$ADB" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
    "$ADB" shell wm dismiss-keyguard >/dev/null 2>&1 || true
    "$ADB" shell svc power stayon usb >/dev/null 2>&1 || true
}

force_stop_app() {
    "$ADB" shell am force-stop "$PKG_NAME" >/dev/null 2>&1 || true
}

is_app_running() {
    local pid_out
    pid_out="$("$ADB" shell pidof "$PKG_NAME" 2>/dev/null | tr -d '\r' || true)"
    [[ -n "$pid_out" ]]
}

check_device_connected() {
    local state
    state="$("$ADB" get-state 2>/dev/null | tr -d '\r' || true)"
    if [[ "$state" != "device" ]]; then
        echo "[ERR] No ADB device in 'device' state (got '$state')." >&2
        exit 1
    fi
}

# Snapshot player vault directory (file list + sizes + SHA-256) strictly read-only.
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

read_elf_build_id() {
    "$NDK_TOOLCHAIN_BIN/llvm-readelf" -n "$SYM_SO" 2>/dev/null \
        | awk '/Build ID:/ {print tolower($3); exit}'
}

run_step_tso_litmus() {
    echo "=== [MB.6.1] TSO Litmus + APK v3 Deploy + Strict TSO Boot ==="
    check_device_connected

    local vault_txt="$TMP_WORK/vault_baseline.tsv"
    echo "[MB.6.1] Snapshotting player vault baseline (read-only)..."
    snapshot_player_vault_to_file "$vault_txt"
    echo "[MB.6.1] Player vault files: $(wc -l < "$vault_txt" | tr -d ' ')"

    echo "[MB.6.1] Deploying APK via tools/android/deploy_y700.sh --skip-launch..."
    if [[ ! -f "$APK_PATH" ]]; then
        echo "[ERR] Missing APK: $APK_PATH" >&2
        exit 1
    fi
    bash "$REPO_ROOT/tools/android/deploy_y700.sh" --apk "$APK_PATH" --skip-launch

    local pkg_dump version_code version_name
    pkg_dump="$("$ADB" shell dumpsys package "$PKG_NAME" | tr -d '\r')"
    version_code="$(printf '%s\n' "$pkg_dump" | sed -n 's/.*versionCode=\([0-9][0-9]*\).*/\1/p' | head -n 1 || true)"
    version_name="$(printf '%s\n' "$pkg_dump" | sed -n 's/.*versionName=\([^[:space:]]*\).*/\1/p' | head -n 1 || true)"
    echo "[MB.6.1] Installed versionCode=${version_code:-unknown} versionName=${version_name:-unknown}"
    if [[ "$version_code" != "3" ]]; then
        echo "[ERR] Expected versionCode=3, got '${version_code:-missing}'." >&2
        exit 1
    fi

    local litmus_bin="/tmp/gta4_tso_litmus_arm64"
    local litmus_strict_bin="/tmp/gta4_tso_litmus_strict_arm64"
    local tso_stub_c="$TMP_WORK/tso_global_stub.c"
    printf 'int g_gta4_strict_tso = 0;\n' > "$tso_stub_c"

    echo "[MB.6.1] Cross-compiling tests/arm64_tso_litmus_test.c (runtime toggle + compile-time strict)..."
    "$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang" \
        -O3 \
        -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve \
        -mtune=cortex-x4 \
        -ffixed-x28 \
        -I"$REPO_ROOT/runtime" \
        -I"$REPO_ROOT/runtime/core" \
        -pthread \
        "$REPO_ROOT/tests/arm64_tso_litmus_test.c" \
        "$tso_stub_c" \
        -o "$litmus_bin"

    "$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang" \
        -O3 \
        -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve \
        -mtune=cortex-x4 \
        -ffixed-x28 \
        -DGTA4_STRICT_TSO=1 \
        -I"$REPO_ROOT/runtime" \
        -I"$REPO_ROOT/runtime/core" \
        -pthread \
        "$REPO_ROOT/tests/arm64_tso_litmus_test.c" \
        "$tso_stub_c" \
        -o "$litmus_strict_bin"

    echo "[MB.6.1] Auditing ARM64 ISA of $litmus_bin and $litmus_strict_bin..."
    local isa_out isa_strict_out
    isa_out="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$litmus_bin")"
    isa_strict_out="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$litmus_strict_bin")"
    echo "$isa_out"
    echo "$isa_strict_out"

    local dev_litmus="/data/local/tmp/gta4_tso_litmus"
    local dev_litmus_strict="/data/local/tmp/gta4_tso_litmus_strict"
    local dev_rcpc_json="/data/local/tmp/gta4_tso_litmus_rcpc.json"
    local dev_strict_json="/data/local/tmp/gta4_tso_litmus_strict.json"
    local host_rcpc_json="$TMP_WORK/litmus_rcpc.json"
    local host_strict_json="$TMP_WORK/litmus_strict.json"

    echo "[MB.6.1] Pushing & executing 8-thread Oryon litmus (default rcpc3 + GTA4_STRICT_TSO=1)..."
    "$ADB" push "$litmus_bin" "$dev_litmus" >/dev/null
    "$ADB" push "$litmus_strict_bin" "$dev_litmus_strict" >/dev/null
    "$ADB" shell chmod 755 "$dev_litmus" "$dev_litmus_strict"

    local rcpc_rc=0 strict_rc=0
    local rcpc_stdout="$TMP_WORK/litmus_rcpc.out"
    local strict_stdout="$TMP_WORK/litmus_strict.out"

    set +e
    "$ADB" shell "$dev_litmus --threads 8 --json $dev_rcpc_json" | tr -d '\r' | tee "$rcpc_stdout"
    rcpc_rc=${PIPESTATUS[0]}
    "$ADB" shell "GTA4_STRICT_TSO=1 $dev_litmus_strict --threads 8 --json $dev_strict_json" | tr -d '\r' | tee "$strict_stdout"
    strict_rc=${PIPESTATUS[0]}
    set -e

    "$ADB" pull "$dev_rcpc_json" "$host_rcpc_json" >/dev/null 2>&1 || true
    "$ADB" pull "$dev_strict_json" "$host_strict_json" >/dev/null 2>&1 || true
    "$ADB" shell rm -f "$dev_litmus" "$dev_litmus_strict" "$dev_rcpc_json" "$dev_strict_json" >/dev/null 2>&1 || true

    echo "[MB.6.1] Booting APK under GTA4_STRICT_TSO=1 (userdata_profile=qa, max 35s)..."
    force_stop_app
    wake_device
    "$ADB" logcat -c || true

    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez auto_launch true \
        --es userdata_profile qa \
        --es episode iv \
        --es dxvk_env '"GTA4_STRICT_TSO=1;GTA4_QA_AUTOPILOT=roman1;GTA4_MAX_RUN_SECS=35"' \
        >"$TMP_WORK/strict_am_start.out" 2>&1 || true

    local elapsed=0 max_wait=45 seen_pid=0
    local strict_log="$TMP_WORK/strict_tso_logcat.txt"
    while [[ "$elapsed" -lt "$max_wait" ]]; do
        sleep 3
        elapsed=$((elapsed + 3))
        if is_app_running; then
            seen_pid=1
        elif [[ "$seen_pid" -eq 1 && "$elapsed" -ge 15 ]]; then
            # App may have cleanly auto-exited via GTA4_MAX_RUN_SECS=35
            break
        fi
        if [[ "$elapsed" -ge 38 ]]; then
            break
        fi
    done

    "$ADB" logcat -d -v time > "$strict_log" 2>/dev/null || true
    force_stop_app

    ensure_out_dir
    python3 - "$vault_txt" "$version_code" "$version_name" "$isa_out" \
        "$rcpc_rc" "$strict_rc" "$host_rcpc_json" "$host_strict_json" \
        "$rcpc_stdout" "$strict_stdout" "$strict_log" "$seen_pid" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, re, sys

vault_tsv = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
version_code = int(sys.argv[2])
version_name = sys.argv[3]
isa_out = sys.argv[4].strip()
rcpc_rc = int(sys.argv[5])
strict_rc = int(sys.argv[6])
rcpc_json_p = pathlib.Path(sys.argv[7])
strict_json_p = pathlib.Path(sys.argv[8])
rcpc_stdout = pathlib.Path(sys.argv[9]).read_text(encoding="utf-8", errors="replace").strip()
strict_stdout = pathlib.Path(sys.argv[10]).read_text(encoding="utf-8", errors="replace").strip()
strict_log = pathlib.Path(sys.argv[11]).read_text(encoding="utf-8", errors="replace")
seen_pid = int(sys.argv[12]) == 1
out_json = pathlib.Path(sys.argv[13])

files = {}
for line in vault_tsv.splitlines():
    if not line.strip():
        continue
    parts = line.split("\t")
    if len(parts) == 3:
        rel, sz, digest = parts
        files[rel] = {"size_bytes": int(sz), "sha256": digest}

rcpc_data = json.loads(rcpc_json_p.read_text(encoding="utf-8")) if rcpc_json_p.is_file() else {}
strict_data = json.loads(strict_json_p.read_text(encoding="utf-8")) if strict_json_p.is_file() else {}

def no_pos_viol(d):
    if not d:
        return False
    keys = [
        "default_mp_violations",
        "default_lb_violations",
        "strict_mp_violations",
        "strict_lb_violations",
        "strict_sb_violations",
        "strict_sb_unaligned_violations",
        "strict_iriw_violations",
    ]
    return all(int(d.get(k, -1)) == 0 for k in keys)

all_litmus_passed = bool(
    rcpc_rc == 0
    and strict_rc == 0
    and rcpc_data.get("all_litmus_passed") is True
    and strict_data.get("all_litmus_passed") is True
    and no_pos_viol(rcpc_data)
    and no_pos_viol(strict_data)
    and int(rcpc_data.get("relaxed_sb_weak_observations", 0)) > 0
    and int(strict_data.get("relaxed_sb_weak_observations", 0)) > 0
)

crash_re = re.compile(
    r"(FATAL EXCEPTION|Fatal signal \d+|SIGILL|SIGSEGV|SIGBUS|SIGABRT|ANR in com\.gta4recomp)",
)
crash_hits = [ln for ln in strict_log.splitlines() if crash_re.search(ln) and (
    "gta4recomp" in ln or "GTA4" in ln or "Fatal signal" in ln or "SIGILL" in ln or "SIGSEGV" in ln or "SIGBUS" in ln
)]
# Avoid false positive if a line just logs config text without an actual signal crash
real_crash_hits = [
    ln for ln in crash_hits
    if ("FATAL EXCEPTION" in ln or "Fatal signal " in ln or "ANR in com.gta4recomp" in ln or "signal 4 (" in ln or "signal 11 (" in ln or "signal 6 (" in ln or "signal 7 (" in ln)
]
env_applied = "GTA4_STRICT_TSO=1" in strict_log
frame_pat = re.compile(
    r"\[VK_FRAME_DIAG\]\s+f=(\d+)"
    r"|\[VK_UI_DIAG\]\s+frame=(\d+)"
    r"|\[VK_CPU_TELEM\]\s+f=(\d+)"
    r"|\[VK_PSO_TELEM\]\s+frame_idx=(\d+)"
    r"|\[VK_DISP_TIMING\]\s+f=(\d+)"
    r"|Present\(\) frame #(\d+)"
)
max_strict_frame = 0
for m in frame_pat.finditer(strict_log):
    for g in m.groups():
        if g is not None:
            v = int(g)
            if v > max_strict_frame:
                max_strict_frame = v

strict_tso_mode_pass = bool(
    seen_pid
    and len(real_crash_hits) == 0
    and env_applied
    and max_strict_frame > 0
)

report = {
    "milestone": "MB.6.1",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": bool(all_litmus_passed and version_code == 3 and strict_tso_mode_pass),
    "all_litmus_passed": all_litmus_passed,
    "version_code": version_code,
    "version_name": version_name,
    "strict_tso_mode_pass": strict_tso_mode_pass,
    "litmus_isa_audit": isa_out,
    "litmus_rcpc_exit_code": rcpc_rc,
    "litmus_strict_exit_code": strict_rc,
    "litmus_rcpc_stdout": rcpc_stdout,
    "litmus_strict_stdout": strict_stdout,
    "litmus_rcpc_results": rcpc_data,
    "litmus_strict_results": strict_data,
    "apk_strict_tso_env_applied": env_applied,
    "apk_strict_tso_max_frame": max_strict_frame,
    "apk_strict_tso_crash_hits": real_crash_hits[:10],
    "player_vault_baseline": {
        "device_dir": "/sdcard/Download/GTAIV/_y700_userdata/saves",
        "file_count": len(files),
        "files": files,
    },
}
out_json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({
    "milestone": "MB.6.1",
    "pass": report["pass"],
    "all_litmus_passed": report["all_litmus_passed"],
    "version_code": report["version_code"],
    "strict_tso_mode_pass": report["strict_tso_mode_pass"],
    "apk_strict_tso_max_frame": report["apk_strict_tso_max_frame"],
    "vault_file_count": len(files),
}, indent=2))
sys.exit(0 if report["pass"] else 1)
PY
}

run_step_blackbox_inject() {
    echo "=== [MB.6.2] Flight Recorder Fault Injection & Symbolication ==="
    check_device_connected
    force_stop_app

    echo "[MB.6.2] Cleaning old hang_dump_*.json and jank_spike_*.jsonl in $TELEMETRY_DIR..."
    "$ADB" shell "mkdir -p '$TELEMETRY_DIR' && rm -f '$TELEMETRY_DIR'/hang_dump_*.json '$TELEMETRY_DIR'/jank_spike_*.jsonl" >/dev/null

    wake_device
    "$ADB" logcat -c || true

    echo "[MB.6.2] Launching with GTA4_QA_INJECT_JANK_MS=48;GTA4_QA_INJECT_HANG_MS=2500..."
    "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
        --ez auto_launch true \
        --es userdata_profile qa \
        --es episode iv \
        --es dxvk_env '"GTA4_QA_AUTOPILOT=roman1;GTA4_QA_INJECT_JANK_MS=48;GTA4_QA_INJECT_HANG_MS=2500;GTA4_MAX_RUN_SECS=60"' \
        >"$TMP_WORK/bb_am_start.out" 2>&1 || true

    local elapsed=0 max_wait=50 hang_dev="" jank_dev=""
    while [[ "$elapsed" -lt "$max_wait" ]]; do
        sleep 2
        elapsed=$((elapsed + 2))
        hang_dev="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json 2>/dev/null | head -n 1" | tr -d '\r' || true)"
        jank_dev="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/jank_spike_*.jsonl 2>/dev/null | head -n 1" | tr -d '\r' || true)"
        if [[ -n "$hang_dev" && -n "$jank_dev" ]]; then
            echo "[MB.6.2] Both blackbox artifacts detected at t=${elapsed}s."
            break
        fi
    done

    force_stop_app
    "$ADB" logcat -d -v time > "$TMP_WORK/bb_logcat.txt" 2>/dev/null || true

    local pull_dir="/tmp/gta4_mb62"
    rm -rf "$pull_dir"
    mkdir -p "$pull_dir"

    local hang_local="" jank_local=""
    if [[ -n "$hang_dev" ]]; then
        hang_local="$pull_dir/$(basename "$hang_dev")"
        "$ADB" pull "$hang_dev" "$hang_local" >/dev/null
    fi
    if [[ -n "$jank_dev" ]]; then
        jank_local="$pull_dir/$(basename "$jank_dev")"
        "$ADB" pull "$jank_dev" "$jank_local" >/dev/null
    fi

    local fr_report="$TMP_WORK/verify_fr_report.json"
    local fr_rc=0
    if [[ -n "$hang_local" && -n "$jank_local" ]]; then
        set +e
        python3 "$REPO_ROOT/tools/qa/verify_flight_recorder.py" \
            --hang-json "$hang_local" \
            --jank-jsonl "$jank_local" \
            --json "$fr_report"
        fr_rc=$?
        set -e
    else
        echo "[ERR] Missing blackbox artifact(s): hang='$hang_dev' jank='$jank_dev'" >&2
    fi

    local expected_build_id
    expected_build_id="$(read_elf_build_id)"

    # Delete injected dumps from device and verify 0 remain.
    echo "[MB.6.2] Cleaning injected dumps from device telemetry dir..."
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json '$TELEMETRY_DIR'/jank_spike_*.jsonl" >/dev/null
    local rem_count
    rem_count="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json '$TELEMETRY_DIR'/jank_spike_*.jsonl 2>/dev/null | wc -l" | tr -d '\r ' || true)"
    rem_count="${rem_count:-99}"

    ensure_out_dir
    python3 - "$hang_local" "$jank_local" "$fr_report" "$fr_rc" \
        "$expected_build_id" "$SYM_SO" "$NDK_TOOLCHAIN_BIN/llvm-addr2line" \
        "$rem_count" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, re, subprocess, sys

hang_path = sys.argv[1]
jank_path = sys.argv[2]
fr_report_p = pathlib.Path(sys.argv[3])
fr_rc = int(sys.argv[4])
expected_bid = sys.argv[5].strip().lower()
sym_so = sys.argv[6]
addr2line = sys.argv[7]
rem_count = int(sys.argv[8])
out_json = pathlib.Path(sys.argv[9])

fr_rep = json.loads(fr_report_p.read_text(encoding="utf-8")) if fr_report_p.is_file() else {}
hang_fields_ok = bool(fr_rep.get("hang_dump_schema_ok") is True)
jank_buckets_ok = bool(fr_rep.get("jank_spike_buckets_ok") is True)
injected_cleaned = (rem_count == 0)

hang_obj = {}
if hang_path and pathlib.Path(hang_path).is_file():
    hang_obj = json.loads(pathlib.Path(hang_path).read_text(encoding="utf-8"))

dump_bid = str(hang_obj.get("build_id", "")).strip().lower()
build_id_match = bool(expected_bid and dump_bid and dump_bid == expected_bid)

candidates = []
for th in hang_obj.get("threads_arm64_pc_lr_x28", []):
    if not isinstance(th, dict):
        continue
    name = th.get("name", "?")
    for field in ("pc_rel", "lr_rel"):
        val = str(th.get(field, "0x0"))
        try:
            int_val = int(val, 16)
        except ValueError:
            int_val = 0
        if int_val > 0:
            candidates.append((name, field, val))

symbolicated = []
addr2line_ok = False
src_loc_re = re.compile(r":\d+$")
for name, field, rel_hex in candidates:
    proc = subprocess.run(
        [addr2line, "-f", "-C", "-e", sym_so, rel_hex],
        capture_output=True,
        text=True,
    )
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    fn_name = lines[0] if len(lines) >= 1 else "??"
    src_loc = lines[1] if len(lines) >= 2 else "??:0"
    resolved = bool(
        proc.returncode == 0
        and fn_name != "??"
        and not src_loc.startswith("??:")
        and src_loc_re.search(src_loc)
    )
    entry = {
        "thread": name,
        "field": field,
        "rel_addr": rel_hex,
        "function": fn_name,
        "source": src_loc,
        "resolved": resolved,
    }
    symbolicated.append(entry)
    if resolved:
        addr2line_ok = True

jank_line_count = 0
if jank_path and pathlib.Path(jank_path).is_file():
    jank_line_count = sum(
        1 for ln in pathlib.Path(jank_path).read_text(encoding="utf-8").splitlines() if ln.strip()
    )

passed = bool(
    fr_rc == 0
    and hang_fields_ok
    and jank_buckets_ok
    and build_id_match
    and addr2line_ok
    and injected_cleaned
)

report = {
    "milestone": "MB.6.2",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": passed,
    "addr2line_symbolicated": addr2line_ok,
    "hang_dump_fields_ok": hang_fields_ok,
    "jank_spike_buckets_ok": jank_buckets_ok,
    "injected_dumps_cleaned": injected_cleaned,
    "build_id_match": build_id_match,
    "expected_build_id": expected_bid,
    "dump_build_id": dump_bid,
    "hang_dump_file": hang_path,
    "jank_spike_file": jank_path,
    "jank_spike_records": jank_line_count,
    "hang_watchdog_kind": hang_obj.get("watchdog_kind", ""),
    "hang_present_frame": hang_obj.get("present_frame", 0),
    "hang_stalled_duration_ms": hang_obj.get("stalled_duration_ms", 0),
    "remaining_device_dumps": rem_count,
    "symbolicated_samples": symbolicated[:12],
    "verify_flight_recorder_errors": fr_rep.get("errors", []),
}
out_json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({
    "milestone": "MB.6.2",
    "pass": report["pass"],
    "addr2line_symbolicated": report["addr2line_symbolicated"],
    "hang_dump_fields_ok": report["hang_dump_fields_ok"],
    "jank_spike_buckets_ok": report["jank_spike_buckets_ok"],
    "build_id_match": report["build_id_match"],
    "injected_dumps_cleaned": report["injected_dumps_cleaned"],
    "jank_spike_records": jank_line_count,
    "first_resolved": next((e for e in symbolicated if e["resolved"]), None),
}, indent=2))
sys.exit(0 if passed else 1)
PY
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

run_smoke_session() {
    local label="$1"
    local episode="$2"
    local load_save_dev="$3"
    local dxvk_env="$4"
    local clear_qa="$5"
    local log_out="$6"
    local summary_json="$7"

    echo "--- [MB.6.3/$label] episode=$episode load_save=${load_save_dev:-<none>} ---"
    force_stop_app
    "$ADB" shell "mkdir -p '$TELEMETRY_DIR' && rm -f '$TELEMETRY_DIR'/hang_dump_*.json" >/dev/null

    if [[ "$clear_qa" == "1" ]]; then
        echo "[MB.6.3/$label] Clearing $QA_SANDBOX_DIR completely (clean new game)..."
        "$ADB" shell "rm -rf '$QA_SANDBOX_DIR' && mkdir -p '$QA_SANDBOX_DIR'" >/dev/null
    fi

    wake_device
    "$ADB" logcat -c || true

    if [[ -n "$load_save_dev" ]]; then
        "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
            --ez auto_launch true \
            --es userdata_profile qa \
            --es episode "$episode" \
            --es load_save "$load_save_dev" \
            --es dxvk_env "\"$dxvk_env\"" \
            >"$TMP_WORK/${label}_am_start.out" 2>&1 || true
    else
        "$ADB" shell am start -W -n "$ACTIVITY_NAME" \
            --ez auto_launch true \
            --es userdata_profile qa \
            --es episode "$episode" \
            --es dxvk_env "\"$dxvk_env\"" \
            >"$TMP_WORK/${label}_am_start.out" 2>&1 || true
    fi

    local elapsed=0 max_wait=95 max_frame=0 seen_pid=0
    while [[ "$elapsed" -lt "$max_wait" ]]; do
        sleep 3
        elapsed=$((elapsed + 3))
        if is_app_running; then
            seen_pid=1
        fi
        "$ADB" logcat -d -v time > "$log_out" 2>/dev/null || true
        max_frame="$(python3 - "$log_out" <<'PY'
import pathlib, re, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
pat = re.compile(
    r"\[VK_FRAME_DIAG\]\s+f=(\d+)"
    r"|\[VK_UI_DIAG\]\s+frame=(\d+)"
    r"|\[VK_CPU_TELEM\]\s+f=(\d+)"
    r"|\[VK_PSO_TELEM\]\s+frame_idx=(\d+)"
    r"|\[VK_DISP_TIMING\]\s+f=(\d+)"
    r"|Present\(\) frame #(\d+)"
)
mx = 0
for m in pat.finditer(txt):
    for g in m.groups():
        if g is not None:
            v = int(g)
            if v > mx:
                mx = v
print(mx)
PY
)"
        echo "[MB.6.3/$label] t=${elapsed}s max_frame=${max_frame} running=$(if is_app_running; then echo 1; else echo 0; fi)"
        if [[ "$max_frame" -ge 120 ]]; then
            echo "[MB.6.3/$label] Reached >=120 frames (${max_frame})!"
            break
        fi
        if [[ "$seen_pid" -eq 1 && "$elapsed" -ge 12 ]] && ! is_app_running; then
            echo "[MB.6.3/$label] Process exited early at t=${elapsed}s."
            break
        fi
    done

    "$ADB" logcat -d -v time > "$log_out" 2>/dev/null || true
    force_stop_app

    local hang_count
    hang_count="$("$ADB" shell "ls -1 '$TELEMETRY_DIR'/hang_dump_*.json 2>/dev/null | wc -l" | tr -d '\r ' || true)"
    hang_count="${hang_count:-0}"
    "$ADB" shell "rm -f '$TELEMETRY_DIR'/hang_dump_*.json" >/dev/null 2>&1 || true

    python3 - "$label" "$episode" "$log_out" "$hang_count" "$max_frame" "$seen_pid" "$summary_json" <<'PY'
import json, pathlib, re, sys

label, episode = sys.argv[1], sys.argv[2]
log_txt = pathlib.Path(sys.argv[3]).read_text(encoding="utf-8", errors="replace")
hang_count = int(sys.argv[4])
max_frame = int(sys.argv[5])
seen_pid = int(sys.argv[6]) == 1
out_p = pathlib.Path(sys.argv[7])

crash_hits = [
    ln for ln in log_txt.splitlines()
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
tile_demote_hits = [ln for ln in log_txt.splitlines() if "[VK_TILE_DEMOTE]" in ln]
safeseh_hits = []
safeseh_max = 0
for ln in log_txt.splitlines():
    if "safeseh_rejected" in ln:
        m = re.search(r"safeseh_rejected[=:]\s*(\d+)", ln)
        if m:
            val = int(m.group(1))
            if val > safeseh_max:
                safeseh_max = val
            if val > 0:
                safeseh_hits.append(ln)
        else:
            safeseh_hits.append(ln)

passed = bool(
    seen_pid
    and max_frame >= 120
    and len(crash_hits) == 0
    and hang_count == 0
    and len(tile_demote_hits) == 0
    and safeseh_max == 0
    and len(safeseh_hits) == 0
)

summary = {
    "session": label,
    "episode": episode,
    "passed": passed,
    "frames_rendered": max_frame,
    "crash_count": len(crash_hits),
    "hang_count": hang_count,
    "vk_tile_demote": len(tile_demote_hits),
    "safeseh_rejected": max(safeseh_max, len(safeseh_hits)),
    "crash_samples": crash_hits[:5],
    "tile_demote_samples": tile_demote_hits[:5],
    "safeseh_samples": safeseh_hits[:5],
}
out_p.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
print(json.dumps(summary, indent=2))
PY
}

run_step_playable_smoke() {
    echo "=== [MB.6.3] Playable Smoke (S00 IV Clean + R2 TLAD + R5 TBoGT) ==="
    check_device_connected
    if [[ ! -f "$BASELINE_JSON" ]]; then
        echo "[ERR] Missing baseline JSON: $BASELINE_JSON" >&2
        exit 1
    fi

    local s00_json="$TMP_WORK/s00.json"
    local r2_json="$TMP_WORK/r2.json"
    local r5_json="$TMP_WORK/r5.json"

    # S00: IV Clean New Game (NEVER pass load_save=off or GTA4_LOAD_SAVE=off)
    run_smoke_session "S00" "iv" "" "GTA4_QA_AUTOPILOT=roman1;GTA4_MAX_RUN_SECS=90" "1" \
        "$TMP_WORK/s00_logcat.txt" "$s00_json"

    # Extract & push R2 (TLAD) and R5 (TBoGT) via /usr/bin/bsdtar argv list
    local tlad_archive="$SAVE_CORPUS_DIR/GTA4失落与诅咒100%全任务存档.7z"
    local tbogt_archive="$SAVE_CORPUS_DIR/GTA4夜生活之曲全金牌全任务100%存档 .7z"
    local extract_dir="$TMP_WORK/extracted_saves"

    extract_save_bsdtar "$tlad_archive" "TLAD-Backup/SGTA411" "$extract_dir"
    extract_save_bsdtar "$tbogt_archive" "TBoGT-Backup/SGTA414" "$extract_dir"

    local dev_save_dir="/data/local/tmp/gta4_qa_saves"
    "$ADB" shell "rm -rf '$dev_save_dir' && mkdir -p '$dev_save_dir' && chmod 755 '$dev_save_dir'" >/dev/null
    "$ADB" push "$extract_dir/TLAD-Backup/SGTA411" "$dev_save_dir/SGTA411" >/dev/null
    "$ADB" push "$extract_dir/TBoGT-Backup/SGTA414" "$dev_save_dir/SGTA414" >/dev/null
    "$ADB" shell "chmod 644 '$dev_save_dir/SGTA411' '$dev_save_dir/SGTA414'" >/dev/null

    # R2: TLAD
    run_smoke_session "R2" "tlad" "$dev_save_dir/SGTA411" "GTA4_MAX_RUN_SECS=90" "0" \
        "$TMP_WORK/r2_logcat.txt" "$r2_json"

    # R5: TBoGT
    run_smoke_session "R5" "tbogt" "$dev_save_dir/SGTA414" "GTA4_MAX_RUN_SECS=90" "0" \
        "$TMP_WORK/r5_logcat.txt" "$r5_json"

    # Clean /data/local/tmp/gta4_qa_saves
    "$ADB" shell "rm -rf '$dev_save_dir'" >/dev/null 2>&1 || true

    # Re-hash player vault and verify bit-for-bit equality against MB.6.1 baseline
    local vault_after_txt="$TMP_WORK/vault_after.tsv"
    echo "[MB.6.3] Re-hashing player vault to verify untouched integrity..."
    snapshot_player_vault_to_file "$vault_after_txt"

    ensure_out_dir
    python3 - "$BASELINE_JSON" "$vault_after_txt" "$s00_json" "$r2_json" "$r5_json" "$OUT_JSON" <<'PY'
import datetime, json, pathlib, sys

baseline = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
after_tsv = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8")
s00 = json.loads(pathlib.Path(sys.argv[3]).read_text(encoding="utf-8"))
r2 = json.loads(pathlib.Path(sys.argv[4]).read_text(encoding="utf-8"))
r5 = json.loads(pathlib.Path(sys.argv[5]).read_text(encoding="utf-8"))
out_json = pathlib.Path(sys.argv[6])

before_files = baseline.get("player_vault_baseline", {}).get("files", {})
after_files = {}
for line in after_tsv.splitlines():
    if not line.strip():
        continue
    parts = line.split("\t")
    if len(parts) == 3:
        rel, sz, digest = parts
        after_files[rel] = {"size_bytes": int(sz), "sha256": digest}

player_untouched = (before_files == after_files)
diff_keys = sorted(set(before_files.keys()) ^ set(after_files.keys()))
changed_keys = sorted(k for k in set(before_files.keys()) & set(after_files.keys()) if before_files[k] != after_files[k])

sessions = [s00, r2, r5]
min_frames = min(int(s["frames_rendered"]) for s in sessions)
crash_count = sum(int(s["crash_count"]) for s in sessions)
hang_count = sum(int(s["hang_count"]) for s in sessions)
vk_tile_demote = sum(int(s["vk_tile_demote"]) for s in sessions)
safeseh_rejected = sum(int(s["safeseh_rejected"]) for s in sessions)

passed = bool(
    player_untouched
    and s00["passed"]
    and r2["passed"]
    and r5["passed"]
    and min_frames >= 120
    and crash_count == 0
    and hang_count == 0
    and vk_tile_demote == 0
    and safeseh_rejected == 0
)

report = {
    "milestone": "MB.6.3",
    "schema_version": "2.1.0",
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "pass": passed,
    "player_untouched": player_untouched,
    "s00_passed": bool(s00["passed"]),
    "r2_passed": bool(r2["passed"]),
    "r5_passed": bool(r5["passed"]),
    "min_frames_rendered": min_frames,
    "crash_count": crash_count,
    "hang_count": hang_count,
    "vk_tile_demote": vk_tile_demote,
    "safeseh_rejected": safeseh_rejected,
    "vault_baseline_count": len(before_files),
    "vault_after_count": len(after_files),
    "vault_diff_keys": diff_keys,
    "vault_changed_keys": changed_keys,
    "sessions": {
        "S00": s00,
        "R2": r2,
        "R5": r5,
    },
}
out_json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
print(json.dumps({
    "milestone": "MB.6.3",
    "pass": report["pass"],
    "player_untouched": report["player_untouched"],
    "s00_passed": report["s00_passed"],
    "r2_passed": report["r2_passed"],
    "r5_passed": report["r5_passed"],
    "min_frames_rendered": report["min_frames_rendered"],
    "crash_count": report["crash_count"],
    "hang_count": report["hang_count"],
    "vk_tile_demote": report["vk_tile_demote"],
    "safeseh_rejected": report["safeseh_rejected"],
}, indent=2))
sys.exit(0 if passed else 1)
PY
}

case "$STEP" in
    tso-litmus)      run_step_tso_litmus ;;
    blackbox-inject) run_step_blackbox_inject ;;
    playable-smoke)  run_step_playable_smoke ;;
esac
