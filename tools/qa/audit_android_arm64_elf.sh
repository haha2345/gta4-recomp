#!/usr/bin/env bash
# tools/qa/audit_android_arm64_elf.sh
#
# Dual-audits stripped lib/arm64-v8a/libgta4recomp.so inside a built Y700 APK
# (or direct .so) together with its matching unstripped symbols/libgta4recomp.so:
#   1. Stripped .so:
#      - tools/qa/check_y700_arm64_isa.sh (sve==0, mops==0, cssc==0)
#      - llvm-nm -D --defined-only (bionic_collisions==0)
#      - llvm-nm -D -u (unresolved_weak_L_syms==0)
#      - llvm-readelf -n (build_id_present==true, GNU --build-id=sha1 hex)
#   2. Unstripped symbols/libgta4recomp.so:
#      - Exact GNU build-id match against stripped APK .so
#      - llvm-nm --defined-only real symbol counts:
#          aot_orig_count == 120 (including L_012AC1E0_orig)
#          crt_runtime_overrides == 5
#          rage_fixes_hooks == 18
#
# Also supports `--build-all` (Phase B MB.5.1):
#   a. Rebuilds build/android_arm64/libgta4_lifted_arm64.a
#   b. Builds signed build/android_arm64/gta4-recomp-y700.apk + symbols/libgta4recomp.so
#   c. Rebuilds macOS lifted archive (if stale) + smoke_test, gta4_host, gta4_neon_override_test
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck disable=SC1090
source "$REPO_ROOT/tools/android/_env.sh"

BUILD_ALL=0
INPUT_PATH=""
SYMBOLS_PATH=""
JSON_OUT=""

usage() {
    cat <<EOF
Usage:
  $(basename "$0") --build-all [--symbols <path>] [--json <out.json>]
  $(basename "$0") <path.apk|libgta4recomp.so> [--symbols <path>] [--json <out.json>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-all)
            BUILD_ALL=1
            shift
            ;;
        --symbols)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --symbols requires a file path" >&2
                exit 2
            fi
            SYMBOLS_PATH="$2"
            shift 2
            ;;
        --json)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --json requires an output path" >&2
                exit 2
            fi
            JSON_OUT="$2"
            shift 2
            ;;
        -h|--help)
            usage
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

