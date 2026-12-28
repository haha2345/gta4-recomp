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
WITH_VVL_VARIANT=0
PHASE="C"
INPUT_PATH=""
VVL_APK_PATH=""
SYMBOLS_PATH=""
JSON_OUT=""

usage() {
    cat <<EOF
Usage:
  $(basename "$0") [--phase <B|C|D>] --build-all [--with-vvl-variant] [--symbols <path>] [--json <out.json>]
  $(basename "$0") [--phase <B|C|D>] <path.apk|libgta4recomp.so> [--with-vvl-variant] [--vvl-apk <path>] [--symbols <path>] [--json <out.json>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --phase)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --phase requires B, C, or D" >&2
                exit 2
            fi
            PHASE="$2"
            shift 2
            ;;
        --build-all)
            BUILD_ALL=1
            shift
            ;;
        --with-vvl-variant)
            WITH_VVL_VARIANT=1
            shift
            ;;
        --vvl-apk)
            if [[ $# -lt 2 ]]; then
                echo "[ERROR] --vvl-apk requires a file path" >&2
                exit 2
            fi
            VVL_APK_PATH="$2"
            WITH_VVL_VARIANT=1
            shift 2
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

case "$PHASE" in
    B|C|D) ;;
    *)
        echo "[ERROR] Unsupported --phase '$PHASE' (expected B, C, or D)" >&2
        exit 2
        ;;
esac

MACOS_TARGETS_REBUILT=0
if [[ "$BUILD_ALL" -eq 1 ]]; then
    echo "=== [MB.5.1 / MC.4.1 1/3] Checking/Rebuilding Android ARM64 lifted archive (android-35) ==="
    ANDROID_ARCHIVE="$REPO_ROOT/build/android_arm64/libgta4_lifted_arm64.a"
    ANDROID_LIFTED_STALE=0
    if [[ ! -f "$ANDROID_ARCHIVE" ]]; then
        ANDROID_LIFTED_STALE=1
    elif [[ "$REPO_ROOT/tools/android/build_android_arm64.sh" -nt "$ANDROID_ARCHIVE" ]]; then
        ANDROID_LIFTED_STALE=1
    elif [[ -n "$(find "$REPO_ROOT/generated/chunks" "$REPO_ROOT/runtime/core" -maxdepth 1 \( -name 'gta4_*.c' -o -name '*.h' \) -newer "$ANDROID_ARCHIVE" -print -quit 2>/dev/null)" ]]; then
        ANDROID_LIFTED_STALE=1
    fi
    if [[ "$ANDROID_LIFTED_STALE" -eq 1 ]]; then
        bash "$REPO_ROOT/tools/android/build_android_arm64.sh"
    else
        echo "[INFO] Android ARM64 lifted archive is up-to-date: $ANDROID_ARCHIVE"
    fi

    echo ""
    echo "=== [MB.5.1 / MC.4.1 2/3] Building signed Y700 APK(s) + archived unstripped symbols ==="
    DEFAULT_EXT_KS="$HOME/.gta4recomp/keystore/gta4_y700_local.jks"
    if [[ -z "${GTA4_KEYSTORE_PATH:-}" && "${GTA4_DISABLE_KEYCHAIN:-0}" != "1" && -f "$DEFAULT_EXT_KS" ]]; then
        export GTA4_KEYSTORE_PATH="$DEFAULT_EXT_KS"
    fi
    bash "$REPO_ROOT/tools/android/build_apk.sh" --variant y700Prod

    if [[ "$WITH_VVL_VARIANT" -eq 1 ]]; then
        VVL_STAGE_SO="$REPO_ROOT/build/third_party/khronos_vvl/arm64-v8a/libVkLayer_khronos_validation.so"
        if [[ ! -s "$VVL_STAGE_SO" ]]; then
            echo "[INFO] Fetching prebuilt Khronos Android arm64-v8a VVL layer..."
            bash "$REPO_ROOT/tools/android/fetch_khronos_vvl_android.sh" --fetch
        fi
        echo ""
        echo "=== [MC.4.1 2b/3] Building signed y700VvlAudit APK (reusing exact Release libgta4recomp.so) ==="
        bash "$REPO_ROOT/tools/android/build_apk.sh" --variant y700VvlAudit --skip-native
    fi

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
    if [[ "$WITH_VVL_VARIANT" -eq 1 && -z "$VVL_APK_PATH" ]]; then
        VVL_APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-vvl-audit.apk"
    fi
    if [[ -z "$SYMBOLS_PATH" ]]; then
        SYMBOLS_PATH="$REPO_ROOT/build/android_arm64/symbols/libgta4recomp.so"
    fi
    echo ""
