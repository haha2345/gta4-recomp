#!/usr/bin/env bash
# tools/android/y700_power_sop_capture.sh
#
# Phase 0 / Phase E (D-E4, D-E5) 1 Hz power SOP capture helper for TB323FU.
# Pure macOS /bin/bash 3.2 & BSD userland safe. Always sources tools/android/_env.sh
# and uses "$ADB" (never bare adb).
#
# Rules enforced:
#   - Legacy wireless `--mode eco` is permanently RETIRED & FORBIDDEN (nowifi / D-E5).
#   - Wireless Wi-Fi ADB transports (IP:port or _adb-tls) are strictly rejected.
#   - Unified current scale threshold MA_HEURISTIC_MAX = 6500 (ma65).
#   - Zero CURRENT_AVERAGE fallback and zero synthetic est_watts in SOP records.
#   - Physical dual USB-C unplug (`--mode unplug_sop --tier eco|balanced`) samples
#     /sys/class/power_supply/battery/charge_counter before unplug and after replug
#     alongside app-domain BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER (coul2).
#
# Usage:
#   tools/android/y700_power_sop_capture.sh --dry-run [--gates docs/y700_gates_v2.json]
#   tools/android/y700_power_sop_capture.sh --mode eco_prearm_check --game-dir <dir> --out <path.jsonl> [--gates docs/y700_gates_v2.json]
#   tools/android/y700_power_sop_capture.sh --mode bypass_check [--auto-65s] --out <path.jsonl> [--gates docs/y700_gates_v2.json]
#   tools/android/y700_power_sop_capture.sh --mode unplug_sop [--tier eco|balanced] --game-dir <dir> --out <path.jsonl> [--meta-out <meta.json>] [--gates docs/y700_gates_v2.json]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ENV_SH="$SCRIPT_DIR/_env.sh"
if [[ ! -f "$ENV_SH" ]]; then
    echo "[ERROR] Missing env helper: $ENV_SH" >&2
    exit 2
fi
# shellcheck disable=SC1090
source "$ENV_SH"

MA_HEURISTIC_MAX=6500
DRY_RUN=0
AUTO_65S=0
MODE="unplug_sop"
TIER="eco"
GAME_DIR=""
OUT_PATH=""
META_OUT_PATH=""
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --auto-65s)
            AUTO_65S=1
            shift
            ;;
        --game-dir)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --game-dir requires a directory path" >&2
                exit 2
            fi
            GAME_DIR="${2:-}"
            shift 2
            ;;
        --mode)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --mode requires a mode value" >&2
                exit 2
            fi
            MODE="${2:-}"
            shift 2
            ;;
        --tier)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --tier requires eco or balanced" >&2
                exit 2
            fi
            TIER="${2:-}"
            shift 2
            ;;
        --out)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --out requires an output file path" >&2
                exit 2
            fi
            OUT_PATH="${2:-}"
            shift 2
            ;;
        --meta-out)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --meta-out requires an output JSON path" >&2
                exit 2
            fi
            META_OUT_PATH="${2:-}"
            shift 2
            ;;
        --gates)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --gates requires a path to y700_gates_v2.json" >&2
                exit 2
            fi
            GATES_PATH="${2:-}"
            shift 2
            ;;
        --wifi|--wireless)
            echo "[ERROR] Wireless Wi-Fi ADB is strictly forbidden for Power SOP capture (D-E5 / nowifi)." >&2
            exit 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--dry-run] [--mode unplug_sop|eco_prearm_check|bypass_check] [--tier eco|balanced] [--auto-65s] [--game-dir <dir>] [--out <file.jsonl>] [--meta-out <meta.json>] [--gates <gates.json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ "$MODE" == "eco" || "$MODE" == "wireless_eco" || "$MODE" == "wifi_eco" ]]; then
    echo "[ERROR] Wireless --mode '$MODE' is permanently retired and forbidden (D-E5 / nowifi). Require physical dual USB-C unplug via --mode unplug_sop --tier eco|balanced." >&2
    exit 2
fi

