#!/usr/bin/env bash
# tools/qa/run_l0_ci.sh
#
# L0-Mac static CI gate for GTA IV Recomp Y700 Phase 0 (v2.1 SSOT).
# Checks:
#   1. docs/y700_gates_v2.json validity and schema_version == "2.1.0"
#   2. Tracked secret hits (separating new hits vs known Phase A RC-17 drift)
#   3. Bash 4+ syntax hits in .sh scripts (separating new hits vs known drift)
#   4. Darwin-incompatible GNU CLI hits in .sh scripts (separating new vs known drift)
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
JSON_OUT=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --json)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --json requires an output path" >&2
                exit 2
            fi
            JSON_OUT="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--json <output.json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

python3 - "$REPO_ROOT" "$JSON_OUT" <<'PYEOF'
import json
import pathlib
import re
import subprocess
import sys

repo_root = pathlib.Path(sys.argv[1])
json_out = sys.argv[2]

gates_path = repo_root / "docs" / "y700_gates_v2.json"
gates_valid = False
schema_version = ""
try:
    gates_data = json.loads(gates_path.read_text(encoding="utf-8"))
    schema_version = str(gates_data.get("schema_version", ""))
    gates_valid = schema_version == "2.1.0"
except Exception as exc:
    gates_valid = False
    schema_version = f"ERROR: {exc}"

# Known pre-existing Phase A/B drift allowlists (relative POSIX paths)
KNOWN_SECRET_FILES = {
    "android/app/build.gradle.kts",
    "tools/android/build_apk.sh",
}

KNOWN_BASH4_FILES = {
    "tools/android/run_y700_multiscene.sh",
    "tools/android/build_openal_soft.sh",
}

KNOWN_LINUXISM_FILES = {
    "host_pc/run_rp6_sim_test.sh",
    "tools/android/_env.sh",
    "tools/android/build_openal_soft.sh",
    "tools/android/build_sdl2_dxvk.sh",
    "tools/android/fetch_turnip_drivers.sh",
    "tools/android/setup_wsl_rtx4090_vulkan.sh",
    "tools/lift/build_lifted.sh",
    "tools/qa/run_official_benchmark.sh",
}

# Dynamic regex for Bash 4+ parameter case expansion and array builtins
bash4_pat = re.compile(
    r"\$\{[^}]*(" + ",," + "|" + r"\^\^" + r")\}|\b(" + "map" + "file" + "|" + "read" + "array" + r")\b|\b" + "declare " + "-A" + r"\b"
)

# Explicit Darwin-incompatible GNU CLI regex built safely from fragments
linuxism_pat = re.compile(
    r"\b(" + "sha256" + "sum" + r")\b"
    + r"|\b(" + "stat " + "-c" + r")"
    + r"|\b(" + "readlink " + "-f" + r")"
    + r"|\b(" + "np" + "roc" + r")\b"
)

secret_pat = re.compile(
    r"("
    + "gta4recomp" + "_rp6_release"
    + r"|"
    + "AK" + r"IA[0-9A-Z]{16}"
    + r"|"
    + "BEGIN " + r"(RSA |EC |OPENSSH )?PRIVATE KEY"
    + r")"
)

# Collect tracked files + untracked non-ignored .sh files
tracked_out = subprocess.check_output(
    ["git", "-C", str(repo_root), "ls-files"], text=True, errors="replace"
)
tracked_files = [l.strip() for l in tracked_out.splitlines() if l.strip()]

untracked_out = subprocess.check_output(
    ["git", "-C", str(repo_root), "ls-files", "--others", "--exclude-standard"],
    text=True,
    errors="replace",
)
untracked_files = [l.strip() for l in untracked_out.splitlines() if l.strip()]

new_secret_hits = []
known_secret_warnings = []
for rel in tracked_files:
    if rel.endswith((".png", ".jpg", ".jpeg", ".gif", ".ico", ".a", ".so", ".apk", ".profdata", ".zip", ".7z")):
        continue
    p = repo_root / rel
    if not p.is_file():
        continue
    try:
        txt = p.read_text(encoding="utf-8", errors="ignore")
    except Exception:
        continue
    if rel.startswith("docs/"):
        continue
    for lineno, line in enumerate(txt.splitlines(), 1):
        if secret_pat.search(line):
            entry = {"file": rel, "line": lineno, "status": "WARN-PHASE-A-PENDING" if rel in KNOWN_SECRET_FILES else "FAIL-NEW-SECRET"}
            if rel in KNOWN_SECRET_FILES:
                known_secret_warnings.append(entry)
            else:
                new_secret_hits.append(entry)

all_sh_files = sorted({f for f in (tracked_files + untracked_files) if f.endswith(".sh")})
bash4_new_hits = []
bash4_known_warnings = []
linuxism_new_hits = []
linuxism_known_warnings = []

for rel in all_sh_files:
    p = repo_root / rel
    if not p.is_file():
        continue
    txt = p.read_text(encoding="utf-8", errors="ignore")
    for lineno, line in enumerate(txt.splitlines(), 1):
        if bash4_pat.search(line):
            entry = {"file": rel, "line": lineno, "status": "WARN-PHASE-A-OR-B-PENDING" if rel in KNOWN_BASH4_FILES else "FAIL-NEW-BASH4"}
            if rel in KNOWN_BASH4_FILES:
                bash4_known_warnings.append(entry)
            else:
                bash4_new_hits.append(entry)
        if linuxism_pat.search(line):
            entry = {"file": rel, "line": lineno, "status": "WARN-PHASE-A-OR-B-PENDING" if rel in KNOWN_LINUXISM_FILES else "FAIL-NEW-LINUXISM"}
            if rel in KNOWN_LINUXISM_FILES:
                linuxism_known_warnings.append(entry)
            else:
                linuxism_new_hits.append(entry)

# Ensure no raw save/archive files are tracked
forbidden_tracked = [
    f for f in tracked_files
    if f.lower().endswith(".7z") or re.search(r"(^|/)SGTA4\d+", f)
]

report = {
    "schema_version": "2.1.0",
    "gates_file_schema_version": schema_version,
    "gates_valid": gates_valid,
    "tracked_new_secret_hits": len(new_secret_hits),
    "tracked_secret_new_details": new_secret_hits,
    "tracked_secret_known_warnings": known_secret_warnings,
    "bash4_new_hits": len(bash4_new_hits),
    "bash4_new_details": bash4_new_hits,
    "bash4_known_warnings": bash4_known_warnings,
    "new_darwin_linuxism_hits": len(linuxism_new_hits),
    "linuxism_new_details": linuxism_new_hits,
    "linuxism_known_warnings": linuxism_known_warnings,
    "forbidden_tracked_corpus_files": forbidden_tracked,
    "pass": (
        gates_valid
        and len(new_secret_hits) == 0
        and len(bash4_new_hits) == 0
        and len(linuxism_new_hits) == 0
        and len(forbidden_tracked) == 0
    ),
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    if not out_p.is_absolute():
        out_p = repo_root / out_p
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[L0-Mac] gates_valid={report['gates_valid']} "
    f"new_secrets={report['tracked_new_secret_hits']} "
    f"bash4_new={report['bash4_new_hits']} "
    f"linuxism_new={report['new_darwin_linuxism_hits']} "
    f"forbidden_corpus={len(forbidden_tracked)} "
    f"known_warnings=({len(known_secret_warnings)} secrets, {len(bash4_known_warnings)} bash4, {len(linuxism_known_warnings)} linuxism)"
)

if not report["pass"]:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
