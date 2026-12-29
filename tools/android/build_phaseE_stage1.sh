#!/usr/bin/env bash
# tools/android/build_phaseE_stage1.sh
#
# Phase E ME.3.2 (D-E1, D-E6): Stage-1 Isolated APKs Builder & Zero-Fake-PASS Auditor.
#
# Builds 3 isolated Stage-1 APKs via tools/android/build_apk.sh using strictly disjoint
# GTA4_ANDROID_WORK, CMAKE_DIR, and GTA4_LIFTED_ARCHIVE directories in /tmp:
#   1) ic256k  (GTA4_CPU_IC_SIZE=16384, PGO_MODE=off) -> build/android_arm64/gta4-recomp-y700-ic256k.apk
#   2) ic128k  (GTA4_CPU_IC_SIZE=8192,  PGO_MODE=off) -> build/android_arm64/gta4-recomp-y700-ic128k.apk
#   3) pgo-gen (GTA4_CPU_IC_SIZE=16384, PGO_MODE=gen) -> build/android_arm64/gta4-recomp-y700-pgo-gen.apk
#
# Verifies all 5 ME.3.2 registry gates dynamically (zero shortcuts, zero --skip-build):
#   - vc6_x28 : vc=6 ("2.1-phaseE-pgo-bolt-90hz-sop"), -ffixed-x28 in Gradle/CMake/scripts,
#               and x28_writes_in_lifted == 0 across all 3 Stage-1 APKs
#   - iso     : disjoint CMAKE_DIR & GTA4_ANDROID_WORK, ic256k has gta4_abi_ic_slots_16384,
#               ic128k has gta4_abi_ic_slots_8192, pgo-gen has all 3 __llvm_profile_* anchors
#   - flat    : all 3 APKs live flat at build/android_arm64/gta4-recomp-y700-*.apk matching
#               ALLOWED_ANDROID_APK_RE, with 0 .data/.dat/.bin files under build/android_arm64/
#               and 0 cleanroom_repo_audit.py violations
#   - req_b   : build_apk.sh strictly enforces GTA4_REQUIRE_BOLT=1 structurally AND via real
#               negative execution tests proving BOLT_OK == 0 fails non-zero without emitting APK
#   - isa3    : audit_android_arm64_elf.sh --phase E passes on all 3 APKs (SVE=MOPS=CSSC=0,
#               rwe_segments=0, aot_orig=120, crt=5, rage=18, phaseE=8, build_id_match=true,
#               matching release signing certificate SHA-256)
#
# Pure macOS /bin/bash 3.2 & BSD userland compatible.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

JSON_OUT=""
STAGE1_WORK_BASE="${GTA4_STAGE1_WORK_BASE:-/tmp/gta4_phaseE_stage1}"

usage() {
    cat <<EOF
Usage:
  $(basename "$0") [--json <out.json>] [--work-base </tmp/dir>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --json)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --json requires an output file path" >&2
                exit 2
            fi
            JSON_OUT="$2"
            shift 2 ;;
        --work-base)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --work-base requires a directory path outside build/android_arm64" >&2
                exit 2
            fi
            STAGE1_WORK_BASE="$2"
            shift 2 ;;
        -h|--help)
            usage
            exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1 (shortcuts like --skip-build are strictly forbidden)" >&2
            exit 2 ;;
    esac