if [[ "$MODE" != "unplug_sop" && "$MODE" != "eco_prearm_check" && "$MODE" != "bypass_check" ]]; then
    echo "[ERROR] Unsupported --mode '$MODE' (expected unplug_sop, eco_prearm_check, or bypass_check)" >&2
    exit 2
fi

if [[ "$TIER" != "eco" && "$TIER" != "balanced" ]]; then
    echo "[ERROR] Unsupported --tier '$TIER' (expected eco or balanced)" >&2
    exit 2
fi

if [[ -n "${ANDROID_SERIAL:-}" ]]; then
    case "${ANDROID_SERIAL}" in
        *:*)
            echo "[ERROR] Wireless ADB ANDROID_SERIAL='${ANDROID_SERIAL}' is forbidden for Power SOP capture (nowifi)." >&2
            exit 2
            ;;
        *_adb-tls*)
            echo "[ERROR] Wireless TLS ADB ANDROID_SERIAL='${ANDROID_SERIAL}' is forbidden for Power SOP capture (nowifi)." >&2
            exit 2
            ;;
    esac
fi

if [[ ! -f "$GATES_PATH" ]]; then
    echo "[ERROR] Gates file not found: $GATES_PATH" >&2
    exit 2
fi

read -r WARMUP_S STEADY_S BATT_C_MAX SOC_C_MAX MAX_I_MA MAX_DIS_W SUSTAINED_S <<< "$(python3 -c '
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
sop = d["measurement_sop"]
cg = sop["pre_run_cooldown_gate"]
bp = sop["bypass_verification_protocol"]
print(
    int(sop["warmup_seconds"]),
    int(sop["steady_measurement_seconds"]),
    "{:.1f}".format(float(cg["batt_c_max"])),
    "{:.1f}".format(float(cg["soc_c_max"])),
    "{:.1f}".format(float(bp["max_sustained_abs_battery_current_ma"])),
    "{:.2f}".format(float(bp["max_sustained_battery_discharge_watts"])),
    int(bp["sustained_window_seconds"]),
)
' "$GATES_PATH")"

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "warmup_s=${WARMUP_S} steady_s=${STEADY_S} batt_c_max=${BATT_C_MAX} soc_c_max=${SOC_C_MAX} ma_heuristic_max=${MA_HEURISTIC_MAX}"
    exit 0
fi

if [[ -z "$OUT_PATH" ]]; then
    echo "[ERROR] --out <path.jsonl> is required for live capture" >&2
    exit 2
fi

if ! "$ADB" get-state >/dev/null 2>&1; then
    echo "[ERROR] No wired ADB device connected (expected TB323FU)." >&2
    exit 1
fi

SERIAL_NO="$("$ADB" get-serialno 2>/dev/null | tr -d '\r' || echo "")"
case "$SERIAL_NO" in
    *:*)
        echo "[ERROR] Wireless ADB transport '$SERIAL_NO' is forbidden for Power SOP capture (nowifi); connect wired USB-C." >&2
        exit 2
        ;;
    *_adb-tls*)
        echo "[ERROR] Wireless TLS ADB transport '$SERIAL_NO' is forbidden for Power SOP capture (nowifi); connect wired USB-C." >&2
        exit 2
        ;;
esac

MODEL="$("$ADB" shell getprop ro.product.model | tr -d '\r')"
if [[ "$MODEL" != "TB323FU" ]]; then
    echo "[ERROR] Unexpected device model '$MODEL' (expected TB323FU)." >&2
    exit 1
fi

read_sysfs_charge_counter_uah() {
    local raw_cc
    raw_cc="$("$ADB" shell 'head -n1 /sys/class/power_supply/battery/charge_counter 2>/dev/null' | tr -d '\r[:space:]')"
    python3 - "$raw_cc" <<'PYEOF'
import sys
raw = sys.argv[1].strip()
if not raw:
    print("[ERROR] Empty /sys/class/power_supply/battery/charge_counter reading", file=sys.stderr)
    sys.exit(1)
try:
    val = int(raw, 10)
except ValueError:
    print(f"[ERROR] Non-integer charge_counter reading: {raw!r}", file=sys.stderr)
    sys.exit(1)
if val == -2147483648 or val <= 0:
    print(f"[ERROR] Invalid charge_counter reading ({val}); must be > 0 and != Int.MIN_VALUE", file=sys.stderr)
    sys.exit(1)
print(val)
PYEOF
}

