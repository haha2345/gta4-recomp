#!/usr/bin/env bash
# tools/qa/run_l1_mac.sh
#
# Zero-fake-PASS L0/L1 Mac gate runner wrapper for Phase B (MB.5.2), Phase C (MC.4.2), Phase D (MD.4.2), & Phase E (ME.5.2).
# Executes tools/qa/run_mac_gates.py --levels L0,L1 --phase <B|C|D|E> and optionally
# tools/qa/run_gate_fault_injection.py --phase <B|C|D|E>, emitting a combined JSON
# report matching the active phase registry assertions.
#
# Pure macOS /bin/bash 3.2 & BSD userland compatible.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
PHASE="B"
WITH_FI=0
JSON_OUT=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --phase)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --phase requires B, C, D, or E" >&2
                exit 2
            fi
            PHASE="$2"
            shift 2
            ;;
        --with-fault-injection)
            WITH_FI=1
            shift
            ;;
        --json)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --json requires an output path" >&2
                exit 2
            fi
            JSON_OUT="$2"
            shift 2
            ;;
        --repo-root)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --repo-root requires a directory path" >&2
                exit 2
            fi
            REPO_ROOT="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--phase <B|C|D|E>] [--with-fault-injection] [--repo-root <dir>] [--json <output.json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

case "$PHASE" in
    B|C|D|E) ;;
    *)
        echo "[ERROR] Unsupported --phase '$PHASE' (expected B, C, D, or E)" >&2
        exit 2
        ;;
esac

# shellcheck disable=SC1090
source "$REPO_ROOT/tools/android/_env.sh"

GTA4_GAME_DIR="${GTA4_GAME_DIR:-$REPO_ROOT/../Grand Theft Auto IV-TCE}"
export GTA4_GAME_DIR

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gta4_l1_mac.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

MAC_JSON="$TMP_DIR/mac_gates.json"
FI_JSON="$TMP_DIR/fault_injection.json"

MAC_RC=0
if python3 "$REPO_ROOT/tools/qa/run_mac_gates.py" \
    --levels L0,L1 \
    --phase "$PHASE" \
    --repo-root "$REPO_ROOT" \
    --game-dir "$GTA4_GAME_DIR" \
    --json "$MAC_JSON"; then
    MAC_RC=0
else
    MAC_RC=$?
fi

FI_RC=0
if [[ "$WITH_FI" -eq 1 ]]; then
    if python3 "$REPO_ROOT/tools/qa/run_gate_fault_injection.py" \
        --phase "$PHASE" \
        --json "$FI_JSON"; then
        FI_RC=0
    else
        FI_RC=$?
    fi
fi

python3 - "$MAC_JSON" "$MAC_RC" "$WITH_FI" "$FI_JSON" "$FI_RC" "$JSON_OUT" "$REPO_ROOT" "$PHASE" <<'PYEOF'
import json
import pathlib
import sys

mac_path = pathlib.Path(sys.argv[1])
mac_rc = int(sys.argv[2])
with_fi = int(sys.argv[3]) == 1
fi_path = pathlib.Path(sys.argv[4])
fi_rc = int(sys.argv[5])
json_out = sys.argv[6]
repo_root = pathlib.Path(sys.argv[7]).resolve()
phase = sys.argv[8]

mac_data = json.loads(mac_path.read_text(encoding="utf-8")) if mac_path.is_file() else {}
fi_data = json.loads(fi_path.read_text(encoding="utf-8")) if (with_fi and fi_path.is_file()) else None

l1 = mac_data.get("l1") if isinstance(mac_data.get("l1"), dict) else {}

pending_b_count = int(l1.get("pending_b_count", -1))
smoke_passed = int(l1.get("smoke_passed", 0))
neon_ok = l1.get("neon_override_test_pass") is True
metal_ok = l1.get("metal_host_boot_verify_pass") is True
bolt_ok = l1.get("ndk_llvm_bolt_present") is True
apk_ok = l1.get("apk_packaging_ready") is True

if with_fi and isinstance(fi_data, dict):
    all_caught = fi_data.get("all_caught") is True
    fault_cases_total = int(fi_data.get("total", 0))
    positive_controls_total = int(fi_data.get("positive_controls_total", 0))
    pos_controls_ok = fi_data.get("all_positive_controls_passed") is True
else:
    all_caught = False
    fault_cases_total = 0
    positive_controls_total = 0
    pos_controls_ok = False

if phase == "E":
    min_fi_cases = 75
    min_pos_controls = 12
    milestone = "ME.5.2"
elif phase == "D":
    min_fi_cases = 60
    min_pos_controls = 10
    milestone = "MD.4.2"
elif phase == "C":
    min_fi_cases = 42
    min_pos_controls = 8
    milestone = "MC.4.2"
else:
    min_fi_cases = 34
    min_pos_controls = 7
    milestone = "MB.5.2"

mac_ok = (
    mac_rc == 0
    and mac_data.get("status") == "PASS"
    and pending_b_count == 0
    and neon_ok
    and metal_ok
    and bolt_ok
    and apk_ok
)
fi_ok = (not with_fi) or (
    fi_rc == 0
    and all_caught
    and fault_cases_total >= min_fi_cases
    and positive_controls_total >= min_pos_controls
    and pos_controls_ok
)
overall_pass = mac_ok and fi_ok

report = {
    "schema_version": "2.1.0",
    "milestone": milestone,
    "phase": phase,
    "pass": overall_pass,
    "mac_gates_exit_code": mac_rc,
    "mac_gates_status": mac_data.get("status", "ERROR"),
    "fault_injection_executed": with_fi,
    "fault_injection_exit_code": fi_rc if with_fi else None,
    "all_caught": all_caught,
    "fault_cases_total": fault_cases_total,
    "positive_controls_total": positive_controls_total,
    "positive_controls_passed": pos_controls_ok,
    "pending_b_count": pending_b_count,
    "smoke_passed": smoke_passed,
    "neon_override_test_pass": neon_ok,
    "metal_host_boot_verify_pass": metal_ok,
    "ndk_llvm_bolt_present": bolt_ok,
    "apk_packaging_ready": apk_ok,
    "mac_gates": mac_data,
    "fault_injection": fi_data,
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    if not out_p.is_absolute():
        out_p = repo_root / out_p
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[L1-MAC] phase={phase} pass={overall_pass} mac_rc={mac_rc} smoke={smoke_passed} "
    f"pending_b={pending_b_count} neon={neon_ok} metal={metal_ok} "
    f"bolt={bolt_ok} apk={apk_ok} fi_total={fault_cases_total}/{min_fi_cases} "
    f"pos_total={positive_controls_total}/{min_pos_controls} "
    f"all_caught={all_caught} pos_ok={pos_controls_ok}"
)

if not overall_pass:
    sys.exit(1)
PYEOF