done

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
SYMBOLS_DIR="$BUILD_ROOT/symbols"
case "$STAGE1_WORK_BASE" in
    "$BUILD_ROOT"|"$BUILD_ROOT"/*)
        echo "[ERR] --work-base ('$STAGE1_WORK_BASE') must reside outside '$BUILD_ROOT'" >&2
        exit 2 ;;
esac

DEFAULT_EXT_KS="$HOME/.gta4recomp/keystore/gta4_y700_local.jks"
if [[ -z "${GTA4_KEYSTORE_PATH:-}" && "${GTA4_DISABLE_KEYCHAIN:-0}" != "1" && -f "$DEFAULT_EXT_KS" ]]; then
    export GTA4_KEYSTORE_PATH="$DEFAULT_EXT_KS"
fi

APK_IC256K="$BUILD_ROOT/gta4-recomp-y700-ic256k.apk"
APK_IC128K="$BUILD_ROOT/gta4-recomp-y700-ic128k.apk"
APK_PGOGEN="$BUILD_ROOT/gta4-recomp-y700-pgo-gen.apk"

SYM_IC256K="$SYMBOLS_DIR/libgta4recomp-ic256k.so"
SYM_IC128K="$SYMBOLS_DIR/libgta4recomp-ic128k.so"
SYM_PGOGEN="$SYMBOLS_DIR/libgta4recomp-pgo-gen.so"

WORK_IC256K="$STAGE1_WORK_BASE/ic256k"
WORK_IC128K="$STAGE1_WORK_BASE/ic128k"
WORK_PGOGEN="$STAGE1_WORK_BASE/pgo-gen"

CMAKE_IC256K="$WORK_IC256K/cmake_arm64"
CMAKE_IC128K="$WORK_IC128K/cmake_arm64"
CMAKE_PGOGEN="$WORK_PGOGEN/cmake_arm64"

ARCH_IC256K="$WORK_IC256K/libgta4_lifted_arm64.a"
ARCH_IC128K="$WORK_IC128K/libgta4_lifted_arm64.a"
ARCH_PGOGEN="$WORK_PGOGEN/libgta4_lifted_arm64.a"

TMP_AUDIT="$(mktemp -d "${TMPDIR:-/tmp}/gta4_e32_audit.XXXXXX")"
cleanup() {
    rm -rf "$TMP_AUDIT"
}
trap cleanup EXIT

START_MS="$(gta4_now_ms)"

echo "=== [ME.3.2 1/5] Building Stage-1 Variant 1/3: ic256k (IC=16384, PGO=off) ==="
rm -f "$APK_IC256K" "$SYM_IC256K"
GTA4_APK_TAG="ic256k" \
GTA4_CPU_IC_SIZE="16384" \
GTA4_PGO_MODE="off" \
GTA4_PGO_PROFDATA="" \
GTA4_ENABLE_BOLT="0" \
GTA4_REQUIRE_BOLT="0" \
GTA4_ANDROID_WORK="$WORK_IC256K" \
GTA4_CMAKE_DIR="$CMAKE_IC256K" \
GTA4_LIFTED_ARCHIVE="$ARCH_IC256K" \
bash "$SCRIPT_DIR/build_apk.sh" --variant y700Prod --out "$APK_IC256K"

echo ""
echo "=== [ME.3.2 2/5] Building Stage-1 Variant 2/3: ic128k (IC=8192, PGO=off) ==="
rm -f "$APK_IC128K" "$SYM_IC128K"
GTA4_APK_TAG="ic128k" \
GTA4_CPU_IC_SIZE="8192" \
GTA4_PGO_MODE="off" \
GTA4_PGO_PROFDATA="" \
GTA4_ENABLE_BOLT="0" \
GTA4_REQUIRE_BOLT="0" \
GTA4_ANDROID_WORK="$WORK_IC128K" \
GTA4_CMAKE_DIR="$CMAKE_IC128K" \
GTA4_LIFTED_ARCHIVE="$ARCH_IC128K" \
bash "$SCRIPT_DIR/build_apk.sh" --variant y700Prod --out "$APK_IC128K"

echo ""
echo "=== [ME.3.2 3/5] Building Stage-1 Variant 3/3: pgo-gen (IC=16384, PGO=gen) ==="
rm -f "$APK_PGOGEN" "$SYM_PGOGEN"
GTA4_APK_TAG="pgo-gen" \
GTA4_CPU_IC_SIZE="16384" \
GTA4_PGO_MODE="gen" \
GTA4_PGO_PROFDATA="" \
GTA4_ENABLE_BOLT="0" \
GTA4_REQUIRE_BOLT="0" \
GTA4_ANDROID_WORK="$WORK_PGOGEN" \
GTA4_CMAKE_DIR="$CMAKE_PGOGEN" \
GTA4_LIFTED_ARCHIVE="$ARCH_PGOGEN" \
bash "$SCRIPT_DIR/build_apk.sh" --variant y700Prod --out "$APK_PGOGEN"

echo ""
echo "=== [ME.3.2 4/5] Negative Execution Verification of GTA4_REQUIRE_BOLT=1 (req_b) ==="
REQB_NEG1_OUT="$TMP_AUDIT/neg1_should_not_exist.apk"
REQB_NEG2_OUT="$TMP_AUDIT/neg2_should_not_exist.apk"
REQB_NEG2_SYMS="$TMP_AUDIT/neg2_unbolted_syms"
mkdir -p "$REQB_NEG2_SYMS"
cp -f "$SYM_IC256K" "$REQB_NEG2_SYMS/libgta4recomp.so"

set +e
GTA4_REQUIRE_BOLT=1 \
GTA4_PGO_MODE="off" \
GTA4_ANDROID_WORK="$TMP_AUDIT/reqb_neg1_work" \
bash "$SCRIPT_DIR/build_apk.sh" --variant y700Prod --out "$REQB_NEG1_OUT" \
    > "$TMP_AUDIT/reqb_neg1.log" 2>&1
REQB_NEG1_RC=$?

GTA4_REQUIRE_BOLT=1 \
GTA4_ENABLE_BOLT=1 \
GTA4_SYMBOLS_DIR="$REQB_NEG2_SYMS" \
GTA4_ANDROID_WORK="$TMP_AUDIT/reqb_neg2_work" \
bash "$SCRIPT_DIR/build_apk.sh" --variant y700Prod --skip-native --out "$REQB_NEG2_OUT" \
    > "$TMP_AUDIT/reqb_neg2.log" 2>&1
REQB_NEG2_RC=$?
set -e
echo "  req_b neg1 (PGO_MODE=off + GTA4_REQUIRE_BOLT=1): rc=$REQB_NEG1_RC apk_absent=$([[ ! -e "$REQB_NEG1_OUT" ]] && echo true || echo false)"
echo "  req_b neg2 (un-BOLTed .so BOLT_OK=0 + GTA4_REQUIRE_BOLT=1): rc=$REQB_NEG2_RC apk_absent=$([[ ! -e "$REQB_NEG2_OUT" ]] && echo true || echo false)"

echo ""
echo "=== [ME.3.2 5/5] Parallel Full ARM64 ELF + x28 Disassembly Audits across all 3 Stage-1 APKs ==="
ELF_JSON_IC256K="$TMP_AUDIT/elf_ic256k.json"
ELF_JSON_IC128K="$TMP_AUDIT/elf_ic128k.json"
ELF_JSON_PGOGEN="$TMP_AUDIT/elf_pgogen.json"

set +e
bash "$REPO_ROOT/tools/qa/audit_android_arm64_elf.sh" --phase E \
    "$APK_IC256K" --symbols "$SYM_IC256K" --json "$ELF_JSON_IC256K" \
    > "$TMP_AUDIT/elf_ic256k.log" 2>&1 &
PID_256=$!

bash "$REPO_ROOT/tools/qa/audit_android_arm64_elf.sh" --phase E \
    "$APK_IC128K" --symbols "$SYM_IC128K" --json "$ELF_JSON_IC128K" \
    > "$TMP_AUDIT/elf_ic128k.log" 2>&1 &
PID_128=$!

bash "$REPO_ROOT/tools/qa/audit_android_arm64_elf.sh" --phase E \
    "$APK_PGOGEN" --symbols "$SYM_PGOGEN" --json "$ELF_JSON_PGOGEN" \
    > "$TMP_AUDIT/elf_pgogen.log" 2>&1 &
PID_PGO=$!

wait "$PID_256"
RC_ELF_256=$?
wait "$PID_128"
RC_ELF_128=$?
wait "$PID_PGO"
RC_ELF_PGO=$?
set -e

cat "$TMP_AUDIT/elf_ic256k.log"
cat "$TMP_AUDIT/elf_ic128k.log"
cat "$TMP_AUDIT/elf_pgogen.log"

CLEANROOM_JSON="$TMP_AUDIT/cleanroom.json"
set +e
python3 "$REPO_ROOT/tools/audit/cleanroom_repo_audit.py" --repo-root "$REPO_ROOT" --json > "$CLEANROOM_JSON"
RC_CLEANROOM=$?
set -e

END_MS="$(gta4_now_ms)"
ELAPSED_MS="$(( END_MS - START_MS ))"

python3 - \
    "$REPO_ROOT" "$JSON_OUT" "$ELAPSED_MS" \
    "$WORK_IC256K" "$WORK_IC128K" "$WORK_PGOGEN" \
    "$CMAKE_IC256K" "$CMAKE_IC128K" "$CMAKE_PGOGEN" \
    "$ARCH_IC256K" "$ARCH_IC128K" "$ARCH_PGOGEN" \
    "$APK_IC256K" "$APK_IC128K" "$APK_PGOGEN" \
    "$SYM_IC256K" "$SYM_IC128K" "$SYM_PGOGEN" \
    "$ELF_JSON_IC256K" "$RC_ELF_256" \
    "$ELF_JSON_IC128K" "$RC_ELF_128" \
    "$ELF_JSON_PGOGEN" "$RC_ELF_PGO" \
    "$REQB_NEG1_RC" "$REQB_NEG1_OUT" \
    "$REQB_NEG2_RC" "$REQB_NEG2_OUT" \
    "$CLEANROOM_JSON" "$RC_CLEANROOM" <<'PYEOF'
import hashlib
import json
import os
from pathlib import Path
import re
import sys

(
    repo_root_s,
    json_out_s,
    elapsed_ms_s,
    work_256_s,
    work_128_s,
    work_pgo_s,
    cmake_256_s,
    cmake_128_s,
    cmake_pgo_s,
    arch_256_s,
    arch_128_s,
    arch_pgo_s,
    apk_256_s,
    apk_128_s,
    apk_pgo_s,
    sym_256_s,
    sym_128_s,
    sym_pgo_s,
    elf_256_json_s,
    rc_elf_256_s,
    elf_128_json_s,
    rc_elf_128_s,
    elf_pgo_json_s,
    rc_elf_pgo_s,
    reqb_neg1_rc_s,
    reqb_neg1_out_s,
    reqb_neg2_rc_s,
    reqb_neg2_out_s,
    cleanroom_json_s,
    rc_cleanroom_s,
) = sys.argv[1:31]

repo_root = Path(repo_root_s).resolve()
build_root = repo_root / "build" / "android_arm64"
elapsed_ms = int(elapsed_ms_s)
rc_elf_256 = int(rc_elf_256_s)
rc_elf_128 = int(rc_elf_128_s)
rc_elf_pgo = int(rc_elf_pgo_s)
reqb_neg1_rc = int(reqb_neg1_rc_s)
reqb_neg2_rc = int(reqb_neg2_rc_s)
rc_cleanroom = int(rc_cleanroom_s)


def load_json(p_str: str) -> dict:
    p = Path(p_str)
    if not p.is_file():
        return {}
    try:
        return json.loads(p.read_text(encoding="utf-8"))
    except Exception:
        return {}


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as fp:
        while True:
            blk = fp.read(1048576)
            if not blk:
                break
            h.update(blk)
    return h.hexdigest()


def strip_kts_comments(src: str) -> str:
    pat = re.compile(r'"(?:\\.|[^"\\])*"|/\*[\s\S]*?\*/|//[^\n]*')
    return pat.sub(lambda m: " " if m.group(0).startswith("/") else m.group(0), src)


