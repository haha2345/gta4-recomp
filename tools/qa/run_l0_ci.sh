#!/usr/bin/env bash
# tools/qa/run_l0_ci.sh
#
# Hardened L0-Mac static CI gate for GTA IV Recomp Y700 (v2.1 SSOT, zero allowlists).
# Checks:
#   1. docs/y700_gates_v2.json validity and schema_version == "2.1.0"
#   2. Tracked secret hits & forbidden keystore files (.jks/.keystore/.p12/.pfx)
#   3. Bash 4+ syntax hits in .sh scripts
#   4. Darwin-incompatible GNU CLI hits in .sh scripts (skips '# [on-device-toybox]')
#   5. Hardcoded PASS literals in active tools/qa/ gate runners
#   6. THIRD_PARTY_NOTICES.md presence & non-empty check
#   7. build_ffmpeg.sh static GPL/nonfree/version3 flag count (int)
#   8. tools/android/_env.sh 'export ADB=' alias presence
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
JSON_OUT=""
PHASE="A"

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
        --repo-root)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --repo-root requires a directory path" >&2
                exit 2
            fi
            REPO_ROOT="$2"
            shift 2
            ;;
        --phase)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --phase requires 0, A, B, C, D, or E" >&2
                exit 2
            fi
            PHASE="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--repo-root <dir>] [--phase <0|A|B|C|D|E>] [--json <output.json>]"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

case "$PHASE" in
    0|A|B|C|D|E) ;;
    *)
        echo "[ERROR] Unsupported --phase '$PHASE' (expected 0, A, B, C, D, or E)" >&2
        exit 2
        ;;
esac

python3 - "$REPO_ROOT" "$JSON_OUT" "$PHASE" <<'PYEOF'
import json
import os
import pathlib
import re
import subprocess
import sys

repo_root = pathlib.Path(sys.argv[1]).resolve()
json_out = sys.argv[2]
phase = sys.argv[3]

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

# Dynamic regexes assembled from short fragments so tracked run_l0_ci.sh never self-matches.
bash4_pat = re.compile(
    r"\$\{[^}]*(" + ",," + "|" + r"\^\^" + r")\}|\b(" + "map" + "file" + "|" + "read" + "array" + r")\b|\b" + "declare " + "-A" + r"\b"
)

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
    + "gta4" + "_rp6_release" + r"\.jks"
    + r"|"
    + "AK" + r"IA[0-9A-Z]{16}"
    + r"|"
    + "BEGIN " + r"(RSA |EC |OPENSSH )?PRIVATE KEY"
    + r")"
)

hardcoded_pass_pat = re.compile(
    r"("
    + r'"overall' + r'_passed"\s*:\s*(?:True|true)'
    + r"|"
    + r'"gates' + r'_passed"\s*:\s*18\b'
    + r"|"
    + "ALL 84 " + "SMOKE TESTS PASSED"
    + r")"
)

ffmpeg_gpl_pat = re.compile(r"--enable-(?:gpl|nonfree|version3)")

# Collect tracked files + untracked non-ignored files (with fallback if sandbox has no .git)
if (repo_root / ".git").exists():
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
else:
    tracked_files = []
    untracked_files = []
    for dp, dns, fns in os.walk(repo_root):
        dns[:] = [d for d in dns if d != ".git"]
        for fn in fns:
            rel = (pathlib.Path(dp) / fn).relative_to(repo_root).as_posix()
            tracked_files.append(rel)

secret_hits = []
binary_exts = (".png", ".jpg", ".jpeg", ".gif", ".ico", ".a", ".so", ".apk", ".profdata", ".zip", ".7z")
for rel in tracked_files:
    if rel.endswith(binary_exts):
        continue
    if rel.startswith("docs/"):
        continue
    p = repo_root / rel
    if not p.is_file():
        continue
    try:
        txt = p.read_text(encoding="utf-8", errors="ignore")
    except Exception:
        continue
    for lineno, line in enumerate(txt.splitlines(), 1):
        if secret_pat.search(line):
            secret_hits.append({"file": rel, "line": lineno, "status": "FAIL-SECRET"})

all_sh_files = sorted({f for f in (tracked_files + untracked_files) if f.endswith(".sh")})
bash4_hits = []
linuxism_hits = []

for rel in all_sh_files:
    p = repo_root / rel
    if not p.is_file():
        continue
    txt = p.read_text(encoding="utf-8", errors="ignore")
    for lineno, line in enumerate(txt.splitlines(), 1):
        if bash4_pat.search(line):
            bash4_hits.append({"file": rel, "line": lineno, "status": "FAIL-BASH4"})
        if "# [on-device-toybox]" in line:
            continue
        if linuxism_pat.search(line):
            linuxism_hits.append({"file": rel, "line": lineno, "status": "FAIL-LINUXISM"})

