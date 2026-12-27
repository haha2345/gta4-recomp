#!/usr/bin/env bash
# tools/android/migrate_y700_userdata.sh
#
# Safe userdata vault migration, backup, verification, QA import, and atomic
# signing-key rotation helper for GTA IV Recomp on Lenovo Y700 (TB323FU).
#
# Pure macOS Bash 3.2 & BSD userland safe.
# Any remote Android toybox invocation is explicitly tagged '# [on-device-toybox]'.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

PKG="com.gta4recomp"
ACT="com.gta4recomp/.MainActivity"
LOG_TAG="GTA4Vault"
MANIFEST_TOOL="$REPO_ROOT/tools/qa/userdata_vault_manifest.py"

ACTION=""
IMPORT_SRC=""
NEW_APK=""
BACKUP_DIR="${GTA4_USERDATA_BACKUP_DIR:-}"
PROFILE="player"
DEVICE_GAME_DIR="${Y700_GAME_DIR:-/sdcard/Download/GTAIV}"
DRY_RUN=0
JSON_OUT=""
SERIAL=""

usage() {
    cat <<EOF
Usage: $(basename "$0") <action> [options]

Actions (choose one):
  --preflight            Check TB323FU state, cert, permissions, space & backup base.apk
  --export               Trigger migrate_export and pull VAULT_MANIFEST.json
  --crosscheck           Cross-check device vault files against VAULT_MANIFEST.json
  --pull-backup          Pull vault snapshot to --backup-dir and verify on Mac
  --verify               Trigger verify action and cross-check device vault
  --import <src_dir>     Verify local snapshot and import into target profile vault
  --rotate-signing       Atomic 9-step export/crosscheck/backup/gate/reinstall/verify

Options:
  --profile <player|qa>  Target vault profile (default: player)
  --game-dir <dir>       On-device game dir (default: \$Y700_GAME_DIR or /sdcard/Download/GTAIV)
  --backup-dir <dir>     Host backup dir outside repo (default: \$GTA4_USERDATA_BACKUP_DIR)
  --new-apk <path>       New APK path (required for --rotate-signing)
  --json <path>          Write JSON result to path
  --serial <id>          Explicit adb device serial
  --dry-run              Print plan without modifying device state
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --preflight) ACTION="preflight"; shift ;;
        --export) ACTION="export"; shift ;;
        --crosscheck) ACTION="crosscheck"; shift ;;
        --pull-backup) ACTION="pull-backup"; shift ;;
        --verify) ACTION="verify"; shift ;;
        --rotate-signing) ACTION="rotate-signing"; shift ;;
        --import)
            [[ $# -ge 2 ]] || { echo "[ERROR] --import requires a source directory" >&2; exit 2; }
            ACTION="import"
            IMPORT_SRC="$2"
            shift 2
            ;;
        --profile)
            [[ $# -ge 2 ]] || { echo "[ERROR] --profile requires player|qa" >&2; exit 2; }
            PROFILE="$2"
            shift 2
            ;;
        --game-dir)
            [[ $# -ge 2 ]] || { echo "[ERROR] --game-dir requires a path" >&2; exit 2; }
            DEVICE_GAME_DIR="$2"
            shift 2
            ;;
        --backup-dir)
            [[ $# -ge 2 ]] || { echo "[ERROR] --backup-dir requires a directory" >&2; exit 2; }
            BACKUP_DIR="$2"
            shift 2
            ;;
        --new-apk)
            [[ $# -ge 2 ]] || { echo "[ERROR] --new-apk requires an APK path" >&2; exit 2; }
            NEW_APK="$2"
            shift 2
            ;;
        --json)
            [[ $# -ge 2 ]] || { echo "[ERROR] --json requires an output path" >&2; exit 2; }
            JSON_OUT="$2"
            shift 2
            ;;
        --serial)
            [[ $# -ge 2 ]] || { echo "[ERROR] --serial requires a device id" >&2; exit 2; }
            SERIAL="$2"
            shift 2
            ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERROR] Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

case "$PROFILE" in
    player) VAULT_SUBDIR="saves" ;;
    qa) VAULT_SUBDIR="qa_sandbox" ;;
    *) echo "[ERROR] Invalid --profile '$PROFILE' (expected player or qa)" >&2; exit 2 ;;
esac

if [[ -z "$DEVICE_GAME_DIR" ]]; then
    echo "[ERROR] DEVICE_GAME_DIR / Y700_GAME_DIR is empty" >&2
    exit 2
fi

VAULT_ROOT="${DEVICE_GAME_DIR%/}/_y700_userdata/${VAULT_SUBDIR}"

check_backup_dir_outside_repo() {
    local dir="$1"
    if [[ -z "$dir" ]]; then
        echo "[ERROR] --backup-dir / GTA4_USERDATA_BACKUP_DIR is required" >&2
        exit 2
    fi
    local repo_real dir_real
    repo_real="$(gta4_realpath "$REPO_ROOT")"
    dir_real="$(gta4_realpath "$dir")"
    if [[ "$dir_real" == "$repo_real" || "$dir_real" == "$repo_real/"* ]]; then
        echo "[ERROR] Refusing backup directory inside repository: $dir_real" >&2
        exit 2
    fi
}

if [[ -n "$BACKUP_DIR" ]]; then
    check_backup_dir_outside_repo "$BACKUP_DIR"
fi

adb_cmd() {
    if [[ -n "$SERIAL" ]]; then
        "$ADB" -s "$SERIAL" "$@"
    else
        "$ADB" "$@"
    fi
}

find_apksigner() {
    local cand=""
    if command -v apksigner >/dev/null 2>&1; then
        cand="$(command -v apksigner)"
    elif [[ -x "$ANDROID_SDK_ROOT/build-tools/$GTA4_BUILD_TOOLS_VER/apksigner" ]]; then
        cand="$ANDROID_SDK_ROOT/build-tools/$GTA4_BUILD_TOOLS_VER/apksigner"
    fi
    if [[ -z "$cand" ]]; then
        echo "[ERROR] apksigner not found in PATH or Android SDK build-tools" >&2
        return 1
    fi
    printf '%s\n' "$cand"
}

get_apk_cert_sha256() {
    local apk_path="$1"
    local apksigner_bin
    apksigner_bin="$(find_apksigner)"
    local out
    out="$("$apksigner_bin" verify --print-certs "$apk_path" 2>&1)" || {
        echo "[ERROR] apksigner verify failed for $apk_path" >&2
        echo "$out" >&2
        return 1
    }
    local digest
    digest="$(printf '%s\n' "$out" | sed -n 's/.*SHA-256 digest:[[:space:]]*\([0-9A-Fa-f]\{64\}\).*/\1/p' | head -n 1 | tr '[:upper:]' '[:lower:]')"
    if [[ -z "$digest" ]]; then
        echo "[ERROR] Could not parse SHA-256 signing cert digest from $apk_path" >&2
        return 1
    fi
    printf '%s\n' "$digest"
}

get_installed_apk_path() {
    local pm_out
    pm_out="$(adb_cmd shell pm path "$PKG" 2>/dev/null | tr -d '\r' | sed -n 's/^package://p' | head -n 1)"
    if [[ -z "$pm_out" ]]; then
        echo "[ERROR] Package $PKG is not installed on device" >&2
        return 1
    fi
    printf '%s\n' "$pm_out"
}

get_installed_cert_sha256() {
    local tmp_apk="$1"
    local dev_apk
    dev_apk="$(get_installed_apk_path)"
    adb_cmd pull "$dev_apk" "$tmp_apk" >/dev/null
    get_apk_cert_sha256 "$tmp_apk"
}

get_appops_all_files() {
    local raw
    raw="$(adb_cmd shell appops get "$PKG" MANAGE_EXTERNAL_STORAGE 2>/dev/null | tr -d '\r' || true)"
    if printf '%s\n' "$raw" | grep -q 'allow'; then
        printf 'allow\n'
    elif printf '%s\n' "$raw" | grep -q 'ignore'; then
        printf 'ignore\n'
    elif printf '%s\n' "$raw" | grep -q 'deny'; then
        printf 'deny\n'
    else
        printf 'default\n'
    fi
}

wait_for_vault_log() {
    local ok_marker="$1"
    local timeout_s="${2:-60}"
    local elapsed=0
    while [[ "$elapsed" -lt "$timeout_s" ]]; do
        local dump
        dump="$(adb_cmd logcat -d -s "${LOG_TAG}:I" 2>/dev/null | tr -d '\r' || true)"
        if printf '%s\n' "$dump" | grep -q "BLOCKED_NO_ALL_FILES_ACCESS"; then
            echo "[ERROR] Device reported BLOCKED_NO_ALL_FILES_ACCESS" >&2
            return 1
        fi
        if printf '%s\n' "$dump" | grep -q "VERIFY_FAIL"; then
            if [[ "$ok_marker" == "VERIFY_OK" ]]; then
                echo "[ERROR] Device reported VERIFY_FAIL" >&2
                printf '%s\n' "$dump" | grep "VERIFY_FAIL" >&2 || true
                return 1
            fi
        fi
        if printf '%s\n' "$dump" | grep -q "$ok_marker"; then
            return 0
        fi
        sleep 1
        elapsed=$((elapsed + 1))
    done
    echo "[ERROR] Timed out (${timeout_s}s) waiting for ${LOG_TAG}: ${ok_marker}" >&2
    return 1
}

scan_device_vault() {
    local root="$1"
    local out_file="$2"
    local remote_script
    remote_script="root='$root'; if [ ! -d \"\$root\" ]; then exit 0; fi; find \"\$root\" -type f ! -name VAULT_MANIFEST.json ! -name VAULT_VERIFY_LAST.json ! -name '*.tmp' | sort | while IFS= read -r f; do rel=\${f#\"\$root/\"}; h=\$(sha256sum \"\$f\"); h=\${h%% *}; sz=\$(wc -c < \"\$f\" | tr -d ' '); printf '%s|%s|%s\n' \"\$h\" \"\$sz\" \"\$rel\"; done" # [on-device-toybox]
    adb_cmd shell "$remote_script" | tr -d '\r' > "$out_file"
}

write_json_out() {
    local src="$1"
    if [[ -n "$JSON_OUT" ]]; then
        mkdir -p "$(dirname "$JSON_OUT")"
        cp "$src" "$JSON_OUT"
    fi
    cat "$src"
}

print_rollback_hint() {
    local pre_apk="$1"
    local snap_dir="$2"
    cat >&2 <<EOF
[ROLLBACK] Signing rotation did NOT complete cleanly.
[ROLLBACK] Do NOT delete old keystore or backups!
[ROLLBACK] To restore previous app + saves:
  1. "$ADB" install "$pre_apk"
  2. "$ADB" shell appops set $PKG MANAGE_EXTERNAL_STORAGE allow
  3. "$ADB" push "$snap_dir/." "$VAULT_ROOT/"
  4. Verify vault via: bash tools/android/migrate_y700_userdata.sh --verify --profile player
EOF
}

if [[ "$DRY_RUN" -eq 1 ]]; then
    if [[ "$ACTION" == "rotate-signing" ]]; then
        if [[ -z "$NEW_APK" || ! -f "$NEW_APK" ]]; then
            echo "[ERROR] --rotate-signing --dry-run requires an existing --new-apk file" >&2
            exit 1
        fi
        check_backup_dir_outside_repo "$BACKUP_DIR"
        if [[ ! -d "$BACKUP_DIR" ]]; then
            echo "[ERROR] --rotate-signing --dry-run requires an existing --backup-dir: $BACKUP_DIR" >&2
            exit 1
        fi
        if [[ ! -f "$BACKUP_DIR/pre_phaseA_installed.apk" ]]; then
            echo "[ERROR] --rotate-signing --dry-run missing backup evidence: $BACKUP_DIR/pre_phaseA_installed.apk" >&2
            exit 1
        fi
        _snap_manifest="$(find "$BACKUP_DIR" -maxdepth 2 -name VAULT_MANIFEST.json -type f 2>/dev/null | head -n 1 || true)"
        if [[ -z "$_snap_manifest" ]]; then
            echo "[ERROR] --rotate-signing --dry-run missing VAULT_MANIFEST.json snapshot under $BACKUP_DIR" >&2
            exit 1
        fi
        echo "[DRY-RUN] rotate-signing plan validated:"
        echo "  profile=$PROFILE vault_root=$VAULT_ROOT"
        echo "  new_apk=$NEW_APK"
        echo "  backup_evidence=$_snap_manifest"
        echo "  steps=export -> crosscheck -> pull-backup -> pre-uninstall gates -> uninstall -> install -> appops -> verify -> report"
        exit 0
    fi

    echo "[DRY-RUN] migrate_y700_userdata.sh"
    echo "  action=${ACTION:-plan}"
    echo "  profile=$PROFILE"
    echo "  device_game_dir=$DEVICE_GAME_DIR"
    echo "  vault_root=$VAULT_ROOT"
    echo "  backup_dir_env=\$GTA4_USERDATA_BACKUP_DIR"
    echo "  adb=$ADB"
    echo "  note=pure macOS Bash 3.2; on-device checks use toybox; no destructive actions run in --dry-run"
    exit 0
fi

if [[ -z "$ACTION" ]]; then
    echo "[ERROR] No action specified" >&2
    usage >&2
    exit 2
fi

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/gta4_migrate.XXXXXX")"
trap 'rm -rf "$TMP_WORK"' EXIT

do_preflight() {
    check_backup_dir_outside_repo "$BACKUP_DIR"
    mkdir -p "$BACKUP_DIR"

    local model debug_raw debuggable all_files free_kb free_bytes cert_sha pre_apk pre_ok pass
    model="$(adb_cmd shell getprop ro.product.model | tr -d '\r' | tr -d ' ')"
    debug_raw="$(adb_cmd shell dumpsys package "$PKG" 2>/dev/null | tr -d '\r' | grep 'pkgFlags=' | head -n 1 || true)"
    if printf '%s\n' "$debug_raw" | grep -q 'DEBUGGABLE'; then
        debuggable="true"
    else
        debuggable="false"
    fi
    all_files="$(get_appops_all_files)"
    free_kb="$(adb_cmd shell df -k /sdcard 2>/dev/null | tr -d '\r' | tail -n 1 | awk '{print $4}' || echo 0)"
    case "$free_kb" in
        ''|*[!0-9]*) free_kb=0 ;;
    esac
    free_bytes=$((free_kb * 1024))

    pre_apk="$BACKUP_DIR/pre_phaseA_installed.apk"
    cert_sha="$(get_installed_cert_sha256 "$pre_apk")"
    if [[ -s "$pre_apk" ]]; then
        pre_ok="true"
    else
        pre_ok="false"
    fi

    local out_json="$TMP_WORK/preflight.json"
    python3 - "$out_json" "$model" "$cert_sha" "$debuggable" "$all_files" "$free_bytes" "$pre_ok" <<'PYEOF'
import json, sys
out_p, model, cert_sha, dbg, all_files, free_b, pre_ok = sys.argv[1:8]
dbg_b = (dbg == "true")
pre_b = (pre_ok == "true")
free_i = int(free_b)
ok = (
    model == "TB323FU"
    and not dbg_b
    and all_files == "allow"
    and free_i >= 1024 * 1024 * 1024
    and pre_b
    and len(cert_sha) == 64
)
data = {
    "model": model,
    "installed_cert_sha256": cert_sha,
    "debuggable": dbg_b,
    "all_files_access": all_files,
    "free_bytes": free_i,
    "pre_apk_backed_up": pre_b,
    "pass": ok,
}
with open(out_p, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
sys.exit(0 if ok else 1)
PYEOF
    local rc=$?
    write_json_out "$out_json"
    return "$rc"
}

do_export() {
    local target_json="$1"
    local all_files
    all_files="$(get_appops_all_files)"
    if [[ "$all_files" != "allow" ]]; then
        echo "[ERROR] MANAGE_EXTERNAL_STORAGE is '$all_files' (must be allow)" >&2
        return 1
    fi
    adb_cmd logcat -c
    adb_cmd shell am start -W -n "$ACT" \
        --es gameDir "$DEVICE_GAME_DIR" \
        --es userdata_profile "$PROFILE" \
        --es userdata_action migrate_export >/dev/null
    wait_for_vault_log "EXPORT_OK" 90
    adb_cmd pull "$VAULT_ROOT/VAULT_MANIFEST.json" "$target_json" >/dev/null
    python3 - "$target_json" <<'PYEOF'
import json, sys
p = sys.argv[1]
d = json.load(open(p, encoding="utf-8"))
assert d.get("schema") == "gta4.userdata_vault.v1", f"bad schema: {d.get('schema')}"
inv = d.get("inventory_unmigrated")
if isinstance(inv, list):
    reasons_ok = all(isinstance(x, dict) and bool(str(x.get("reason", "")).strip()) for x in inv)
    d["inventory_unmigrated_reasons_complete"] = reasons_ok
    with open(p, "w", encoding="utf-8") as fh:
        json.dump(d, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
PYEOF
}

do_crosscheck() {
    local target_json="$1"
    local manifest_tmp="$TMP_WORK/cross_manifest.json"
    local actual_tmp="$TMP_WORK/cross_actual.txt"
    adb_cmd pull "$VAULT_ROOT/VAULT_MANIFEST.json" "$manifest_tmp" >/dev/null
    scan_device_vault "$VAULT_ROOT" "$actual_tmp"
    python3 "$MANIFEST_TOOL" crosscheck \
        --manifest "$manifest_tmp" \
        --actual "$actual_tmp" \
        --json-out "$target_json" >/dev/null
}

do_pull_backup() {
    local target_json="$1"
    check_backup_dir_outside_repo "$BACKUP_DIR"
    local snap_id
    snap_id="$(date -u +%Y%m%dT%H%M%SZ)"
    local snap_dir="$BACKUP_DIR/$snap_id"
    mkdir -p "$snap_dir"
    adb_cmd pull "$VAULT_ROOT/." "$snap_dir/" >/dev/null

    local verify_tmp="$TMP_WORK/backup_verify.json"
    local vrc=0
    python3 "$MANIFEST_TOOL" verify \
        --dir "$snap_dir" \
        --manifest "$snap_dir/VAULT_MANIFEST.json" \
        --json-out "$verify_tmp" >/dev/null || vrc=$?

    LAST_SNAP_ID="$snap_id"
    LAST_SNAP_DIR="$snap_dir"

    python3 - "$verify_tmp" "$target_json" "$snap_id" <<'PYEOF'
import json, sys
v_path, out_path, snap_id = sys.argv[1:4]
v = json.load(open(v_path, encoding="utf-8"))
data = {
    "backup_dir_env": "$GTA4_USERDATA_BACKUP_DIR",
    "snapshot_id": snap_id,
    "files_total": v.get("files_total", 0),
    "bytes_total": v.get("bytes_total", 0),
    "matched": v.get("matched", 0),
    "mismatched": v.get("mismatched", 0),
    "missing": v.get("missing", 0),
    "extra": v.get("extra", 0),
    "match_ratio": v.get("match_ratio", 0.0),
    "pass": bool(v.get("pass", False)),
}
with open(out_path, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
PYEOF
    return "$vrc"
}

do_verify() {
    local target_json="$1"
    local all_files
    all_files="$(get_appops_all_files)"
    if [[ "$all_files" != "allow" ]]; then
        echo "[ERROR] MANAGE_EXTERNAL_STORAGE is '$all_files' (must be allow)" >&2
        return 1
    fi
    adb_cmd logcat -c
    adb_cmd shell am start -W -n "$ACT" \
        --es gameDir "$DEVICE_GAME_DIR" \
        --es userdata_profile "$PROFILE" \
        --es userdata_action verify >/dev/null
    wait_for_vault_log "VERIFY_OK" 90

    local dev_verify="$TMP_WORK/dev_verify.json"
    adb_cmd pull "$VAULT_ROOT/VAULT_VERIFY_LAST.json" "$dev_verify" >/dev/null
    local cross_json="$TMP_WORK/verify_cross.json"
    local crc=0
    do_crosscheck "$cross_json" || crc=$?

    python3 - "$dev_verify" "$cross_json" "$target_json" "$all_files" <<'PYEOF'
import json, sys
dv_p, cr_p, out_p, appops = sys.argv[1:5]
dv = json.load(open(dv_p, encoding="utf-8"))
cr = json.load(open(cr_p, encoding="utf-8"))
ok = bool(dv.get("pass", False)) and bool(cr.get("pass", False)) and appops == "allow"
data = {
    "profile": dv.get("profile", cr.get("profile", "unknown")),
    "appops_all_files": appops,
    "device_verify": dv,
    "crosscheck": cr,
    "files_total": cr.get("files_total", 0),
    "matched": cr.get("matched", 0),
    "missing": cr.get("missing", 0),
    "mismatched": cr.get("mismatched", 0),
    "extra": cr.get("extra", 0),
    "match_ratio": cr.get("match_ratio", 0.0),
    "pass": ok,
}
with open(out_p, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
PYEOF
    return "$crc"
}

do_import() {
    local src_dir="$1"
    local target_json="$2"
    if [[ ! -d "$src_dir" || ! -f "$src_dir/VAULT_MANIFEST.json" ]]; then
        echo "[ERROR] --import requires directory with VAULT_MANIFEST.json: $src_dir" >&2
        return 1
    fi
    python3 "$MANIFEST_TOOL" verify \
        --dir "$src_dir" \
        --manifest "$src_dir/VAULT_MANIFEST.json" >/dev/null

    local staged="$TMP_WORK/import_stage"
    mkdir -p "$staged"
    cp -R "$src_dir/." "$staged/"
    python3 - "$staged/VAULT_MANIFEST.json" "$PROFILE" <<'PYEOF'
import json, sys
mp, prof = sys.argv[1:3]
d = json.load(open(mp, encoding="utf-8"))
d["profile"] = prof
with open(mp, "w", encoding="utf-8") as fh:
    json.dump(d, fh, ensure_ascii=False, indent=2)
    fh.write("\n")
PYEOF
    rm -f "$staged/VAULT_VERIFY_LAST.json"

    adb_cmd shell "rm -rf '$VAULT_ROOT' && mkdir -p '$VAULT_ROOT'"
    adb_cmd push "$staged/." "$VAULT_ROOT/" >/dev/null
    do_crosscheck "$target_json"
}

do_rotate_signing() {
    local target_json="$1"
    if [[ "$PROFILE" != "player" ]]; then
        echo "[ERROR] --rotate-signing only operates on --profile player" >&2
        return 2
    fi
    if [[ -z "$NEW_APK" || ! -f "$NEW_APK" ]]; then
        echo "[ERROR] --rotate-signing requires existing --new-apk" >&2
        return 2
    fi
    check_backup_dir_outside_repo "$BACKUP_DIR"
    mkdir -p "$BACKUP_DIR"

    local old_apk_tmp="$TMP_WORK/old_installed.apk"
    local old_cert new_cert
    old_cert="$(get_installed_cert_sha256 "$old_apk_tmp")"
    new_cert="$(get_apk_cert_sha256 "$NEW_APK")"

    # Step 1: Export player vault
    local exp_json="$TMP_WORK/rot_export.json"
    do_export "$exp_json"

    # Step 2: Crosscheck on device
    local cross_json="$TMP_WORK/rot_cross.json"
    do_crosscheck "$cross_json"

    # Step 3: Pull immutable backup to Mac & verify
    LAST_SNAP_ID=""
    LAST_SNAP_DIR=""
    local bak_json="$TMP_WORK/rot_backup.json"
    do_pull_backup "$bak_json"

    # Step 4: Pre-uninstall hard gates (NEVER uninstall if any fails!)
    python3 - "$cross_json" "$bak_json" "$LAST_SNAP_DIR/VAULT_MANIFEST.json" "$old_cert" "$new_cert" <<'PYEOF'
import json, os, sys, time
cr_p, bk_p, mf_p, old_c, new_c = sys.argv[1:6]
cr = json.load(open(cr_p, encoding="utf-8"))
bk = json.load(open(bk_p, encoding="utf-8"))
assert cr["missing"] == 0 and cr["mismatched"] == 0 and cr["extra"] == 0, f"crosscheck failed: {cr}"
assert bk["missing"] == 0 and bk["mismatched"] == 0 and bk["extra"] == 0 and bk["pass"], f"backup failed: {bk}"
age_s = time.time() - os.path.getmtime(mf_p)
assert age_s <= 86400, f"backup manifest too old: {age_s:.0f}s > 86400s"
assert len(old_c) == 64 and len(new_c) == 64, "invalid cert sha256 length"
assert new_c != old_c, "new APK cert matches old cert (rotation did not happen)"
PYEOF

    if ! unzip -Z1 "$NEW_APK" | grep -Fxq "assets/THIRD_PARTY_NOTICES.md"; then
        echo "[ERROR] Pre-uninstall gate failed: $NEW_APK missing assets/THIRD_PARTY_NOTICES.md" >&2
        return 1
    fi

    local pre_apk="$BACKUP_DIR/pre_phaseA_installed.apk"
    if [[ ! -s "$pre_apk" ]]; then
        cp "$old_apk_tmp" "$pre_apk"
    fi

    # Step 5: Uninstall old-signed package
    adb_cmd uninstall "$PKG" >/dev/null

    # Step 6: Install new-signed package
    if ! adb_cmd install "$NEW_APK"; then
        print_rollback_hint "$pre_apk" "$LAST_SNAP_DIR"
        return 1
    fi

    # Step 7: Re-grant MANAGE_EXTERNAL_STORAGE and confirm via appops get
    adb_cmd shell appops set "$PKG" MANAGE_EXTERNAL_STORAGE allow
    local appops_after
    appops_after="$(get_appops_all_files)"
    if [[ "$appops_after" != "allow" ]]; then
        echo "[ERROR] appops MANAGE_EXTERNAL_STORAGE is '$appops_after' after reinstall" >&2
        print_rollback_hint "$pre_apk" "$LAST_SNAP_DIR"
        return 1
    fi

    # Step 8: Post-reinstall verify + crosscheck
    local verify_after="$TMP_WORK/rot_verify_after.json"
    if ! do_verify "$verify_after"; then
        print_rollback_hint "$pre_apk" "$LAST_SNAP_DIR"
        return 1
    fi

    # Step 9: Emit final rotation report
    python3 - "$verify_after" "$target_json" "$old_cert" "$new_cert" "$appops_after" "$LAST_SNAP_ID" <<'PYEOF'
import json, sys
va_p, out_p, old_c, new_c, appops, snap_id = sys.argv[1:7]
va = json.load(open(va_p, encoding="utf-8"))
cert_rot = (len(old_c) == 64 and len(new_c) == 64 and old_c != new_c)
ok = (
    bool(va.get("pass", False))
    and va.get("match_ratio") == 1.0
    and va.get("missing") == 0
    and va.get("mismatched") == 0
    and va.get("extra") == 0
    and appops == "allow"
    and cert_rot
)
data = {
    "old_cert_sha256": old_c,
    "new_cert_sha256": new_c,
    "cert_rotated": cert_rot,
    "appops_all_files": appops,
    "backup_snapshot_id": snap_id,
    "files_total": va.get("files_total", 0),
    "matched": va.get("matched", 0),
    "missing": va.get("missing", 0),
    "mismatched": va.get("mismatched", 0),
    "extra": va.get("extra", 0),
    "match_ratio": va.get("match_ratio", 0.0),
    "pass": ok,
}
with open(out_p, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
sys.exit(0 if ok else 1)
PYEOF
}

OUT_TMP="$TMP_WORK/result.json"
RC=0
case "$ACTION" in
    preflight)
        do_preflight || RC=$?
        exit "$RC"
        ;;
    export)
        do_export "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
    crosscheck)
        do_crosscheck "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
    pull-backup)
        do_pull_backup "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
    verify)
        do_verify "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
    import)
        do_import "$IMPORT_SRC" "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
    rotate-signing)
        do_rotate_signing "$OUT_TMP" || RC=$?
        [[ -f "$OUT_TMP" ]] && write_json_out "$OUT_TMP"
        exit "$RC"
        ;;
esac