def strip_sh_comments(src: str) -> str:
    return "\n".join(
        ln for ln in src.splitlines() if not ln.lstrip().startswith("#")
    )


def pairwise_disjoint_dirs(paths: list[Path]) -> bool:
    resolved = [p.resolve() for p in paths]
    if len(set(resolved)) != len(resolved):
        return False
    for i, a in enumerate(resolved):
        for j, b in enumerate(resolved):
            if i == j:
                continue
            try:
                a.relative_to(b)
                return False
            except ValueError:
                pass
    return True


elf_256 = load_json(elf_256_json_s)
elf_128 = load_json(elf_128_json_s)
elf_pgo = load_json(elf_pgo_json_s)
cleanroom = load_json(cleanroom_json_s)

# --- Gate 1: vc6_x28 ---
gradle_kts = repo_root / "android" / "app" / "build.gradle.kts"
gradle_nc = strip_kts_comments(gradle_kts.read_text(encoding="utf-8")) if gradle_kts.is_file() else ""
gradle_vc6 = bool(re.search(r"\bversionCode\s*=\s*6\b", gradle_nc))
gradle_vn = 'versionName = "2.1-phaseE-pgo-bolt-90hz-sop"' in gradle_nc
gradle_cflags_x28 = bool(re.search(r'cFlags\s*\([^)]*"-ffixed-x28"', gradle_nc))
gradle_cppflags_x28 = bool(re.search(r'cppFlags\s*\([^)]*"-ffixed-x28"', gradle_nc))