# Hardcoded PASS scan across active gate runners in tools/qa/
hardcoded_pass_hits = []
for rel in sorted(set(tracked_files + untracked_files)):
    if not rel.startswith("tools/qa/"):
        continue
    name = pathlib.PurePosixPath(rel).name
    if name in ("run_l0_ci.sh", "run_gate_fault_injection.py") or name.startswith("test_"):
        continue
    if not rel.endswith((".py", ".sh")):
        continue
    p = repo_root / rel
    if not p.is_file():
        continue
    try:
        txt = p.read_text(encoding="utf-8", errors="ignore")
    except Exception:
        continue
    for lineno, line in enumerate(txt.splitlines(), 1):
        if hardcoded_pass_pat.search(line):
            hardcoded_pass_hits.append({"file": rel, "line": lineno, "status": "FAIL-HARDCODED-PASS"})

# Ensure no raw save/archive files or signing keystores are tracked
forbidden_tracked = [
    f for f in tracked_files
    if f.lower().endswith((".7z", ".jks", ".keystore", ".p12", ".pfx"))
    or re.search(r"(^|/)SGTA4\d+", f)
]

notices_path = repo_root / "THIRD_PARTY_NOTICES.md"
third_party_notices_present = bool(notices_path.is_file() and notices_path.stat().st_size > 0)

build_ffmpeg_path = repo_root / "tools" / "android" / "build_ffmpeg.sh"
ffmpeg_gpl_flags = 0
if build_ffmpeg_path.is_file():
    ffmpeg_text = build_ffmpeg_path.read_text(encoding="utf-8", errors="ignore")
    ffmpeg_gpl_flags = int(len(ffmpeg_gpl_pat.findall(ffmpeg_text)))

env_sh_path = repo_root / "tools" / "android" / "_env.sh"
env_sh_adb_alias_present = False
if env_sh_path.is_file():
    env_sh_adb_alias_present = "export ADB=" in env_sh_path.read_text(encoding="utf-8", errors="ignore")

pending_items = [
    {"id": "S00..S35_shards", "status": "PENDING owner=F"},
    {"id": "TBoGT_ge7_shards", "status": "PENDING owner=F"},
    {"id": "golden_baselines", "status": "PENDING owner=F"},
]

passed = (
    gates_valid
    and len(secret_hits) == 0
    and len(bash4_hits) == 0
    and len(linuxism_hits) == 0
    and len(hardcoded_pass_hits) == 0
    and len(forbidden_tracked) == 0
    and third_party_notices_present
    and ffmpeg_gpl_flags == 0
    and env_sh_adb_alias_present
)

report = {
    "schema_version": "2.1.0",
    "phase": phase,
    "gates_file_schema_version": schema_version,
    "gates_valid": gates_valid,
    "tracked_secret_hits": len(secret_hits),
    "tracked_secret_details": secret_hits,
    "tracked_new_secret_hits": len(secret_hits),
    "bash4_syntax_hits": len(bash4_hits),
    "bash4_details": bash4_hits,
    "bash4_new_hits": len(bash4_hits),
    "darwin_linuxism_hits": len(linuxism_hits),
    "linuxism_details": linuxism_hits,
    "new_darwin_linuxism_hits": len(linuxism_hits),
    "hardcoded_pass_hits": len(hardcoded_pass_hits),
    "hardcoded_pass_details": hardcoded_pass_hits,
    "third_party_notices_present": third_party_notices_present,
    "ffmpeg_gpl_flags": ffmpeg_gpl_flags,
    "env_sh_adb_alias_present": env_sh_adb_alias_present,
    "forbidden_tracked_corpus_files": forbidden_tracked,
    "pending_items": pending_items,
    "pass": passed,
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    if not out_p.is_absolute():
        out_p = repo_root / out_p
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[L0-Mac] phase={phase} gates_valid={report['gates_valid']} "
    f"secrets={report['tracked_secret_hits']} "
    f"bash4={report['bash4_syntax_hits']} "
    f"linuxism={report['darwin_linuxism_hits']} "
    f"hardcoded_pass={report['hardcoded_pass_hits']} "
    f"notices={report['third_party_notices_present']} "
    f"ffmpeg_gpl_flags={report['ffmpeg_gpl_flags']} "
    f"env_adb={report['env_sh_adb_alias_present']} "
    f"forbidden={len(forbidden_tracked)}"
)

if not report["pass"]:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