fi

if [[ "$WITH_VVL_VARIANT" -eq 1 && -z "$VVL_APK_PATH" ]]; then
    VVL_APK_PATH="$REPO_ROOT/build/android_arm64/gta4-recomp-y700-vvl-audit.apk"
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

# 4. APK badging, signing certificates & y700VvlAudit dual-APK audit (MC.4.1 / D-C1)
AAPT2_BIN="$SDK_HOME/build-tools/$GTA4_BUILD_TOOLS_VER/aapt2"
APKSIGNER_BIN="$SDK_HOME/build-tools/$GTA4_BUILD_TOOLS_VER/apksigner"
PROD_BADGING_TXT="$TMP_DIR/prod_badging.txt"
PROD_CERTS_TXT="$TMP_DIR/prod_certs.txt"
VVL_BADGING_TXT="$TMP_DIR/vvl_badging.txt"
VVL_CERTS_TXT="$TMP_DIR/vvl_certs.txt"
VVL_NOTES_APP="$TMP_DIR/vvl_notes_app.txt"
: > "$PROD_BADGING_TXT"
: > "$PROD_CERTS_TXT"
: > "$VVL_BADGING_TXT"
: > "$VVL_CERTS_TXT"
: > "$VVL_NOTES_APP"

PROD_SIG_RC=1
VVL_SIG_RC=1
VVL_ISA_RC=-1
VVL_ISA_OUT=""

if [[ "$INPUT_KIND" == "apk" && -x "$AAPT2_BIN" && -x "$APKSIGNER_BIN" ]]; then
    set +e
    "$AAPT2_BIN" dump badging "$INPUT_PATH" > "$PROD_BADGING_TXT" 2>&1
    "$APKSIGNER_BIN" verify --print-certs "$INPUT_PATH" > "$PROD_CERTS_TXT" 2>&1
    PROD_SIG_RC=$?
    set -e
fi

if [[ "$WITH_VVL_VARIANT" -eq 1 ]]; then
    if [[ ! -f "$VVL_APK_PATH" ]]; then
        echo "[ERROR] Missing y700VvlAudit APK: $VVL_APK_PATH" >&2
        exit 1
    fi
    if [[ ! -x "$AAPT2_BIN" || ! -x "$APKSIGNER_BIN" ]]; then
        echo "[ERROR] Missing Android build-tools aapt2/apksigner under $SDK_HOME/build-tools/$GTA4_BUILD_TOOLS_VER" >&2
        exit 2
    fi
    set +e
    "$AAPT2_BIN" dump badging "$VVL_APK_PATH" > "$VVL_BADGING_TXT" 2>&1
    "$APKSIGNER_BIN" verify --print-certs "$VVL_APK_PATH" > "$VVL_CERTS_TXT" 2>&1
    VVL_SIG_RC=$?
    set -e

    VVL_APP_SO="$TMP_DIR/vvl_app_libgta4recomp.so"
    VVL_LAYER_SO="$TMP_DIR/vvl_libVkLayer_khronos_validation.so"
    python3 - "$VVL_APK_PATH" "$VVL_APP_SO" "$VVL_LAYER_SO" <<'PYEOF'
import sys, zipfile
apk_p, app_out, layer_out = sys.argv[1], sys.argv[2], sys.argv[3]
with zipfile.ZipFile(apk_p, "r") as zf:
    names = set(zf.namelist())
    if "lib/arm64-v8a/libgta4recomp.so" in names:
        with zf.open("lib/arm64-v8a/libgta4recomp.so") as src, open(app_out, "wb") as dst:
            dst.write(src.read())
    if "lib/arm64-v8a/libVkLayer_khronos_validation.so" in names:
        with zf.open("lib/arm64-v8a/libVkLayer_khronos_validation.so") as src, open(layer_out, "wb") as dst:
            dst.write(src.read())
