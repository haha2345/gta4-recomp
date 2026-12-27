#!/usr/bin/env bash
# tools/android/gen_y700_local_keystore.sh
#
# Generate a local RSA-4096 Android release signing keystore outside the repo,
# storing the randomly generated password ONLY in macOS Keychain.
# Never prints or writes plaintext passwords. Prints only the public cert SHA-256.
#
# Pure macOS Bash 3.2 & BSD userland safe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

KEYSTORE_PATH="${GTA4_KEYSTORE_PATH:-$HOME/.gta4recomp/keystore/gta4_y700_local.jks}"
KEY_ALIAS="gta4y700"
KEYCHAIN_SERVICE="gta4recomp.y700.keystore"
KEY_SIZE="4096"
VALIDITY_DAYS="10000"
DNAME="CN=GTA4Recomp Local Y700, OU=LocalDev, O=GTA4Recomp, L=Local, S=Local, C=US"
DRY_RUN=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [--path <keystore.jks>] [--alias <alias>] [--dry-run]

Defaults:
  path:     \$GTA4_KEYSTORE_PATH or \$HOME/.gta4recomp/keystore/gta4_y700_local.jks
  alias:    $KEY_ALIAS
  keychain: $KEYCHAIN_SERVICE
  algo:     RSA $KEY_SIZE, validity ${VALIDITY_DAYS} days

Safety policies:
  - Refuses to write inside the git repository
  - Refuses to overwrite an existing keystore file
  - Password generated with 'openssl rand -base64 32' and stored in macOS Keychain
  - Never logs or writes plaintext password; prints public certificate SHA-256 only
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --path)
            [[ $# -ge 2 ]] || { echo "[ERROR] --path requires a file path" >&2; exit 2; }
            KEYSTORE_PATH="$2"
            shift 2
            ;;
        --alias)
            [[ $# -ge 2 ]] || { echo "[ERROR] --alias requires a key alias" >&2; exit 2; }
            KEY_ALIAS="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

check_outside_repo() {
    local target="$1"
    local repo_real target_dir_real target_real
    repo_real="$(gta4_realpath "$REPO_ROOT")"
    target_dir_real="$(gta4_realpath "$(dirname "$target")")"
    target_real="${target_dir_real}/$(basename "$target")"
    if [[ "$target_real" == "$repo_real" || "$target_real" == "$repo_real/"* ]]; then
        echo "[ERROR] Refusing keystore path inside repository: $target_real" >&2
        exit 1
    fi
}

check_outside_repo "$KEYSTORE_PATH"

if [[ -e "$KEYSTORE_PATH" ]]; then
    echo "[ERROR] Keystore already exists (refusing to overwrite): $KEYSTORE_PATH" >&2
    exit 1
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[DRY-RUN] gen_y700_local_keystore.sh"
    echo "  target_path:      $KEYSTORE_PATH"
    echo "  alias:            $KEY_ALIAS"
    echo "  algorithm:        RSA $KEY_SIZE"
    echo "  validity_days:    $VALIDITY_DAYS"
    echo "  keychain_service: $KEYCHAIN_SERVICE"
    echo "  file_mode:        0600 (dir 0700)"
    echo "  policy_repo:      refuse path inside repository"
    echo "  policy_overwrite: refuse if target already exists"
    echo "  policy_secret:    openssl rand -base64 32 -> macOS Keychain only; never printed"
    exit 0
fi

if [[ "$GTA4_HOST_OS" != "Darwin" ]]; then
    echo "[ERROR] Keychain storage requires macOS (Darwin)" >&2
    exit 1
fi

KEYSTORE_DIR="$(dirname "$KEYSTORE_PATH")"
mkdir -p -m 700 "$KEYSTORE_DIR"
chmod 700 "$KEYSTORE_DIR"

GTA4_GEN_KS_PASS="$(openssl rand -base64 32)"
export GTA4_GEN_KS_PASS

cleanup() {
    unset GTA4_GEN_KS_PASS
}
trap cleanup EXIT

# Store generated password in macOS Keychain (account = alias, service = keychain service)
security add-generic-password -U -a "$KEY_ALIAS" -s "$KEYCHAIN_SERVICE" -w "$GTA4_GEN_KS_PASS" >/dev/null

# Generate RSA 4096 PKCS12 keystore reading password from env (never argv!)
keytool -genkeypair \
    -v \
    -storetype PKCS12 \
    -keystore "$KEYSTORE_PATH" \
    -alias "$KEY_ALIAS" \
    -keyalg RSA \
    -keysize "$KEY_SIZE" \
    -validity "$VALIDITY_DAYS" \
    -dname "$DNAME" \
    -storepass:env GTA4_GEN_KS_PASS \
    -keypass:env GTA4_GEN_KS_PASS >/dev/null 2>&1

chmod 600 "$KEYSTORE_PATH"

CERT_SHA256="$(
    keytool -list -v \
        -keystore "$KEYSTORE_PATH" \
        -alias "$KEY_ALIAS" \
        -storepass:env GTA4_GEN_KS_PASS 2>/dev/null \
    | sed -n 's/^[[:space:]]*SHA256:[[:space:]]*\([0-9A-Fa-f:]*\).*/\1/p' \
    | head -n 1 \
    | tr -d ':' \
    | tr '[:upper:]' '[:lower:]'
)"

unset GTA4_GEN_KS_PASS

if [[ -z "$CERT_SHA256" ]]; then
    echo "[ERROR] Failed to read public certificate SHA-256 fingerprint" >&2
    exit 1
fi

echo "[OK] Generated local keystore: $KEYSTORE_PATH"
echo "  alias:            $KEY_ALIAS"
echo "  keychain_service: $KEYCHAIN_SERVICE"
echo "  cert_sha256:      $CERT_SHA256"