apks_vc6_x28_ok = all(
    e.get("version_code") == 6
    and e.get("version_name") == "2.1-phaseE-pgo-bolt-90hz-sop"
    and e.get("x28_writes_in_lifted") == 0
    and isinstance(e.get("lifted_functions_audited"), int)
    and e.get("lifted_functions_audited", 0) >= 47000
    for e in (elf_256, elf_128, elf_pgo)
)
gate_vc6_x28 = (
    gradle_vc6
    and gradle_vn
    and gradle_cflags_x28
    and gradle_cppflags_x28
    and apks_vc6_x28_ok
)

# --- Gate 2: iso ---
works_disjoint = pairwise_disjoint_dirs([Path(work_256_s), Path(work_128_s), Path(work_pgo_s)])
cmakes_disjoint = pairwise_disjoint_dirs([Path(cmake_256_s), Path(cmake_128_s), Path(cmake_pgo_s)])
archs_disjoint = len({Path(arch_256_s).resolve(), Path(arch_128_s).resolve(), Path(arch_pgo_s).resolve()}) == 3

def check_cmake_cache(cdir: str, want_ic: str, want_pgo: str) -> bool:
    cp = Path(cdir) / "CMakeCache.txt"
    if not cp.is_file():
        return False
    txt = cp.read_text(encoding="utf-8", errors="ignore")
    ic_ok = f"GTA4_CPU_IC_SIZE:STRING={want_ic}" in txt
    pgo_ok = f"GTA4_PGO_MODE:STRING={want_pgo}" in txt
    return ic_ok and pgo_ok

