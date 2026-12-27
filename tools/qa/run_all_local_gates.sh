#!/usr/bin/env bash
# tools/qa/run_all_local_gates.sh
#
# Thin pure macOS Bash 3.2 wrapper forwarding to tools/qa/run_mac_gates.py.
# Zero hardcoded PASS counts or legacy WSL2/QEMU runners.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

ARGS=("$@")
HAS_GAME_DIR=0
HAS_SMOKE_LOG=0
NEED_L1=1
for ((i=0; i<${#ARGS[@]}; i++)); do
    case "${ARGS[$i]}" in
        --game-dir) HAS_GAME_DIR=1 ;;
        --smoke-log) HAS_SMOKE_LOG=1 ;;
        --levels)
            if [[ $((i + 1)) -lt ${#ARGS[@]} ]]; then
                case "${ARGS[$((i + 1))]}" in
                    *L1*|*l1*) NEED_L1=1 ;;
                    *) NEED_L1=0 ;;
                esac
            fi
            ;;
    esac
done

if [[ "$NEED_L1" -eq 1 && "$HAS_GAME_DIR" -eq 0 && "$HAS_SMOKE_LOG" -eq 0 ]]; then
    GAME_DIR="${GTA4_GAME_DIR:?GTA4_GAME_DIR must be set (or pass --game-dir)}"
    ARGS=(--game-dir "$GAME_DIR" "${ARGS[@]}")
fi

exec python3 "$SCRIPT_DIR/run_mac_gates.py" --repo-root "$REPO_ROOT" "${ARGS[@]}"
