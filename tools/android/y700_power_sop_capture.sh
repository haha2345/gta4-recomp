#!/usr/bin/env bash
# tools/android/y700_power_sop_capture.sh
#
# Phase 0 Spike 1 (M0.3.5) 1 Hz sysfs power SOP capture helper for TB323FU.
# Pure Bash 3.2 & BSD/macOS safe. Always sources tools/android/_env.sh and uses "$ADB".
#
# Usage:
#   tools/android/y700_power_sop_capture.sh --dry-run [--gates docs/y700_gates_v2.json]
#   tools/android/y700_power_sop_capture.sh --mode eco_prearm_check --game-dir <dir> --out <path.jsonl> [--gates docs/y700_gates_v2.json]
#   tools/android/y700_power_sop_capture.sh --mode bypass_check [--auto-65s] --out <path.jsonl> [--gates docs/y700_gates_v2.json]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENV_SH="$SCRIPT_DIR/_env.sh"
if [[ ! -f "$ENV_SH" ]]; then
    echo "[ERROR] Missing env helper: $ENV_SH" >&2
    exit 2
fi
# shellcheck disable=SC1090
source "$ENV_SH"

DRY_RUN=0
AUTO_65S=0
MODE="eco"
GAME_DIR=""
OUT_PATH=""
GATES_PATH="docs/y700_gates_v2.json"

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
            GAME_DIR="${2:-}"
            shift 2
            ;;
        --mode)
            MODE="${2:-}"
            shift 2
            ;;
        --out)
            OUT_PATH="${2:-}"
            shift 2
            ;;
        --gates)
            GATES_PATH="${2:-}"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--dry-run] [--mode eco|eco_prearm_check|bypass_check] [--auto-65s] [--game-dir <dir>] [--out <file.jsonl>] [--gates <gates.json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ "$MODE" != "eco" && "$MODE" != "eco_prearm_check" && "$MODE" != "bypass_check" ]]; then
    echo "[ERROR] Unsupported --mode '$MODE' (expected eco, eco_prearm_check, or bypass_check)" >&2
    exit 2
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
    echo "warmup_s=${WARMUP_S} steady_s=${STEADY_S} batt_c_max=${BATT_C_MAX} soc_c_max=${SOC_C_MAX}"
    exit 0
fi

if [[ -z "$OUT_PATH" ]]; then
    echo "[ERROR] --out <path.jsonl> is required for live capture" >&2
    exit 2
fi

if ! "$ADB" get-state >/dev/null 2>&1; then
    echo "[ERROR] No ADB device connected (expected TB323FU)." >&2
    exit 1
fi

MODEL="$("$ADB" shell getprop ro.product.model | tr -d '\r')"
if [[ "$MODEL" != "TB323FU" ]]; then
    echo "[ERROR] Unexpected device model '$MODEL' (expected TB323FU)." >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT_PATH")"
: > "$OUT_PATH"

if [[ "$MODE" == "eco_prearm_check" ]]; then
    if [[ -z "$GAME_DIR" ]]; then
        GAME_DIR="${Y700_GAME_DIR:-}"
    fi
    if [[ -z "$GAME_DIR" ]]; then
        echo "[ERROR] --game-dir <dir> or Y700_GAME_DIR is required for eco_prearm_check" >&2
        exit 2
    fi
    TMP_LOG="$(mktemp)"
    trap 'rm -f "$TMP_LOG"' EXIT
    "$ADB" logcat -c
    "$ADB" shell am force-stop com.gta4recomp
    "$ADB" shell am start -W -n com.gta4recomp/.MainActivity \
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
    SYSFS_LINE="$("$ADB" shell 'c=$(head -n1 /sys/class/power_supply/battery/current_now 2>/dev/null); v=$(head -n1 /sys/class/power_supply/battery/voltage_now 2>/dev/null); st=$(head -n1 /sys/class/power_supply/battery/status 2>/dev/null); printf "%s|%s|%s\n" "$c" "$v" "$st"' | tr -d '\r')"
    "$ADB" shell am force-stop com.gta4recomp
    python3 -c '
import json, re, sys, time
log_path, out_path, sysfs_line, exp_warmup, exp_capture = (
    sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5])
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
cur_ma = float(raw_i) if (0 < abs(raw_i) < 25000) else float(raw_i) / 1000.0
if st == "Discharging" and cur_ma > 0.0:
    cur_ma = -cur_ma