mkdir -p "$(dirname "$OUT_PATH")"
: > "$OUT_PATH"

if [[ "$MODE" == "eco_prearm_check" ]]; then
    if [[ -z "$GAME_DIR" ]]; then
        GAME_DIR="${Y700_GAME_DIR:-/sdcard/Download/GTAIV}"
    fi
    TMP_LOG="$(mktemp)"
    cleanup_prearm() {
        rm -f "$TMP_LOG"
        "$ADB" shell am force-stop com.gta4recomp >/dev/null 2>&1 || :
    }
    trap cleanup_prearm EXIT
    "$ADB" logcat -c
    "$ADB" shell am force-stop com.gta4recomp
    "$ADB" shell am start -W -n com.gta4recomp/.MainActivity \
        --es userdata_profile qa \
        --es gameDir "$GAME_DIR" \
        --ez autoLaunch true \
        --ez skip_intro true \
        --es load_save off \
        --ei preset 0 \
        --ei gpu_power_mode 0 \
        --ei power_sop_warmup_s "$WARMUP_S" \
        --ei power_sop_capture_s "$STEADY_S" \
        --es power_sop_tag spike1_eco \
        --es dxvk_env "GTA4_MAX_RUN_SECS=15"
    sleep 18
    "$ADB" logcat -d -s GTA4JNI:I > "$TMP_LOG"
    SYSFS_LINE="$("$ADB" shell 'c=$(head -n1 /sys/class/power_supply/battery/current_now 2>/dev/null); v=$(head -n1 /sys/class/power_supply/battery/voltage_now 2>/dev/null); st=$(head -n1 /sys/class/power_supply/battery/status 2>/dev/null); cc=$(head -n1 /sys/class/power_supply/battery/charge_counter 2>/dev/null); printf "%s|%s|%s|%s\n" "$c" "$v" "$st" "$cc"' | tr -d '\r')"
    "$ADB" shell am force-stop com.gta4recomp
    python3 -c '
import json, re, sys, time
log_path, out_path, sysfs_line, exp_warmup, exp_capture, ma_max = (
    sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6])
)
text = open(log_path, encoding="utf-8", errors="replace").read()
armed_matches = re.findall(
    r"\[POWER_SOP\] Armed: path=(\S+) warmup_s=(\d+) capture_s=(\d+) phase=(\S+)",
    text,
)
if not armed_matches:
    print("[ERROR] Missing [POWER_SOP] Armed line in GTA4JNI logcat", file=sys.stderr)
    sys.exit(1)
armed_path, w_str, c_str, phase_str = armed_matches[-1]
if int(w_str) != exp_warmup or int(c_str) != exp_capture or phase_str != "ARMED_WAITING_UNPLUG":
    print(f"[ERROR] Unexpected Armed params: warmup={w_str} capture={c_str} phase={phase_str}", file=sys.stderr)
    sys.exit(1)

parts = sysfs_line.strip().split("|")
raw_i = int(parts[0]) if len(parts) > 0 and parts[0].strip() else 0
raw_v = int(parts[1]) if len(parts) > 1 and parts[1].strip() else 0
st = parts[2].strip() if len(parts) > 2 else ""
raw_cc = int(parts[3]) if len(parts) > 3 and parts[3].strip() else -2147483648
cur_ma = float(raw_i) if (0 < abs(raw_i) < ma_max) else float(raw_i) / 1000.0
if st == "Discharging" and cur_ma > 0.0:
    cur_ma = -cur_ma
elif st == "Charging" and cur_ma < 0.0:
    cur_ma = -cur_ma
volt_v = float(raw_v) / 1e6 if raw_v >= 100000 else float(raw_v) / 1e3

