#!/usr/bin/env bash
# tools/android/y700_hil_cooldown_wrapper.sh
#
# Single-device HIL cooldown gate wrapper for Lenovo Legion Y700 Gen 5 (TB323FU).
# Reads measurement_sop.pre_run_cooldown_gate.{batt_c_max,soc_c_max} from docs/y700_gates_v2.json
# and uses tools/android/_env.sh + "$ADB".
#
# Usage:
#   tools/android/y700_hil_cooldown_wrapper.sh --dry-run [--gates docs/y700_gates_v2.json]
#   tools/android/y700_hil_cooldown_wrapper.sh --check-only --gates docs/y700_gates_v2.json --out <report.json>
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck disable=SC1090
source "$REPO_ROOT/tools/android/_env.sh"

DRY_RUN=0
CHECK_ONLY=0
GATES_PATH="$REPO_ROOT/docs/y700_gates_v2.json"
OUT_JSON=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --check-only)
            CHECK_ONLY=1
            shift
            ;;
        --gates)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --gates requires a path" >&2
                exit 2
            fi
            GATES_PATH="$2"
            shift 2
            ;;
        --out)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --out requires a path" >&2
                exit 2
            fi
            OUT_JSON="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--dry-run|--check-only] [--gates <path>] [--out <json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ ! -f "$GATES_PATH" ]]; then
    echo "[ERROR] Gates JSON not found: $GATES_PATH" >&2
    exit 2
fi

THRESHOLDS="$(python3 - "$GATES_PATH" <<'PYEOF'
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
gate = d["measurement_sop"]["pre_run_cooldown_gate"]
print(f"{float(gate['batt_c_max']):.1f} {float(gate['soc_c_max']):.1f}")
PYEOF
)"
read -r BATT_C_MAX SOC_C_MAX <<< "$THRESHOLDS"

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[COOLDOWN] dry-run gates=$GATES_PATH batt_c_max=${BATT_C_MAX} soc_c_max=${SOC_C_MAX}"
    exit 0
fi

# Live device probe (must exit non-zero when no TB323FU is attached)
if [[ -z "${ADB:-}" || ! -x "$ADB" ]]; then
    echo "[ERROR] ADB not executable: ${ADB:-<unset>}" >&2
    exit 1
fi

MODEL="$("$ADB" shell getprop ro.product.model 2>/dev/null | tr -d '\r\n' || true)"
if [[ -z "$MODEL" ]]; then
    echo "[ERROR] No Android device detected via \$ADB ($ADB)" >&2
    exit 1
fi
if [[ "$MODEL" != "TB323FU" ]]; then
    echo "[ERROR] Connected device model '$MODEL' != expected 'TB323FU'" >&2
    exit 1
fi

BATT_RAW="$("$ADB" shell "cat /sys/class/power_supply/battery/temp 2>/dev/null" | tr -d '\r\n' || true)"
SOC_RAW="$("$ADB" shell "for z in /sys/class/thermal/thermal_zone*; do t=\$(cat \$z/type 2>/dev/null); m=\$(cat \$z/mode 2>/dev/null); v=\$(cat \$z/temp 2>/dev/null); echo \"\$t|\$m|\$v\"; done" 2>/dev/null || true)"

python3 - "$MODEL" "$BATT_C_MAX" "$SOC_C_MAX" "$BATT_RAW" "$SOC_RAW" "$OUT_JSON" <<'PYEOF'
import json
import pathlib
import sys

model, batt_max_s, soc_max_s, batt_raw, soc_raw, out_json = sys.argv[1:7]
batt_max = float(batt_max_s)
soc_max = float(soc_max_s)

# Match jni_bridge.cpp DiscoverThermalZonesOnce() filtering
EXCLUDED_SUBSTRS = (
    "pm8550", "lite_tz", "limits", "trip", "hw-trip", "max", "alarm",
    "step", "dcvs", "virtual", "bcl", "llm", "mitig", "cdev", "gov",
    "hyst", "passive", "crit", "hot", "emerg", "tj", "-usr",
)
SOC_SUBSTRS = ("cpuss", "cpu-", "cpullc", "gpuss", "ddr", "nspss", "qmx")

batt_c = None
try:
    if batt_raw.strip():
        v = float(batt_raw.strip())
        batt_c = v / 10.0 if v > 100.0 else v
except ValueError:
    batt_c = None

soc_c = None
for line in soc_raw.splitlines():
    parts = line.split("|")
    if len(parts) == 3:
        ztype, zmode, zval = parts
    elif "=" in line:
        ztype, zval = line.split("=", 1)
        zmode = ""
    else:
        continue
    zl = "".join(ztype.lower().split())
    if not zl or zmode.strip().lower() == "disabled":
        continue
    if any(ex in zl for ex in EXCLUDED_SUBSTRS):
        continue
    if any(k in zl for k in SOC_SUBSTRS):
        try:
            raw_v = int(float(zval.strip()))
            if raw_v >= 88000 and raw_v % 5000 == 0:
                continue
            v = float(raw_v)
            c = v / 1000.0 if v > 200.0 else v
            if 0.0 < c < 150.0 and (soc_c is None or c > soc_c):
                soc_c = c
        except ValueError:
            pass

ok = (
    model == "TB323FU"
    and batt_c is not None
    and soc_c is not None
    and batt_c <= batt_max
    and soc_c <= soc_max
)
report = {
    "schema_version": "2.1.0",
    "model": model,
    "batt_c": round(batt_c, 2) if batt_c is not None else None,
    "batt_c_max": batt_max,
    "soc_c": round(soc_c, 2) if soc_c is not None else None,
    "soc_c_max": soc_max,
    "pass": ok,
}
rendered = json.dumps(report, ensure_ascii=False, indent=2)
if out_json:
    p = pathlib.Path(out_json)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(rendered + "\n", encoding="utf-8")
print(rendered)
if not ok:
    sys.exit(1)
PYEOF
