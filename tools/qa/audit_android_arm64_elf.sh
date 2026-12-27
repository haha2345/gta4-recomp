#!/usr/bin/env bash
# tools/qa/audit_android_arm64_elf.sh
#
# Audits lib/arm64-v8a/libgta4recomp.so inside a built Y700 APK (or direct .so):
#   1. Invokes tools/qa/check_y700_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0)
#   2. Runs NDK llvm-nm -D --defined-only to verify 0 Bionic libc/libm symbol collisions
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck disable=SC1090
source "$REPO_ROOT/tools/android/_env.sh"

INPUT_PATH=""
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
            echo "Usage: $(basename "$0") <path.apk|libgta4recomp.so> [--json <out.json>]"
            exit 0
            ;;
        *)
            if [[ -z "$INPUT_PATH" ]]; then
                INPUT_PATH="$1"
            else
                echo "[ERROR] Unexpected argument: $1" >&2
                exit 2
            fi
            shift
            ;;
    esac
done

if [[ -z "$INPUT_PATH" ]]; then
    echo "[ERROR] Missing APK or .so input path." >&2
    exit 2
fi

if [[ ! -f "$INPUT_PATH" ]]; then
    echo "[ERROR] Input file not found: $INPUT_PATH" >&2
    exit 1
fi

NM_BIN="${NDK_TOOLCHAIN_BIN:-}/llvm-nm"
if [[ ! -x "$NM_BIN" ]]; then
    echo "[ERROR] NDK llvm-nm not executable: $NM_BIN" >&2
    exit 2
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

TARGET_SO=""
INPUT_KIND="so"
case "$INPUT_PATH" in
    *.apk|*.APK)
        INPUT_KIND="apk"
        TARGET_SO="$TMP_DIR/libgta4recomp.so"
        python3 - "$INPUT_PATH" "$TARGET_SO" <<'PYEOF'
import sys, zipfile
apk_path, out_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(apk_path, "r") as zf:
    member = "lib/arm64-v8a/libgta4recomp.so"
    if member not in zf.namelist():
        raise SystemExit(f"[ERROR] Missing {member} in {apk_path}")
    with zf.open(member) as src, open(out_path, "wb") as dst:
        dst.write(src.read())
PYEOF
        ;;
    *)
        TARGET_SO="$INPUT_PATH"
        ;;
esac

SO_BYTES="$(stat -f '%z' "$TARGET_SO")"

# Invoke repo ISA audit script
set +e
ISA_OUT="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$TARGET_SO" 2>&1)"
ISA_RC=$?
set -e

NM_TMP="$TMP_DIR/defined_syms.txt"
"$NM_BIN" -D --defined-only "$TARGET_SO" > "$NM_TMP"

python3 - "$INPUT_PATH" "$INPUT_KIND" "$SO_BYTES" "$ISA_RC" "$ISA_OUT" "$NM_TMP" "$JSON_OUT" <<'PYEOF'
import json
import pathlib
import re
import sys

input_path, input_kind, so_bytes_s, isa_rc_s, isa_out, nm_path, json_out = sys.argv[1:8]
so_bytes = int(so_bytes_s)
isa_rc = int(isa_rc_s)

m = re.search(r"SVE=(\d+)\s+MOPS=(\d+)\s+CSSC=(\d+)", isa_out)
if m:
    sve, mops, cssc = int(m.group(1)), int(m.group(2)), int(m.group(3))
else:
    sve, mops, cssc = -1, -1, -1

# Core Bionic libc/libpthread/libdl symbol names that a guest game library must never hijack
BIONIC_FORBIDDEN = {
    "malloc", "calloc", "realloc", "free", "posix_memalign", "aligned_alloc",
    "memcpy", "memmove", "memset", "memcmp",
    "strlen", "strcmp", "strncmp", "strcpy", "strncpy", "strcat", "strncat",
    "fopen", "fclose", "fread", "fwrite", "fseek", "ftell", "fflush",
    "open", "close", "read", "write", "lseek", "stat", "fstat", "unlink",
    "mmap", "munmap", "mprotect",
    "pthread_create", "pthread_join", "pthread_detach",
    "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_mutex_init",
    "dlopen", "dlsym", "dlclose", "dlerror",
    "exit", "_exit", "abort",
    "printf", "fprintf", "sprintf", "snprintf", "vprintf", "vfprintf",
    "socket", "connect", "bind", "listen", "accept", "recv", "send",
}

collisions = []
defined_count = 0
for line in pathlib.Path(nm_path).read_text(encoding="utf-8", errors="ignore").splitlines():
    parts = line.split()
    if len(parts) >= 3:
        sym_type = parts[1]
        sym_name = parts[2]
        defined_count += 1
        # Ignore weak (W/V) compiler/STL helpers; flag strong (T/D/B/R) collisions
        if sym_type in ("T", "D", "B", "R") and sym_name in BIONIC_FORBIDDEN:
            collisions.append(f"{sym_type}:{sym_name}")

report = {
    "schema_version": "2.1.0",
    "input": input_path,
    "input_kind": input_kind,
    "so_member": "lib/arm64-v8a/libgta4recomp.so" if input_kind == "apk" else pathlib.Path(input_path).name,
    "so_bytes": so_bytes,
    "isa_script": "tools/qa/check_y700_arm64_isa.sh",
    "isa_exit_code": isa_rc,
    "isa_output": isa_out.strip(),
    "sve": sve,
    "mops": mops,
    "cssc": cssc,
    "defined_dynamic_symbols": defined_count,
    "bionic_collisions": len(collisions),
    "bionic_collision_symbols": collisions,
    "pass": (isa_rc == 0 and sve == 0 and mops == 0 and cssc == 0 and len(collisions) == 0),
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[ELF-AUDIT] sve={sve} mops={mops} cssc={cssc} "
    f"bionic_collisions={len(collisions)} so_bytes={so_bytes} pass={report['pass']}"
)
if not report["pass"]:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