cmake_caches_ok = (
    check_cmake_cache(cmake_256_s, "16384", "")
    and check_cmake_cache(cmake_128_s, "8192", "")
    and check_cmake_cache(cmake_pgo_s, "16384", "gen")
)

EXPECTED_PGO_HOOKS = [
    "__llvm_profile_reset_counters",
    "__llvm_profile_set_filename",
    "__llvm_profile_write_file",
]
iso_sentinels_ok = (
    elf_256.get("ic_slots_sentinel") == "gta4_abi_ic_slots_16384"
    and elf_256.get("ic_slots") == 16384
    and elf_256.get("pgo_profile_hooks_count") == 0
    and elf_128.get("ic_slots_sentinel") == "gta4_abi_ic_slots_8192"
    and elf_128.get("ic_slots") == 8192
    and elf_128.get("pgo_profile_hooks_count") == 0
    and elf_pgo.get("ic_slots_sentinel") == "gta4_abi_ic_slots_16384"
    and elf_pgo.get("ic_slots") == 16384
    and elf_pgo.get("pgo_profile_hooks_count") == 3
    and elf_pgo.get("pgo_profile_hook_symbols") == EXPECTED_PGO_HOOKS
)
distinct_build_ids = (
    bool(elf_256.get("build_id"))
    and bool(elf_128.get("build_id"))
    and bool(elf_pgo.get("build_id"))
    and len({elf_256.get("build_id"), elf_128.get("build_id"), elf_pgo.get("build_id")}) == 3
)
gate_iso = (
    works_disjoint
    and cmakes_disjoint
    and archs_disjoint
    and cmake_caches_ok
    and iso_sentinels_ok
    and distinct_build_ids
)

# --- Gate 3: flat ---
allowed_apk_re = re.compile(r"^build/android_arm64/gta4-recomp-[^/]+\.apk$")
apk_paths = [Path(apk_256_s), Path(apk_128_s), Path(apk_pgo_s)]
apks_exist_and_flat = True
for ap in apk_paths:
    if not (ap.is_file() and ap.stat().st_size > 10 * 1024 * 1024):
        apks_exist_and_flat = False
        break
    rel = ap.resolve().relative_to(repo_root).as_posix()
    if not allowed_apk_re.fullmatch(rel):
        apks_exist_and_flat = False
        break