PYEOF
    if [[ -f "$VVL_APP_SO" ]]; then
        "$READELF_BIN" -n "$VVL_APP_SO" > "$VVL_NOTES_APP" 2>/dev/null || : > "$VVL_NOTES_APP"
    fi
    if [[ -f "$VVL_LAYER_SO" ]]; then
        set +e
        VVL_ISA_OUT="$(bash "$REPO_ROOT/tools/qa/check_y700_arm64_isa.sh" "$VVL_LAYER_SO" 2>&1)"
        VVL_ISA_RC=$?
        set -e
    fi
fi

python3 - \
    "$INPUT_PATH" "$INPUT_KIND" "$SO_BYTES" \
    "$ISA_RC" "$ISA_OUT" \
    "$NM_DYN_DEF" "$NM_DYN_UND" "$NOTES_STRIPPED" \
    "$SYMBOLS_PATH" "$SYMBOLS_EXISTS" "$SYMBOLS_BYTES" \
    "$NM_SYM_DEF" "$NM_SYM_UND" "$NOTES_SYMBOLS" \
    "$BUILD_ALL" "$MACOS_TARGETS_REBUILT" "$JSON_OUT" \
    "$WITH_VVL_VARIANT" "$VVL_APK_PATH" \
    "$PROD_BADGING_TXT" "$PROD_CERTS_TXT" "$PROD_SIG_RC" \
    "$VVL_BADGING_TXT" "$VVL_CERTS_TXT" "$VVL_SIG_RC" \
    "$VVL_NOTES_APP" "$VVL_ISA_RC" "$VVL_ISA_OUT" "$PHASE" <<'PYEOF'
import json
import pathlib
import re
import sys
import zipfile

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
    with_vvl_s,
    vvl_apk_path,
    prod_badging_path,
    prod_certs_path,
    prod_sig_rc_s,
    vvl_badging_path,
    vvl_certs_path,
    vvl_sig_rc_s,
    vvl_notes_app_path,
    vvl_isa_rc_s,
    vvl_isa_out,
    phase_arg,
) = sys.argv[1:30]

expected_version_code = {"B": 3, "C": 4, "D": 5}.get(phase_arg, 5)

so_bytes = int(so_bytes_s)
isa_rc = int(isa_rc_s)
symbols_exists = int(symbols_exists_s) == 1
symbols_bytes = int(symbols_bytes_s)
build_all = int(build_all_s) == 1
macos_rebuilt = int(macos_rebuilt_s) == 1
with_vvl_variant = int(with_vvl_s) == 1
prod_sig_rc = int(prod_sig_rc_s)
vvl_sig_rc = int(vvl_sig_rc_s)
vvl_isa_rc = int(vvl_isa_rc_s)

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


def apk_has_member(apk_p: str, member: str) -> bool:
    p = pathlib.Path(apk_p)
    if not p.is_file():
        return False
    with zipfile.ZipFile(p, "r") as zf:
        return member in zf.namelist()


def parse_badging(path_str: str):
    txt = pathlib.Path(path_str).read_text(encoding="utf-8", errors="ignore")
    m_vc = re.search(r"versionCode='(\d+)'", txt)
    m_vn = re.search(r"versionName='([^']+)'", txt)
    vc = int(m_vc.group(1)) if m_vc else -1
    vn = m_vn.group(1) if m_vn else ""
    debuggable = "application-debuggable" in txt
    return vc, vn, debuggable


def parse_cert_sha256(path_str: str) -> str:
    txt = pathlib.Path(path_str).read_text(encoding="utf-8", errors="ignore")
    m = re.search(r"Signer #1 certificate SHA-256 digest:\s*([0-9a-fA-F]{64})", txt)
    return m.group(1).lower() if m else ""


VVL_MEMBER = "lib/arm64-v8a/libVkLayer_khronos_validation.so"
version_code = -1
version_name = ""
prod_has_vvl_so = False
prod_debuggable = False
prod_cert_sha256 = ""
if input_kind == "apk":
    version_code, version_name, prod_debuggable = parse_badging(prod_badging_path)
    prod_has_vvl_so = apk_has_member(input_path, VVL_MEMBER)
    if prod_sig_rc == 0:
        prod_cert_sha256 = parse_cert_sha256(prod_certs_path)

