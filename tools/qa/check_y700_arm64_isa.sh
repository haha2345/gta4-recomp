#!/usr/bin/env bash
# tools/qa/check_y700_arm64_isa.sh
#
# Pure macOS BSD-safe & Bash 3.2-safe ARM64 ISA audit for Y700 (Snapdragon 8 Gen 3 / ARMv9.2).
# Disassembles one or more ELF/shared-library/object files with NDK llvm-objdump and
# verifies zero SVE, MOPS, and scalar CSSC instructions (while allowing legal ARMv8.0 NEON
# vector instructions such as `cnt v0.16b, v0.16b` and `abs v0.4s, v1.4s`).
#
# Usage:
#   tools/qa/check_y700_arm64_isa.sh [--verbose] <file.so|file.o> [...]
#
# Exit codes:
#   0  All audited binaries passed (SVE=0 MOPS=0 CSSC=0)
#   1  At least one binary failed ISA check or could not be opened/disassembled
#   2  Usage error or missing llvm-objdump

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENV_SH="$SCRIPT_DIR/../android/_env.sh"

if [[ ! -f "$ENV_SH" ]]; then
    echo "[ERROR] Missing environment helper: $ENV_SH" >&2
    exit 2
fi

# shellcheck disable=SC1090
source "$ENV_SH"

OBJDUMP="${NDK_TOOLCHAIN_BIN:-}/llvm-objdump"
if [[ ! -x "$OBJDUMP" ]]; then
    echo "[ERROR] NDK llvm-objdump not executable: $OBJDUMP" >&2
    exit 2
fi

VERBOSE=0
TARGETS=()
for arg in "$@"; do
    case "$arg" in
        -v|--verbose)
            VERBOSE=1
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--verbose] <file.so|file.o> [...]"
            exit 0
            ;;
        *)
            TARGETS+=("$arg")
            ;;
    esac
done

if [[ ${#TARGETS[@]} -eq 0 ]]; then
    echo "[ERROR] No binary targets specified." >&2
    echo "Usage: $(basename "$0") [--verbose] <file.so|file.o> [...]" >&2
    exit 2
fi

overall_rc=0

for target in "${TARGETS[@]}"; do
    base="$(basename "$target")"
    if [[ ! -f "$target" ]]; then
        echo "[FAIL] $base: file not found ($target)" >&2
        overall_rc=1
        continue
    fi

    tmp_err="$(mktemp)"
    set +e
    counts="$(set -o pipefail; "$OBJDUMP" -d "$target" 2>"$tmp_err" | awk -v verbose="$VERBOSE" '
        BEGIN {
            sve = 0; mops = 0; cssc = 0; insns = 0;
        }
        /^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+[0-9a-fA-F]+[[:space:]]+[a-zA-Z]/ {
            insns++
            line = $0
            sub(/^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+[0-9a-fA-F]+[[:space:]]+/, "", line)
            sub(/[[:space:]]*(\/\/|<|;).*$/, "", line)
            sub(/[[:space:]]+$/, "", line)

            mnem = line
            ops = ""
            sp = index(line, "\t")
            sp2 = index(line, " ")
            if (sp == 0 || (sp2 > 0 && sp2 < sp)) {
                sp = sp2
            }
            if (sp > 0) {
                mnem = substr(line, 1, sp - 1)
                ops = substr(line, sp + 1)
                sub(/^[[:space:]]+/, "", ops)
            }
            lmnem = tolower(mnem)
            lops = tolower(ops)

            if (lops ~ /(^|[^a-z0-9_])z[0-9]+\.[bhsdq]([^a-z0-9_]|$)/ ||
                lops ~ /(^|[^a-z0-9_])p[0-9]+(\.[bhsdq]|\/[mz])([^a-z0-9_]|$)/ ||
                lmnem ~ /^(rdvl|addvl|addpl|whilelo|whilelt|whilele|whilels|whilehi|whilehs|ptrue|pfalse|cnt[bhwd]|inc[bhwd]|dec[bhwd])$/) {
                sve++
                if (verbose == "1" && sve <= 5) {
                    printf("SAMPLE[SVE]: %s\n", $0) > "/dev/stderr"
                }
            }

            if (lmnem ~ /^(cpyfp|cpyfm|cpyfe|cpyp|cpym|cpye|setp|setm|sete|setgp|setgm|setge)(r?(t|n|wt|wn|tn)?)$/) {
                mops++
                if (verbose == "1" && mops <= 5) {
                    printf("SAMPLE[MOPS]: %s\n", $0) > "/dev/stderr"
                }
            }

            if (lmnem ~ /^(cnt|ctz|abs|smax|smin|umax|umin)$/ &&
                lops ~ /^[wx]([0-9]+|zr)[[:space:]]*,/) {
                cssc++
                if (verbose == "1" && cssc <= 5) {
                    printf("SAMPLE[CSSC]: %s\n", $0) > "/dev/stderr"
                }
            }
            next
        }
        END {
            printf("%d %d %d %d\n", sve, mops, cssc, insns)
        }
    ')"
    pipe_rc=$?
    set -e

    if [[ "$pipe_rc" -ne 0 ]]; then
        echo "[FAIL] $base: disassembly failed (rc=$pipe_rc)" >&2
        if [[ -s "$tmp_err" ]]; then
            cat "$tmp_err" >&2
        fi
        rm -f "$tmp_err"
        overall_rc=1
        continue
    fi
    rm -f "$tmp_err"

    read -r sve_count mops_count cssc_count insn_count <<< "$counts"
    if [[ "$sve_count" -eq 0 && "$mops_count" -eq 0 && "$cssc_count" -eq 0 ]]; then
        echo "[PASS] $base: SVE=0 MOPS=0 CSSC=0 (insns=$insn_count)"
    else
        echo "[FAIL] $base: SVE=$sve_count MOPS=$mops_count CSSC=$cssc_count (insns=$insn_count)"
        overall_rc=1
    fi
done

exit "$overall_rc"