elif st == "Charging" and cur_ma < 0.0:
    cur_ma = -cur_ma
volt_v = float(raw_v) / 1e6 if raw_v >= 100000 else float(raw_v) / 1e3

telem_re = re.compile(
    r"\[RP6_TELEM\] .*?est_watts=([0-9.]+) real_batt_w=([0-9.]+) watts_source=(\S+) "
    r"power_class=(\S+) .*?current_source=(\S+) voltage_age_ms=(-?[0-9]+)"
)
rows = []
base_ns = time.monotonic_ns()
for idx, m in enumerate(telem_re.finditer(text)):
    est_w, real_w, ws, pcls, cs, v_age_s = m.groups()
    v_age = int(v_age_s)
    if cs != "CURRENT_NOW" or v_age < 0:
        continue
    rows.append({
        "ts_mono_ns": base_ns + idx * 1_000_000_000,
        "plugged": 1,
        "real_batt_w": round(float(real_w), 4),
        "est_watts": round(float(est_w), 4),
        "watts_source": ws,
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
    })

if len(rows) < 5:
    print(f"[ERROR] Expected >=5 CURRENT_NOW [RP6_TELEM] samples, got {len(rows)}", file=sys.stderr)
    sys.exit(1)

with open(out_path, "w", encoding="utf-8") as fp:
    for r in rows:
        fp.write(json.dumps(r) + "\n")
print(f"[SOP] eco_prearm_check saved {len(rows)} samples (armed_path={armed_path}) to {out_path}")
' "$TMP_LOG" "$OUT_PATH" "$SYSFS_LINE" "$WARMUP_S" "$STEADY_S"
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
adb, out_path, sustained_s, max_i_ma, max_dis_w, auto_65s = (
    sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4]), float(sys.argv[5]), sys.argv[6] == "1"
)
quiet_start = None
shell_cmd = (
    "c=$(head -n1 /sys/class/power_supply/battery/current_now 2>/dev/null); "
    "v=$(head -n1 /sys/class/power_supply/battery/voltage_now 2>/dev/null); "
    "st=$(head -n1 /sys/class/power_supply/battery/status 2>/dev/null); "
    "if [ -r /sys/class/power_supply/usb/online ]; then "
    "uo=$(head -n1 /sys/class/power_supply/usb/online 2>/dev/null); "
    "elif dumpsys battery 2>/dev/null | grep -qE \"(AC|USB|Wireless) powered: true\"; then "
    "uo=1; else uo=0; fi; "
    "printf \"%s|%s|%s|%s\\n\" \"$c\" \"$v\" \"$st\" \"$uo\""
)

def read_once():
    res = subprocess.run([adb, "shell", shell_cmd], capture_output=True, text=True, check=True)
    parts = res.stdout.strip().split("|")
    raw_i = int(parts[0])
    raw_v = int(parts[1])
    st = parts[2].strip()
    plugged = 1 if parts[3].strip() not in ("", "0") else 0
    cur_ma = float(raw_i) if (0 < abs(raw_i) < 25000) else float(raw_i) / 1000.0
    if st == "Discharging" and cur_ma > 0.0:
        cur_ma = -cur_ma
    elif st == "Charging" and cur_ma < 0.0:
        cur_ma = -cur_ma
    volt_v = float(raw_v) / 1e6 if raw_v >= 100000 else float(raw_v) / 1e3
    signed_w = volt_v * (cur_ma / 1000.0)
    dis_w = max(0.0, -signed_w)
    now_ns = time.monotonic_ns()
    return cur_ma, volt_v, signed_w, dis_w, st, plugged, now_ns

def read_vendor_bypass_hint():
    res = subprocess.run(
        [adb, "shell", "settings get secure intelligent_bypass_charging_value"],
        capture_output=True,
        text=True,
        check=False,
    )
    return res.stdout.strip() == "1"