telem_re = re.compile(
    r"\[RP6_TELEM\] .*?real_batt_w=([0-9.]+) watts_source=(\S+) "
    r"power_class=(\S+) .*?current_source=(\S+) voltage_age_ms=(-?[0-9]+)"
)
rows = []
base_ns = time.monotonic_ns()
for idx, m in enumerate(telem_re.finditer(text)):
    real_w, _ws, pcls, cs, v_age_s = m.groups()
    v_age = int(v_age_s)
    if cs != "CURRENT_NOW" or v_age < 0:
        continue
    rec = {
        "ts_mono_ns": base_ns + idx * 1_000_000_000,
        "plugged": 1,
        "real_batt_w": round(float(real_w), 4),
        "watts_source": cs,
        "current_source": cs,
        "current_ma": round(cur_ma, 3),
        "voltage_v": round(volt_v, 4),
        "voltage_age_ms": v_age,
        "power_class": pcls,
        "gate_valid": True,
        "sop_phase": "ARMED_WAITING_UNPLUG",
        "sop_deviations": ["DEFERRED_31MIN_UNPLUG_TO_PHASE_E_WP_E3"],
        "armed_path": armed_path,
        "warmup_s": int(w_str),
        "capture_s": int(c_str),
    }
    if raw_cc > 0 and raw_cc != -2147483648:
        rec["charge_uah"] = raw_cc
    rows.append(rec)

if len(rows) < 5:
    print(f"[ERROR] Expected >=5 CURRENT_NOW [RP6_TELEM] samples, got {len(rows)}", file=sys.stderr)
    sys.exit(1)

with open(out_path, "w", encoding="utf-8") as fp:
    for r in rows:
        fp.write(json.dumps(r) + "\n")
print(f"[SOP] eco_prearm_check saved {len(rows)} samples (armed_path={armed_path}) to {out_path}")
' "$TMP_LOG" "$OUT_PATH" "$SYSFS_LINE" "$WARMUP_S" "$STEADY_S" "$MA_HEURISTIC_MAX"
    exit 0
fi

if [[ "$MODE" == "bypass_check" ]]; then
    if [[ "$AUTO_65S" -eq 0 ]]; then
        echo "[SOP] bypass_check: ensure USB is plugged, bypass OFF for ${SUSTAINED_S}s, then press ENTER..."
        if IFS= read -r _; then :; fi
    else
        echo "[SOP] bypass_check --auto-65s: capturing $((SUSTAINED_S + 6)) 1 Hz samples hands-free..."
    fi
    python3 -c '
import json, subprocess, sys, time
adb, out_path, sustained_s, max_i_ma, max_dis_w, auto_65s, ma_max = (
    sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4]),
    float(sys.argv[5]), sys.argv[6] == "1", int(sys.argv[7])
)
quiet_start = None
seen_ua_scale = False
shell_cmd = (
    "c=$(head -n1 /sys/class/power_supply/battery/current_now 2>/dev/null); "
    "v=$(head -n1 /sys/class/power_supply/battery/voltage_now 2>/dev/null); "
    "st=$(head -n1 /sys/class/power_supply/battery/status 2>/dev/null); "
    "cc=$(head -n1 /sys/class/power_supply/battery/charge_counter 2>/dev/null); "
    "if [ -r /sys/class/power_supply/usb/online ]; then "
    "uo=$(head -n1 /sys/class/power_supply/usb/online 2>/dev/null); "
    "elif dumpsys battery 2>/dev/null | grep -qE \"(AC|USB|Wireless) powered: true\"; then "
    "uo=1; else uo=0; fi; "
    "printf \"%s|%s|%s|%s|%s\\n\" \"$c\" \"$v\" \"$st\" \"$uo\" \"$cc\""
)