stray_data_bin: list[str] = []
nested_apks: list[str] = []
for dp, _, fns in os.walk(build_root):
    cur_d = Path(dp)
    for fn in fns:
        fp = cur_d / fn
        rel_p = fp.resolve().relative_to(repo_root).as_posix()
        ext = fp.suffix.lower()
        if ext in (".data", ".dat", ".bin"):
            stray_data_bin.append(rel_p)
        elif ext == ".apk" and not allowed_apk_re.fullmatch(rel_p):
            nested_apks.append(rel_p)

cleanroom_ok = (rc_cleanroom == 0) and (cleanroom.get("passed") is True) and (cleanroom.get("cleanroom_violations") == 0)
gate_flat = (
    apks_exist_and_flat
    and len(stray_data_bin) == 0
    and len(nested_apks) == 0
    and cleanroom_ok
)

# --- Gate 4: req_b ---
build_apk_sh = repo_root / "tools" / "android" / "build_apk.sh"
build_apk_nc = strip_sh_comments(build_apk_sh.read_text(encoding="utf-8")) if build_apk_sh.is_file() else ""
reqb_structural = (
    "GTA4_REQUIRE_BOLT" in build_apk_nc
    and "WANT_STAMP=" in build_apk_nc
    and "IC_SLOTS=" in build_apk_nc
    and bool(re.search(r'REQUIRE_BOLT"\s+-eq\s+1\s+&&\s+"\$BOLT_OK"\s+-ne\s+1', build_apk_nc))
)
reqb_neg1_caught = (reqb_neg1_rc != 0) and (not Path(reqb_neg1_out_s).exists())
reqb_neg2_caught = (reqb_neg2_rc != 0) and (not Path(reqb_neg2_out_s).exists())
gate_req_b = reqb_structural and reqb_neg1_caught and reqb_neg2_caught

# --- Gate 5: isa3 ---
def check_elf_isa_full(rep: dict, rc: int) -> bool:
    return (
        rc == 0
        and rep.get("pass") is True
        and rep.get("sve") == 0
        and rep.get("mops") == 0
        and rep.get("cssc") == 0
        and rep.get("rwe_segments") == 0
        and rep.get("bionic_collisions") == 0
        and rep.get("unresolved_weak_L_syms") == 0
        and rep.get("aot_orig_count") == 120
        and rep.get("has_L_012AC1E0_orig") is True
        and rep.get("crt_runtime_overrides") == 5
        and rep.get("rage_fixes_hooks") == 18
        and rep.get("phaseE_hooks_count") == 8
        and rep.get("build_id_present") is True
        and rep.get("build_id_match") is True
        and rep.get("prod_debuggable") is False
        and rep.get("prod_has_vvl_so") is False
        and bool(rep.get("apk_cert_sha256"))
    )

certs = {
    elf_256.get("apk_cert_sha256", ""),
    elf_128.get("apk_cert_sha256", ""),
    elf_pgo.get("apk_cert_sha256", ""),
}
same_cert_all3 = (len(certs) == 1) and ("" not in certs)
gate_isa3 = (
    check_elf_isa_full(elf_256, rc_elf_256)
    and check_elf_isa_full(elf_128, rc_elf_128)
    and check_elf_isa_full(elf_pgo, rc_elf_pgo)
    and same_cert_all3
)

gates: list[str] = []
if gate_vc6_x28:
    gates.append("vc6_x28")
if gate_iso:
    gates.append("iso")
if gate_flat:
    gates.append("flat")
if gate_req_b:
    gates.append("req_b")
if gate_isa3:
    gates.append("isa3")

REQUIRED_GATES = ["vc6_x28", "iso", "flat", "req_b", "isa3"]
overall_pass = all(g in gates for g in REQUIRED_GATES)