MACOS_TARGETS_REBUILT=0
if [[ "$BUILD_ALL" -eq 1 ]]; then
    echo "=== [MB.5.1 1/3] Rebuilding Android ARM64 lifted archive (android-35) ==="
    bash "$REPO_ROOT/tools/android/build_android_arm64.sh"

    echo ""
    echo "=== [MB.5.1 2/3] Building signed Y700 APK + archived unstripped symbols ==="
    DEFAULT_EXT_KS="$HOME/.gta4recomp/keystore/gta4_y700_local.jks"
    if [[ -z "${GTA4_KEYSTORE_PATH:-}" && "${GTA4_DISABLE_KEYCHAIN:-0}" != "1" && -f "$DEFAULT_EXT_KS" ]]; then
        export GTA4_KEYSTORE_PATH="$DEFAULT_EXT_KS"
    fi
    bash "$REPO_ROOT/tools/android/build_apk.sh"

    echo ""
    echo "=== [MB.5.1 3/3] Rebuilding macOS lifted archive (if stale) + host/lifted targets ==="
    MAC_ARCHIVE="$REPO_ROOT/build/macos_arm64/libgta4_lifted_macos_arm64.a"
    MAC_HOST_DIR="$REPO_ROOT/build/macos_host"
    MAC_LIFTED_STALE=0
    if [[ ! -f "$MAC_ARCHIVE" ]]; then
        MAC_LIFTED_STALE=1
    elif [[ -n "$(find "$REPO_ROOT/generated/chunks" "$REPO_ROOT/runtime/core" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$MAC_ARCHIVE" -print -quit 2>/dev/null)" ]]; then
        MAC_LIFTED_STALE=1
    fi

    MAC_PGO_MODE="OFF"
    MAC_PROFDATA="$REPO_ROOT/build/pgo/gta4_m4.profdata"
    if [[ -f "$MAC_HOST_DIR/CMakeCache.txt" ]] && grep -q '^GTA4_PGO_MODE:STRING=USE$' "$MAC_HOST_DIR/CMakeCache.txt"; then
        if [[ -f "$MAC_PROFDATA" ]]; then
            MAC_PGO_MODE="USE"
        fi
    fi

    if [[ "$MAC_LIFTED_STALE" -eq 1 ]]; then
        echo "[INFO] macOS lifted archive is missing or stale; running build_macos.sh --lifted-only (PGO=$MAC_PGO_MODE)..."
        if [[ "$MAC_PGO_MODE" == "USE" ]]; then
            bash "$REPO_ROOT/tools/macos/build_macos.sh" --lifted-only --pgo-use="$MAC_PROFDATA"
        else
            bash "$REPO_ROOT/tools/macos/build_macos.sh" --lifted-only
        fi
    else
        echo "[INFO] macOS lifted archive is up-to-date: $MAC_ARCHIVE"
    fi

    BREW_PREFIX="${GTA4_BREW_PREFIX:-/opt/homebrew}"
    export PKG_CONFIG_PATH="${BREW_PREFIX}/lib/pkgconfig:${BREW_PREFIX}/opt/sdl2/lib/pkgconfig:${BREW_PREFIX}/opt/ffmpeg/lib/pkgconfig:${BREW_PREFIX}/opt/openal-soft/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
    if [[ ! -f "$MAC_HOST_DIR/build.ninja" && ! -f "$MAC_HOST_DIR/Makefile" ]]; then
        cmake -G Ninja \
            -S "$REPO_ROOT" \
            -B "$MAC_HOST_DIR" \
            -DCMAKE_BUILD_TYPE=Release \
            -DGTA4_BUILD_HOST_PC=ON \
            -DGTA4_LINK_LIFTED=ON \
            -DGTA4_ENABLE_DXVK=ON \
            -DGTA4_PGO_MODE="$MAC_PGO_MODE" \
            -DGTA4_PGO_PROFDATA="$MAC_PROFDATA" \
            -DGTA4_LIFTED_ARCHIVE="$MAC_ARCHIVE"
    fi
    cmake --build "$MAC_HOST_DIR" --target smoke_test gta4_host gta4_neon_override_test -j "$GTA4_JOBS"
    MACOS_TARGETS_REBUILT=1

    if [[ -z "$INPUT_PATH" ]]; then
        INPUT_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700.apk"
    fi
    if [[ -z "$SYMBOLS_PATH" ]]; then
        SYMBOLS_PATH="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp.so"
    fi
    echo ""
fi

if [[ -z "$INPUT_PATH" ]]; then
    echo "[ERROR] Missing APK or .so input path (or pass --build-all)." >&2
    exit 2
fi

if [[ ! -f "$INPUT_PATH" ]]; then
    echo "[ERROR] Input file not found: $INPUT_PATH" >&2
    exit 1
fi

NM_BIN="${NDK_TOOLCHAIN_BIN:-}/llvm-nm"
READELF_BIN="${NDK_TOOLCHAIN_BIN:-}/llvm-readelf"
if [[ ! -x "$NM_BIN" ]]; then
    echo "[ERROR] NDK llvm-nm not executable: $NM_BIN" >&2
    exit 2
fi
if [[ ! -x "$READELF_BIN" ]]; then
    echo "[ERROR] NDK llvm-readelf not executable: $READELF_BIN" >&2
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

if [[ -z "$SYMBOLS_PATH" ]]; then
    CAND_ADJ_SYMS="$(dirname "$INPUT_PATH")/symbols/libgta4recomp.so"
    if [[ -f "$CAND_ADJ_SYMS" ]]; then
        SYMBOLS_PATH="$CAND_ADJ_SYMS"
    elif [[ "$INPUT_KIND" == "so" ]]; then
        SYMBOLS_PATH="$INPUT_PATH"
    else
        SYMBOLS_PATH="$CAND_ADJ_SYMS"
    fi
fi

SO_BYTES="$(stat -f '%z' "$TARGET_SO")"

# 1. Stripped .so ISA audit (SVE/MOPS/CSSC == 0)
set +e
ISA_OUT="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$TARGET_SO" 2>&1)"
ISA_RC=$?
set -e