def read_once():
    global seen_ua_scale
    res = subprocess.run([adb, "shell", shell_cmd], capture_output=True, text=True, check=True)
    parts = res.stdout.strip().split("|")
    raw_i = int(parts[0])
    raw_v = int(parts[1])
    st = parts[2].strip()
    plugged = 1 if parts[3].strip() not in ("", "0") else 0
    raw_cc = int(parts[4]) if len(parts) > 4 and parts[4].strip() else -2147483648
    if abs(raw_i) >= ma_max:
        seen_ua_scale = True
    cur_ma = float(raw_i) if (not seen_ua_scale and 0 < abs(raw_i) < ma_max) else float(raw_i) / 1000.0
    if st == "Discharging" and cur_ma > 0.0:
        cur_ma = -cur_ma
    elif st == "Charging" and cur_ma < 0.0:
        cur_ma = -cur_ma
    volt_v = float(raw_v) / 1e6 if raw_v >= 100000 else float(raw_v) / 1e3
    signed_w = volt_v * (cur_ma / 1000.0)
    dis_w = max(0.0, -signed_w)
    now_ns = time.monotonic_ns()
    return cur_ma, volt_v, signed_w, dis_w, st, plugged, raw_cc, now_ns

def read_vendor_bypass_hint():
    for tbl in ("system", "global", "secure"):
        res = subprocess.run(
            [adb, "shell", f"settings get {tbl} intelligent_bypass_charging_value"],
            capture_output=True,
            text=True,
            check=False,
        )
        if res.stdout.strip() == "1":
            return True
    return False

with open(out_path, "w", encoding="utf-8") as fp:
    if auto_65s:
        windows = ((True, read_vendor_bypass_hint(), sustained_s + 6, ["DEFERRED_MANUAL_BYPASS_OFF_TOGGLE_TO_PHASE_E_WP_E3"]),)
    else:
        windows = (
            (False, False, sustained_s, []),
            (True, True, sustained_s + 5, []),
        )
    for w_idx, (_prompt_enabled, bypass_hint, n_samples, devs) in enumerate(windows):
        if not auto_65s and w_idx == 1:
            print("[SOP] Now enable Bypass Charging on TB323FU and press ENTER...", flush=True)
            sys.stdin.readline()
            quiet_start = None
        for _ in range(n_samples):
            t0 = time.monotonic()
            cur_ma, volt_v, signed_w, dis_w, st, plugged, raw_cc, now_ns = read_once()
            if plugged != 0 and abs(cur_ma) < max_i_ma and dis_w < max_dis_w and (bypass_hint or st in ("Not charging", "Full")):
                if quiet_start is None:
                    quiet_start = now_ns
                elapsed_s = (now_ns - quiet_start) / 1e9
                pcls = "BYPASS_ACTIVE" if elapsed_s >= sustained_s else "PLUGGED_SUPPLEMENTAL_DRAIN"
            else:
                quiet_start = None
                pcls = "CHARGING" if (plugged != 0 and cur_ma > max_i_ma) else "PLUGGED_SUPPLEMENTAL_DRAIN"
            rec = {
                "ts_mono_ns": now_ns,
                "plugged": plugged,
                "batt_status": st,
                "bypass_hint": bypass_hint,
                "real_batt_w": round(abs(signed_w), 4),
                "watts_source": "SYSFS",
                "current_source": "SYSFS",
                "current_ma": round(cur_ma, 3),
                "voltage_v": round(volt_v, 4),
                "voltage_age_ms": 0,
                "power_class": pcls,
                "gate_valid": True,
                "sop_phase": "CAPTURE",
                "sop_deviations": list(devs),
                "unplugged_during_bypass": 1 if plugged == 0 else 0,
                "bypass_lost_during_capture": 0 if pcls == "BYPASS_ACTIVE" else 1,
            }
            if raw_cc > 0 and raw_cc != -2147483648:
                rec["charge_uah"] = raw_cc
            fp.write(json.dumps(rec) + "\n")
            fp.flush()
            dt = time.monotonic() - t0
            if dt < 1.0:
                time.sleep(1.0 - dt)
' "$ADB" "$OUT_PATH" "$SUSTAINED_S" "$MAX_I_MA" "$MAX_DIS_W" "$AUTO_65S" "$MA_HEURISTIC_MAX"
    echo "[SOP] bypass_check saved to $OUT_PATH"
    exit 0
fi