def variant_summary(tag: str, apk_s: str, sym_s: str, work_s: str, cmake_s: str, rep: dict, rc: int) -> dict:
    ap = Path(apk_s)
    sp = Path(sym_s)
    return {
        "tag": tag,
        "apk_path": ap.resolve().relative_to(repo_root).as_posix() if ap.exists() else apk_s,
        "apk_bytes": ap.stat().st_size if ap.is_file() else 0,
        "apk_sha256": sha256_file(ap) if ap.is_file() else "",
        "symbols_path": sp.resolve().relative_to(repo_root).as_posix() if sp.exists() else sym_s,
        "symbols_bytes": sp.stat().st_size if sp.is_file() else 0,
        "work_dir": work_s,
        "cmake_dir": cmake_s,
        "elf_audit_rc": rc,
        "version_code": rep.get("version_code"),
        "version_name": rep.get("version_name"),
        "build_id": rep.get("build_id"),
        "build_id_match": rep.get("build_id_match"),
        "ic_slots_sentinel": rep.get("ic_slots_sentinel"),
        "ic_slots": rep.get("ic_slots"),
        "pgo_profile_hooks_count": rep.get("pgo_profile_hooks_count"),
        "lifted_functions_audited": rep.get("lifted_functions_audited"),
        "x28_writes_in_lifted": rep.get("x28_writes_in_lifted"),
        "sve": rep.get("sve"),
        "mops": rep.get("mops"),
        "cssc": rep.get("cssc"),
        "rwe_segments": rep.get("rwe_segments"),
        "aot_orig_count": rep.get("aot_orig_count"),
        "crt_runtime_overrides": rep.get("crt_runtime_overrides"),
        "rage_fixes_hooks": rep.get("rage_fixes_hooks"),
        "phaseE_hooks_count": rep.get("phaseE_hooks_count"),
        "apk_cert_sha256": rep.get("apk_cert_sha256"),
        "elf_pass": rep.get("pass"),
    }

report = {
    "schema_version": "2.1.0",
    "phase": "E",
    "milestone": "ME.3.2",
    "decisions": ["D-E1", "D-E6"],
    "elapsed_ms": elapsed_ms,
    "pass": overall_pass,
    "gates": gates,
    "gate_details": {
        "vc6_x28": {
            "pass": gate_vc6_x28,
            "gradle_version_code_6": gradle_vc6,
            "gradle_version_name_ok": gradle_vn,
            "gradle_cflags_fixed_x28": gradle_cflags_x28,
            "gradle_cppflags_fixed_x28": gradle_cppflags_x28,
            "all_apks_vc6_and_zero_x28_writes": apks_vc6_x28_ok,
        },
        "iso": {
            "pass": gate_iso,
            "work_dirs_disjoint": works_disjoint,
            "cmake_dirs_disjoint": cmakes_disjoint,
            "lifted_archives_disjoint": archs_disjoint,
            "cmake_caches_verified": cmake_caches_ok,
            "sentinels_and_pgo_anchors_verified": iso_sentinels_ok,
            "distinct_build_ids": distinct_build_ids,
        },
        "flat": {
            "pass": gate_flat,
            "apks_flat_and_allowed_re": apks_exist_and_flat,
            "stray_data_or_bin_files": stray_data_bin,
            "nested_apk_files": nested_apks,
            "cleanroom_audit_pass": cleanroom_ok,
            "cleanroom_violations": cleanroom.get("cleanroom_violations", -1),
        },
        "req_b": {
            "pass": gate_req_b,
            "structural_bolt_ok_guard": reqb_structural,
            "neg1_pgo_off_require_bolt_rc": reqb_neg1_rc,
            "neg1_caught": reqb_neg1_caught,
            "neg2_unbolted_so_require_bolt_rc": reqb_neg2_rc,
            "neg2_caught": reqb_neg2_caught,
        },
        "isa3": {
            "pass": gate_isa3,
            "same_signing_cert_all3": same_cert_all3,
            "apk_cert_sha256": next(iter(certs)) if same_cert_all3 else "",
        },
    },
    "variants": {
        "ic256k": variant_summary("ic256k", apk_256_s, sym_256_s, work_256_s, cmake_256_s, elf_256, rc_elf_256),
        "ic128k": variant_summary("ic128k", apk_128_s, sym_128_s, work_128_s, cmake_128_s, elf_128, rc_elf_128),
        "pgo_gen": variant_summary("pgo-gen", apk_pgo_s, sym_pgo_s, work_pgo_s, cmake_pgo_s, elf_pgo, rc_elf_pgo),
    },
}

rendered = json.dumps(report, ensure_ascii=False, indent=2)
if json_out_s:
    out_p = Path(json_out_s)
    if not out_p.is_absolute():
        out_p = repo_root / out_p
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(rendered + "\n", encoding="utf-8")

print(
    f"[ME.3.2-STAGE1] pass={overall_pass} gates={gates} elapsed_ms={elapsed_ms}"
)
if not overall_pass:
    print(rendered, file=sys.stderr)
    sys.exit(1)
PYEOF