# 2. Stripped .so dynamic defined/undefined symbols & ELF notes
NM_DYN_DEF="$TMP_DIR/dyn_defined_syms.txt"
NM_DYN_UND="$TMP_DIR/dyn_undef_syms.txt"
NOTES_STRIPPED="$TMP_DIR/notes_stripped.txt"
"$NM_BIN" -D --defined-only "$TARGET_SO" > "$NM_DYN_DEF"
"$NM_BIN" -D -u "$TARGET_SO" > "$NM_DYN_UND"
"$READELF_BIN" -n "$TARGET_SO" > "$NOTES_STRIPPED"

# 3. Unstripped symbols/libgta4recomp.so static symbols & ELF notes
NM_SYM_DEF="$TMP_DIR/sym_defined_syms.txt"
NM_SYM_UND="$TMP_DIR/sym_undef_syms.txt"
NOTES_SYMBOLS="$TMP_DIR/notes_symbols.txt"
SYMBOLS_EXISTS=0
SYMBOLS_BYTES=0
if [[ -n "$SYMBOLS_PATH" && -f "$SYMBOLS_PATH" ]]; then
    SYMBOLS_EXISTS=1
    SYMBOLS_BYTES="$(stat -f '%z' "$SYMBOLS_PATH")"
    "$NM_BIN" --defined-only "$SYMBOLS_PATH" > "$NM_SYM_DEF" 2>/dev/null || : > "$NM_SYM_DEF"
    "$NM_BIN" -u "$SYMBOLS_PATH" > "$NM_SYM_UND" 2>/dev/null || : > "$NM_SYM_UND"
    "$READELF_BIN" -n "$SYMBOLS_PATH" > "$NOTES_SYMBOLS" 2>/dev/null || : > "$NOTES_SYMBOLS"
else
    : > "$NM_SYM_DEF"
    : > "$NM_SYM_UND"
    : > "$NOTES_SYMBOLS"
fi

python3 - \
    "$INPUT_PATH" "$INPUT_KIND" "$SO_BYTES" \
    "$ISA_RC" "$ISA_OUT" \
    "$NM_DYN_DEF" "$NM_DYN_UND" "$NOTES_STRIPPED" \
    "$SYMBOLS_PATH" "$SYMBOLS_EXISTS" "$SYMBOLS_BYTES" \
    "$NM_SYM_DEF" "$NM_SYM_UND" "$NOTES_SYMBOLS" \
    "$BUILD_ALL" "$MACOS_TARGETS_REBUILT" "$JSON_OUT" <<'PYEOF'
import json
import pathlib
import re
import sys

(
    input_path,
    input_kind,
    so_bytes_s,
    isa_rc_s,
    isa_out,
    nm_dyn_def_path,
    nm_dyn_und_path,
    notes_stripped_path,
    symbols_path,
    symbols_exists_s,
    symbols_bytes_s,
    nm_sym_def_path,
    nm_sym_und_path,
    notes_symbols_path,
    build_all_s,
    macos_rebuilt_s,
    json_out,
) = sys.argv[1:18]

so_bytes = int(so_bytes_s)
isa_rc = int(isa_rc_s)
symbols_exists = int(symbols_exists_s) == 1
symbols_bytes = int(symbols_bytes_s)
build_all = int(build_all_s) == 1
macos_rebuilt = int(macos_rebuilt_s) == 1

m_isa = re.search(r"SVE=(\d+)\s+MOPS=(\d+)\s+CSSC=(\d+)", isa_out)
if m_isa:
    sve, mops, cssc = int(m_isa.group(1)), int(m_isa.group(2)), int(m_isa.group(3))
else:
    sve, mops, cssc = -1, -1, -1

m_insns = re.search(r"insns=(\d+)", isa_out)
insn_count = int(m_insns.group(1)) if m_insns else 0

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

EXPECTED_CRT_OVERRIDES = {
    "gta4_crt_native_memmove",
    "gta4_crt_native_memset",
    "gta4_crt_strlen_override",
    "gta4_crt_strcmp_override",
    "gta4_crt_qsort_override",
}