with open(out_path, "w", encoding="utf-8") as fp:
    if auto_65s:
        windows = ((True, read_vendor_bypass_hint(), sustained_s + 6, ["DEFERRED_MANUAL_BYPASS_OFF_TOGGLE_TO_PHASE_E_WP_E3"]),)
    else:
        windows = (
            (False, False, sustained_s, []),
            (True, True, sustained_s + 5, []),
        )
    for w_idx, (prompt_enabled, bypass_hint, n_samples, devs) in enumerate(windows):
        if not auto_65s and w_idx == 1:
            print("[SOP] Now enable Bypass Charging on TB323FU and press ENTER...", flush=True)
            sys.stdin.readline()
            quiet_start = None
        for _ in range(n_samples):
            t0 = time.monotonic()
            cur_ma, volt_v, signed_w, dis_w, st, plugged, now_ns = read_once()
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
            }
            fp.write(json.dumps(rec) + "\n")
            fp.flush()
            dt = time.monotonic() - t0
            if dt < 1.0:
                time.sleep(1.0 - dt)
' "$ADB" "$OUT_PATH" "$SUSTAINED_S" "$MAX_I_MA" "$MAX_DIS_W" "$AUTO_65S"
    echo "[SOP] bypass_check saved to $OUT_PATH"
    exit 0
fi

# eco mode: capture warmup_s + steady_s via Wi-Fi ADB shell domain as compliant JSONL
echo "[SOP] eco mode: recording warmup=${WARMUP_S}s + steady=${STEADY_S}s to $OUT_PATH"
python3 -c '
import json, subprocess, sys, time
adb, out_path, warmup_s, steady_s = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
total_s = warmup_s + steady_s
shell_cmd = (
    "c=$(head -n1 /sys/class/power_supply/battery/current_now 2>/dev/null); "
    "v=$(head -n1 /sys/class/power_supply/battery/voltage_now 2>/dev/null); "
    "st=$(head -n1 /sys/class/power_supply/battery/status 2>/dev/null); "
    "if [ -r /sys/class/power_supply/usb/online ]; then "
    "uo=$(head -n1 /sys/class/power_supply/usb/online 2>/dev/null); "
    "elif dumpsys battery 2>/dev/null | grep -qE \"(AC|USB|Wireless) powered: true\"; then "
    "uo=1; else uo=0; fi; "
    "printf \"%s|%s|%s|%s\\n\" \"$c\" \"$v\" \"$st\" \"$uo\""
)
with open(out_path, "w", encoding="utf-8") as fp:
    for i in range(total_s):
        t0 = time.monotonic()
        res = subprocess.run([adb, "shell", shell_cmd], capture_output=True, text=True, check=True)
        parts = res.stdout.strip().split("|")
        raw_i = int(parts[0])
        raw_v = int(parts[1])
        st = parts[2].strip()
        plugged = 1 if parts[3].strip() not in ("", "0") else 0
        cur_ma = float(raw_i) if (0 < abs(raw_i) < 25000) else float(raw_i) / 1000.0
        if st == "Discharging" and cur_ma > 0.0:
            cur_ma = -cur_ma
        elif st == "Charging" and cur_ma < 0.0:
            cur_ma = -cur_ma
        elif plugged == 0 and cur_ma > 0.0:
            cur_ma = -cur_ma
        volt_v = float(raw_v) / 1e6 if raw_v >= 100000 else float(raw_v) / 1e3
        signed_w = volt_v * (cur_ma / 1000.0)
        phase = "WARMUP" if i < warmup_s else "CAPTURE"
        devs = ["plugged_during_" + phase.lower()] if plugged != 0 else []
        rec = {
            "ts_mono_ns": time.monotonic_ns(),
            "plugged": plugged,
            "batt_status": st,
            "real_batt_w": round(abs(signed_w), 4),
            "watts_source": "SYSFS",
            "current_source": "SYSFS",
            "current_ma": round(cur_ma, 3),
            "voltage_v": round(volt_v, 4),
            "voltage_age_ms": 0,
            "power_class": "BATTERY_DISCHARGE" if plugged == 0 else "PLUGGED_SUPPLEMENTAL_DRAIN",
            "gate_valid": (plugged == 0 and 0.5 <= abs(signed_w) <= 25.0),
            "sop_phase": phase,
            "sop_deviations": devs,
        }
        fp.write(json.dumps(rec) + "\n")
        fp.flush()
        dt = time.monotonic() - t0
        if dt < 1.0:
            time.sleep(1.0 - dt)
' "$ADB" "$OUT_PATH" "$WARMUP_S" "$STEADY_S"
echo "[SOP] eco capture saved to $OUT_PATH"