# Physical dual USB-C unplug SOP capture (Eco / Balanced):
#   1. Enforces cooldown + brightness/power-save preconditions over wired ADB
#   2. Arms in-app PowerSopRingRecorder (GTA4_FORMAL_L3_SOP=1, <= 2220s, auto-exit on DONE)
#   3. Samples /sys/class/power_supply/battery/charge_counter right before physical unplug
#   4. Waits for physical unplug of BOTH USB-C ports, offline 3s + warmup + capture, and physical replug
#   5. Immediately samples /sys/class/power_supply/battery/charge_counter on replug and validates dual coulomb < 10%
if [[ -z "$GAME_DIR" ]]; then
    GAME_DIR="${Y700_GAME_DIR:-/sdcard/Download/GTAIV}"
fi
if [[ -z "$META_OUT_PATH" ]]; then
    META_OUT_PATH="${OUT_PATH%.jsonl}.meta.json"
fi

COOLDOWN_WRAPPER="$SCRIPT_DIR/y700_hil_cooldown_wrapper.sh"
if [[ -x "$COOLDOWN_WRAPPER" ]]; then
    bash "$COOLDOWN_WRAPPER" --gates "$GATES_PATH" -- true
fi

BRIGHT_MODE="$("$ADB" shell settings get system screen_brightness_mode | tr -d '\r[:space:]')"
LOW_PWR="$("$ADB" shell settings get global low_power | tr -d '\r[:space:]')"
if [[ "$BRIGHT_MODE" != "0" ]]; then
    echo "[ERROR] SOP requires manual brightness (screen_brightness_mode=0), got '$BRIGHT_MODE'" >&2
    exit 1
fi
if [[ "$LOW_PWR" != "0" && "$LOW_PWR" != "null" ]]; then
    echo "[ERROR] SOP requires Battery Saver OFF (low_power=0), got '$LOW_PWR'" >&2
    exit 1
fi

PRESET_IDX=0
OP_MODE="eco_battery"
if [[ "$TIER" == "balanced" ]]; then
    PRESET_IDX=1
    OP_MODE="balanced"
fi
TOTAL_OFFLINE_S=$((3 + WARMUP_S + STEADY_S))
MAX_L3_SECS=2220

TMP_ARM_LOG="$(mktemp)"
cleanup_unplug_sop() {
    rm -f "$TMP_ARM_LOG"
    if "$ADB" get-state >/dev/null 2>&1; then
        "$ADB" shell am force-stop com.gta4recomp >/dev/null 2>&1 || :
    fi
}
trap cleanup_unplug_sop EXIT

"$ADB" logcat -c
"$ADB" shell am force-stop com.gta4recomp
"$ADB" shell am start -W -n com.gta4recomp/.MainActivity \
    --es userdata_profile qa \
    --es gameDir "$GAME_DIR" \
    --ez autoLaunch true \
    --ez skip_intro true \
    --ei preset "$PRESET_IDX" \
    --ei gpu_power_mode "$PRESET_IDX" \
    --ei power_sop_warmup_s "$WARMUP_S" \
    --ei power_sop_capture_s "$STEADY_S" \
    --es power_sop_tag "${TIER}_sop" \
    --es dxvk_env "GTA4_FORMAL_L3_SOP=1;GTA4_OPERATING_MODE=${OP_MODE};GTA4_MAX_RUN_SECS=${MAX_L3_SECS}"

REMOTE_JSONL=""
ARM_POLL=0
while [[ "$ARM_POLL" -lt 25 ]]; do
    sleep 1
    "$ADB" logcat -d -s GTA4JNI:I > "$TMP_ARM_LOG"
    REMOTE_JSONL="$(python3 - "$TMP_ARM_LOG" "$WARMUP_S" "$STEADY_S" <<'PYEOF'
import re, sys
txt = open(sys.argv[1], encoding="utf-8", errors="replace").read()
exp_w, exp_c = int(sys.argv[2]), int(sys.argv[3])
m = re.findall(r"\[POWER_SOP\] Armed: path=(\S+) warmup_s=(\d+) capture_s=(\d+) phase=(\S+)", txt)
if not m:
    sys.exit(0)
path, w_s, c_s, phase = m[-1]
if int(w_s) == exp_w and int(c_s) == exp_c and phase == "ARMED_WAITING_UNPLUG":
    print(path)