EXPECTED_RAGE_FIXES_HOOKS = {
    "override_IS_BUTTON_JUST_PRESSED",
    "override_IS_CONTROL_JUST_PRESSED",
    "override_CBike_ProcessPhysics",
    "override_CCamScripted_Process",
    "override_CCamFinal_ProcessVirtual",
    "override_CCamFpsWeapon_Process",
    "override_CCamAimWeapon_Process",
    "override_CObject_ProcessControl",
    "override_CObject_ProcessPhysics",
    "override_GET_MOUSE_INPUT",
    "override_GET_POSITION_OF_ANALOGUE_STICKS",
    "override_DRAW_SPRITE",
    "override_DRAW_SPRITE_WITH_UV",
    "override_CViewportMobilePhone_ResetWindow",
    "override_CMenuManager_RenderMenuMain",
    "override_CMenuManager_RenderMenuOverlay",
    "override_CMenuManager_RenderHelperQueued",
    "override_CMenuManager_DrawHelperText",
}


def parse_nm_lines(path_str: str):
    entries = []
    text = pathlib.Path(path_str).read_text(encoding="utf-8", errors="ignore")
    for raw in text.splitlines():
        parts = raw.split()
        if not parts:
            continue
        # Undefined lines: "U sym" or "w sym"; Defined lines: "<addr> <type> <sym>"
        if len(parts) == 2 and len(parts[0]) == 1:
            entries.append((parts[0], parts[1]))
        elif len(parts) >= 3 and len(parts[1]) == 1:
            entries.append((parts[1], parts[2]))
    return entries


def extract_build_id_and_api(notes_path_str: str):
    notes = pathlib.Path(notes_path_str).read_text(encoding="utf-8", errors="ignore")
    m_bid = re.search(r"Build ID:\s*([0-9a-fA-F]{16,})", notes)
    build_id = m_bid.group(1).lower() if m_bid else ""

    api_level = None
    # Parse either explicit "API level: 35" or NT_ANDROID_TYPE_IDENT hex description data
    m_api = re.search(r"API level:\s*(\d+)", notes)
    if m_api:
        api_level = int(m_api.group(1))
    else:
        m_ident = re.search(
            r"NT_ANDROID_TYPE_IDENT.*?description data:\s*([0-9a-fA-F]{2})\s+([0-9a-fA-F]{2})\s+([0-9a-fA-F]{2})\s+([0-9a-fA-F]{2})",
            notes,
            flags=re.S,
        )
        if m_ident:
            b0, b1, b2, b3 = (int(m_ident.group(i), 16) for i in range(1, 5))
            api_level = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)
    return build_id, api_level


# 1. Dynamic defined symbols on stripped .so -> Bionic collision check
collisions = []
defined_dyn_count = 0
for sym_type, sym_name in parse_nm_lines(nm_dyn_def_path):
    defined_dyn_count += 1
    base_sym = sym_name.split("@", 1)[0]
    if sym_type in ("T", "D", "B", "R") and base_sym in BIONIC_FORBIDDEN:
        collisions.append(f"{sym_type}:{base_sym}")

# 2. Dynamic + static undefined/weak guest L_* symbol check
l_sym_re = re.compile(r"^_?L_[0-9A-Fa-f]+(?:_orig)?$")
unresolved_L_set = set()
for sym_type, sym_name in parse_nm_lines(nm_dyn_und_path):
    base_sym = sym_name.split("@", 1)[0]
    if l_sym_re.match(base_sym):
        unresolved_L_set.add(f"dynsym:{sym_type}:{base_sym}")
for sym_type, sym_name in parse_nm_lines(nm_sym_und_path):
    base_sym = sym_name.split("@", 1)[0]
    if l_sym_re.match(base_sym):
        unresolved_L_set.add(f"symtab:{sym_type}:{base_sym}")
unresolved_L_list = sorted(unresolved_L_set)

# 3. GNU build-id & Android API note verification
stripped_build_id, android_ident_api = extract_build_id_and_api(notes_stripped_path)
symbols_build_id, symbols_ident_api = extract_build_id_and_api(notes_symbols_path)
build_id_present = bool(stripped_build_id)
build_id_match = bool(
    symbols_exists
    and stripped_build_id
    and symbols_build_id
    and stripped_build_id == symbols_build_id
)

# 4. Unstripped symbol table real measurements (120 _orig, 5 CRT, 18 RAGE fixes hooks)
orig_re = re.compile(r"^_?(L_[0-9A-Fa-f]{8}_orig)(?:\.llvm\.\d+)?$")
rage_hook_mangled_re = re.compile(r"^_?_ZL\d+(override_[A-Za-z0-9_]+)P3CPU(?:\.llvm\.\d+)?$")
rage_hook_plain_re = re.compile(r"^_?(override_[A-Za-z0-9_]+)(?:\.llvm\.\d+)?$")