vvl_version_code = -1
vvl_version_name = ""
vvl_has_vvl_so = False
vvl_debuggable = False
vvl_cert_sha256 = ""
vvl_build_id = ""
vvl_same_build_id = False
vvl_sve, vvl_mops, vvl_cssc = -1, -1, -1
vvl_so_isa_clean = False
same_signing_cert = False

if with_vvl_variant:
    vvl_version_code, vvl_version_name, vvl_debuggable = parse_badging(vvl_badging_path)
    vvl_has_vvl_so = apk_has_member(vvl_apk_path, VVL_MEMBER)
    if vvl_sig_rc == 0:
        vvl_cert_sha256 = parse_cert_sha256(vvl_certs_path)
    vvl_build_id, _ = extract_build_id_and_api(vvl_notes_app_path)
    vvl_same_build_id = bool(stripped_build_id and vvl_build_id and stripped_build_id == vvl_build_id)
    m_visa = re.search(r"SVE=(\d+)\s+MOPS=(\d+)\s+CSSC=(\d+)", vvl_isa_out)
    if m_visa:
        vvl_sve, vvl_mops, vvl_cssc = int(m_visa.group(1)), int(m_visa.group(2)), int(m_visa.group(3))
    vvl_so_isa_clean = (vvl_isa_rc == 0 and vvl_sve == 0 and vvl_mops == 0 and vvl_cssc == 0)
    same_signing_cert = bool(
        prod_sig_rc == 0
        and vvl_sig_rc == 0
        and prod_cert_sha256
        and prod_cert_sha256 == vvl_cert_sha256
    )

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

if with_vvl_variant:
    passed = (
        passed
        and version_code == expected_version_code
        and vvl_version_code == version_code
        and prod_has_vvl_so is False
        and prod_debuggable is False
        and vvl_has_vvl_so is True
        and vvl_debuggable is True
        and vvl_so_isa_clean is True
        and same_signing_cert is True
        and vvl_same_build_id is True
    )

report = {
    "schema_version": "2.1.0",
    "phase": phase_arg,
    "expected_version_code": expected_version_code,
    "build_all": build_all,
    "with_vvl_variant": with_vvl_variant,
    "macos_targets_rebuilt": macos_rebuilt,
    "input": input_path,
    "input_kind": input_kind,
    "version_code": version_code,
    "version_name": version_name,
    "prod_has_vvl_so": prod_has_vvl_so,
    "prod_debuggable": prod_debuggable,
    "prod_cert_sha256": prod_cert_sha256,
    "vvl_apk": vvl_apk_path if with_vvl_variant else "",
    "vvl_version_code": vvl_version_code if with_vvl_variant else None,
    "vvl_version_name": vvl_version_name if with_vvl_variant else "",
    "vvl_has_vvl_so": vvl_has_vvl_so,
    "vvl_debuggable": vvl_debuggable,
    "vvl_cert_sha256": vvl_cert_sha256,
    "vvl_build_id": vvl_build_id,
    "vvl_same_build_id": vvl_same_build_id,
    "vvl_so_isa_clean": vvl_so_isa_clean,
    "vvl_so_isa_output": vvl_isa_out.strip() if with_vvl_variant else "",
    "same_signing_cert": same_signing_cert,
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
    f"[ELF-AUDIT] vc={version_code} sve={sve} mops={mops} cssc={cssc} "
    f"bionic_collisions={len(collisions)} unresolved_weak_L_syms={len(unresolved_L_list)} "
    f"aot_orig_count={len(aot_orig_syms)} crt={len(found_crt_overrides)} "
    f"rage_fixes={len(found_rage_hooks)} build_id={stripped_build_id or 'MISSING'} "
    f"build_id_match={build_id_match} vvl_audit={with_vvl_variant} "
    f"same_cert={same_signing_cert} vvl_isa_clean={vvl_so_isa_clean} pass={passed}"
)
if not passed:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