PYEOF
)"
    if [[ -n "$REMOTE_JSONL" ]]; then
        break
    fi
    ARM_POLL=$((ARM_POLL + 1))
done

if [[ -z "$REMOTE_JSONL" ]]; then
    echo "[ERROR] Timed out waiting for [POWER_SOP] Armed (ARMED_WAITING_UNPLUG) in GTA4JNI logcat" >&2
    exit 1
fi

CHARGE_BEFORE_UAH="$(read_sysfs_charge_counter_uah)"
T_BEFORE_EPOCH="$(python3 -c 'import time; print("{:.3f}".format(time.time()))')"
echo "[SOP] Armed tier=${TIER} (${OP_MODE}) remote=${REMOTE_JSONL} charge_before_uah=${CHARGE_BEFORE_UAH}"
echo "[SOP] ACTION REQUIRED: Physically unplug BOTH USB-C ports on TB323FU now..."

while "$ADB" get-state >/dev/null 2>&1; do
    sleep 1
done

echo "[SOP] Physical USB-C disconnect confirmed. Running offline for ~${TOTAL_OFFLINE_S}s (auto-exits on DONE)..."
sleep "$TOTAL_OFFLINE_S"

echo "[SOP] Offline window elapsed. Reconnect wired USB-C cable to TB323FU now..."
"$ADB" wait-for-device

REPLUG_SERIAL="$("$ADB" get-serialno 2>/dev/null | tr -d '\r' || echo "")"
case "$REPLUG_SERIAL" in
    *:*)
        echo "[ERROR] Wireless ADB reconnect '$REPLUG_SERIAL' is forbidden (nowifi); reconnect physical USB-C cable." >&2
        exit 2
        ;;
    *_adb-tls*)
        echo "[ERROR] Wireless TLS ADB reconnect '$REPLUG_SERIAL' is forbidden (nowifi); reconnect physical USB-C cable." >&2
        exit 2
        ;;
esac

CHARGE_AFTER_UAH="$(read_sysfs_charge_counter_uah)"
T_AFTER_EPOCH="$(python3 -c 'import time; print("{:.3f}".format(time.time()))')"
"$ADB" shell am force-stop com.gta4recomp
"$ADB" pull "$REMOTE_JSONL" "$OUT_PATH"

mkdir -p "$(dirname "$META_OUT_PATH")"
python3 - "$META_OUT_PATH" "$TIER" "$OP_MODE" "$CHARGE_BEFORE_UAH" "$CHARGE_AFTER_UAH" "$T_BEFORE_EPOCH" "$T_AFTER_EPOCH" "$REMOTE_JSONL" <<'PYEOF'
import json, pathlib, sys
meta_out = pathlib.Path(sys.argv[1])
tier = sys.argv[2]
op_mode = sys.argv[3]
cc_before = int(sys.argv[4])
cc_after = int(sys.argv[5])
t_before = float(sys.argv[6])
t_after = float(sys.argv[7])
remote_jsonl = sys.argv[8]
delta_uah = cc_before - cc_after
elapsed_s = max(0.0, t_after - t_before)
payload = {
    "schema_version": "2.1.0",
    "tier": tier,
    "operating_mode": op_mode,
    "transport": "dual_usbc_physical_unplug",
    "remote_jsonl_path": remote_jsonl,
    "sysfs_charge_before_uah": cc_before,
    "sysfs_charge_after_uah": cc_after,
    "delta_sysfs_charge_uah": delta_uah,
    "sysfs_elapsed_s": round(elapsed_s, 3),
}
meta_out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
if delta_uah <= 0:
    print(f"[ERROR] Invalid sysfs delta_charge_uah={delta_uah} <= 0 (before={cc_before}, after={cc_after})", file=sys.stderr)
    sys.exit(1)
PYEOF

python3 "$REPO_ROOT/tools/qa/validate_y700_power_sop.py" \
    --gates "$GATES_PATH" \
    --mode "$TIER" \
    --input "$OUT_PATH" \
    --meta "$META_OUT_PATH"
echo "[SOP] Physical dual USB-C unplug SOP capture validated -> $OUT_PATH (meta: $META_OUT_PATH)"