aot_orig_syms = set()
found_crt_overrides = set()
found_rage_hooks = set()
defined_static_count = 0

for sym_type, sym_name in parse_nm_lines(nm_sym_def_path):
    defined_static_count += 1
    if sym_type not in ("T", "t", "W", "w"):
        continue
    base_no_llvm = sym_name.split(".llvm.", 1)[0]
    clean_name = base_no_llvm[1:] if base_no_llvm.startswith("_gta4_") else base_no_llvm
    m_orig = orig_re.match(sym_name)
    if m_orig:
        aot_orig_syms.add(m_orig.group(1))
        continue
    if clean_name in EXPECTED_CRT_OVERRIDES:
        found_crt_overrides.add(clean_name)
        continue
    m_hook = rage_hook_mangled_re.match(sym_name) or rage_hook_plain_re.match(sym_name)
    if m_hook and m_hook.group(1) in EXPECTED_RAGE_FIXES_HOOKS:
        found_rage_hooks.add(m_hook.group(1))

has_012ac1e0_orig = "L_012AC1E0_orig" in aot_orig_syms
missing_crt = sorted(EXPECTED_CRT_OVERRIDES - found_crt_overrides)
missing_rage_hooks = sorted(EXPECTED_RAGE_FIXES_HOOKS - found_rage_hooks)

passed = (
    isa_rc == 0
    and sve == 0
    and mops == 0
    and cssc == 0
    and len(collisions) == 0
    and len(unresolved_L_list) == 0
    and build_id_present
    and symbols_exists
    and build_id_match
    and len(aot_orig_syms) == 120
    and has_012ac1e0_orig
    and len(found_crt_overrides) == 5
    and len(found_rage_hooks) == 18
)

report = {
    "schema_version": "2.1.0",
    "build_all": build_all,
    "macos_targets_rebuilt": macos_rebuilt,
    "input": input_path,
    "input_kind": input_kind,
    "so_member": "lib/arm64-v8a/libgta4recomp.so" if input_kind == "apk" else pathlib.Path(input_path).name,
    "so_bytes": so_bytes,
    "symbols_path": symbols_path,
    "symbols_exists": symbols_exists,
    "symbols_bytes": symbols_bytes,
    "android_ident_api": android_ident_api if android_ident_api is not None else symbols_ident_api,
    "build_id_present": build_id_present,
    "build_id": stripped_build_id,
    "symbols_build_id": symbols_build_id,
    "build_id_match": build_id_match,
    "isa_script": "tools/qa/check_y700_arm64_isa.sh",
    "isa_exit_code": isa_rc,
    "isa_output": isa_out.strip(),
    "insn_count": insn_count,
    "sve": sve,
    "mops": mops,
    "cssc": cssc,
    "defined_dynamic_symbols": defined_dyn_count,
    "defined_static_symbols": defined_static_count,
    "bionic_collisions": len(collisions),
    "bionic_collision_symbols": collisions,
    "unresolved_weak_L_syms": len(unresolved_L_list),
    "unresolved_weak_L_symbols": unresolved_L_list,
    "aot_orig_count": len(aot_orig_syms),
    "has_L_012AC1E0_orig": has_012ac1e0_orig,
    "crt_runtime_overrides": len(found_crt_overrides),
    "crt_runtime_override_symbols": sorted(found_crt_overrides),
    "missing_crt_runtime_overrides": missing_crt,
    "rage_fixes_hooks": len(found_rage_hooks),
    "rage_fixes_hook_symbols": sorted(found_rage_hooks),
    "missing_rage_fixes_hooks": missing_rage_hooks,
    "pass": passed,
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out:
    out_p = pathlib.Path(json_out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[ELF-AUDIT] sve={sve} mops={mops} cssc={cssc} "
    f"bionic_collisions={len(collisions)} unresolved_weak_L_syms={len(unresolved_L_list)} "
    f"aot_orig_count={len(aot_orig_syms)} crt={len(found_crt_overrides)} "
    f"rage_fixes={len(found_rage_hooks)} build_id={stripped_build_id or 'MISSING'} "
    f"build_id_match={build_id_match} api={report['android_ident_api']} pass={passed}"
)
if not passed:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
