#!/usr/bin/env python3
"""PreToolUse safety guard hook for GTA IV Recomp (Y700).

Pure Python 3 stdlib. Reads Antigravity PreToolUse JSON payload on stdin and
emits protojson camelCase decision on stdout:
  - deny      : destructive operations targeting the external player save vault
                (_y700_userdata root, _y700_userdata/saves, _y700_userdata/backups)
  - force_ask : git push, or uninstalling com.gta4recomp on device
  - allow     : everything else (including qa_sandbox cleanup and read-only ops)

Run `--self-test` to execute fault-injection and positive-control verification.
"""
from __future__ import annotations

import json
import os
import re
import shlex
import sys
from typing import Dict, List, Optional, Tuple

PROTECTED_VAULT_RE = re.compile(
    r"(?:^|[\s/'\"=:])_y700_userdata(?:/(?:saves|backups)(?:/|$|[\s'\"])|/?(?:$|[\s'\"]))"
)
SAFE_VAULT_SUBPATH_RE = re.compile(r"_y700_userdata/(?:qa_sandbox|telemetry)(?:/|$)")
DESTRUCTIVE_PY_RE = re.compile(r"\b(?:rmtree|remove|unlink)\b")
GIT_OPTS_WITH_ARG = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--config-env"}
SHELL_BINS = {"sh", "bash", "zsh", "dash"}
DESTRUCTIVE_BINS = {"rm", "rmdir", "unlink", "shred"}
PYTHON_BINS = {"python", "python3"}


def _split_segments(cmd: str) -> List[List[str]]:
    """Tokenize a shell command string into simple command segments."""
    try:
        lexer = shlex.shlex(cmd, posix=True, punctuation_chars=";&|\n")
        lexer.whitespace_split = True
        tokens = list(lexer)
    except ValueError:
        # Fallback for unbalanced quotes: split conservatively on line/semicolon
        tokens = re.findall(r"[^\s;&|]+|[;&|]", cmd)

    segments: List[List[str]] = []
    cur: List[str] = []
    for tok in tokens:
        if tok in {";", "&&", "||", "|", "&", "\n"} or all(c in ";&|\n" for c in tok):
            if cur:
                segments.append(cur)
                cur = []
        else:
            cur.append(tok)
    if cur:
        segments.append(cur)
    return segments


def _strip_env_wrappers(seg: List[str]) -> List[str]:
    """Drop leading VAR=VAL assignments, env, sudo, command, exec, timeout."""
    idx = 0
    while idx < len(seg):
        tok = seg[idx]
        if re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", tok):
            idx += 1
            continue
        base = os.path.basename(tok)
        if base in {"env", "command", "exec", "nohup", "nice"}:
            idx += 1
            continue
        if base == "timeout" and idx + 1 < len(seg):
            idx += 2
            continue
        break
    return seg[idx:]


def _is_protected_vault_target(token: str) -> bool:
    if "_y700_userdata" not in token:
        return False
    if SAFE_VAULT_SUBPATH_RE.search(token):
        return False
    return bool(PROTECTED_VAULT_RE.search(token))


def _check_git_push(seg: List[str]) -> Optional[Tuple[str, str]]:
    if not seg or os.path.basename(seg[0]) != "git":
        return None
    i = 1
    while i < len(seg):
        tok = seg[i]
        if tok in GIT_OPTS_WITH_ARG:
            i += 2
            continue
        if tok.startswith("-"):
            i += 1
            continue
        if tok == "push":
            return (
                "force_ask",
                "Safety hook: `git push` always requires explicit user confirmation.",
            )
        return None
    return None


def _check_adb_or_pm(seg: List[str], depth: int) -> Optional[Tuple[str, str]]:
    if not seg:
        return None
    head = seg[0]
    base = os.path.basename(head).strip("\"'")

    # Direct `pm uninstall com.gta4recomp` inside adb shell
    if base == "pm" and len(seg) >= 3 and seg[1] == "uninstall":
        if any("com.gta4recomp" in t for t in seg[2:]):
            return (
                "force_ask",
                "Safety hook: uninstalling `com.gta4recomp` requires explicit user confirmation.",
            )

    is_adb = base == "adb" or head in {"$ADB", "${ADB}", "$ADB_BIN", "${ADB_BIN}"}
    if not is_adb:
        return None

    # Skip adb global options (-s serial, -H host, -P port, -t id, -d/-e)
    i = 1
    while i < len(seg):
        tok = seg[i]
        if tok in {"-s", "-H", "-P", "-t", "-L"}:
            i += 2
            continue
        if tok.startswith("-"):
            i += 1
            continue
        break

    if i >= len(seg):
        return None
    sub = seg[i]
    rest = seg[i + 1 :]
    if sub == "uninstall" and any("com.gta4recomp" in t for t in rest):
        return (
            "force_ask",
            "Safety hook: `adb uninstall com.gta4recomp` requires explicit user confirmation.",
        )
    if sub == "shell" and rest and depth < 4:
        inner = " ".join(rest)
        return evaluate_command(inner, depth=depth + 1)
    return None


def _check_destructive_vault(seg: List[str]) -> Optional[Tuple[str, str]]:
    if not seg:
        return None
    base = os.path.basename(seg[0])
    if base in DESTRUCTIVE_BINS:
        for arg in seg[1:]:
            if arg.startswith("-"):
                continue
            if _is_protected_vault_target(arg):
                return (
                    "deny",
                    "Safety hook: blocked destructive command targeting external player save vault "
                    "(`_y700_userdata`, `_y700_userdata/saves`, or `_y700_userdata/backups`). "
                    "Use `_y700_userdata/qa_sandbox/` for automated QA runs.",
                )
    if base in PYTHON_BINS or base.startswith("python3."):
        for idx, tok in enumerate(seg[1:], 1):
            if tok == "-c" and idx + 1 < len(seg):
                code = seg[idx + 1]
                if (
                    DESTRUCTIVE_PY_RE.search(code)
                    and "_y700_userdata" in code
                    and not SAFE_VAULT_SUBPATH_RE.search(code)
                    and PROTECTED_VAULT_RE.search(code)
                ):
                    return (
                        "deny",
                        "Safety hook: blocked destructive Python call targeting external player save vault.",
                    )
    return None


def evaluate_command(cmd: str, depth: int = 0) -> Optional[Tuple[str, str]]:
    if not cmd or depth > 4:
        return None

    ask_hit: Optional[Tuple[str, str]] = None
    for raw_seg in _split_segments(cmd):
        seg = _strip_env_wrappers(raw_seg)
        if not seg:
            continue

        # Hard deny checks take highest precedence
        hit = _check_destructive_vault(seg)
        if hit and hit[0] == "deny":
            return hit

        base = os.path.basename(seg[0])
        if base in SHELL_BINS:
            for idx, tok in enumerate(seg[1:], 1):
                if tok in {"-c", "-lc", "-ec"} and idx + 1 < len(seg):
                    nested = evaluate_command(seg[idx + 1], depth=depth + 1)
                    if nested:
                        if nested[0] == "deny":
                            return nested
                        ask_hit = ask_hit or nested

        adb_hit = _check_adb_or_pm(seg, depth)
        if adb_hit:
            if adb_hit[0] == "deny":
                return adb_hit
            ask_hit = ask_hit or adb_hit

        git_hit = _check_git_push(seg)
        if git_hit:
            ask_hit = ask_hit or git_hit

    return ask_hit


def evaluate_payload(payload: Dict[str, object]) -> Dict[str, str]:
    tool_call = payload.get("toolCall")
    if not isinstance(tool_call, dict):
        return {"decision": "allow"}
    name = tool_call.get("name", "")
    if name != "run_command":
        return {"decision": "allow"}
    args = tool_call.get("args")
    if not isinstance(args, dict):
        return {"decision": "allow"}
    cmd = args.get("CommandLine") or args.get("commandLine") or ""
    if not isinstance(cmd, str):
        return {"decision": "allow"}

    result = evaluate_command(cmd)
    if result is None:
        return {"decision": "allow"}
    decision, reason = result
    return {"decision": decision, "reason": reason}


def run_self_test() -> int:
    fault_cases = [
        ("git push origin main", "force_ask"),
        ("cd gta4-recomp && git -C . push --tags", "force_ask"),
        ("bash -c 'set -euo pipefail; git push'", "force_ask"),
        ("rm -rf /sdcard/Download/GTAIV/_y700_userdata/saves", "deny"),
        ("rm -f /sdcard/Download/GTAIV/_y700_userdata/backups/latest.tar", "deny"),
        ("rm -rf /sdcard/Download/GTAIV/_y700_userdata", "deny"),
        ('"$ADB" shell "rm -rf /sdcard/Download/GTAIV/_y700_userdata/saves"', "deny"),
        ("python3 -c \"import shutil; shutil.rmtree('/sdcard/Download/GTAIV/_y700_userdata/saves')\"", "deny"),
        ("adb uninstall com.gta4recomp", "force_ask"),
        ('"$ADB" shell pm uninstall com.gta4recomp', "force_ask"),
    ]
    positive_controls = [
        "git status --short",
        'git commit -m "chore: never run git push without instruction"',
        'grep -rn "_y700_userdata/saves" AGENTS.md',
        'rm -rf /sdcard/Download/GTAIV/_y700_userdata/qa_sandbox',
        '"$ADB" shell "rm -rf /sdcard/Download/GTAIV/_y700_userdata/qa_sandbox/*"',
        '"$ADB" pull /sdcard/Download/GTAIV/_y700_userdata/saves /tmp/backup',
        "python3 -c \"print('_y700_userdata/saves ok')\"",
        "bash tools/qa/run_l0_ci.sh --phase A",
    ]

    failures: List[str] = []
    for cmd, expected in fault_cases:
        out = evaluate_payload({"toolCall": {"name": "run_command", "args": {"CommandLine": cmd}}})
        if out.get("decision") != expected:
            failures.append(f"FAULT-MISS: {cmd!r} -> got {out!r}, expected {expected!r}")

    for cmd in positive_controls:
        out = evaluate_payload({"toolCall": {"name": "run_command", "args": {"CommandLine": cmd}}})
        if out.get("decision") != "allow":
            failures.append(f"FALSE-POSITIVE: {cmd!r} -> got {out!r}, expected 'allow'")

    if failures:
        for f in failures:
            print(f, file=sys.stderr)
        return 1

    print(
        f"[safety_guard] self-test OK: fault_caught={len(fault_cases)}/{len(fault_cases)}, "
        f"positive_controls={len(positive_controls)}/{len(positive_controls)}"
    )
    return 0


def main() -> int:
    if "--self-test" in sys.argv[1:]:
        return run_self_test()

    raw = sys.stdin.read().strip()
    if not raw:
        print(json.dumps({"decision": "allow"}))
        return 0
    try:
        payload = json.loads(raw)
    except json.JSONDecodeError:
        print(json.dumps({"decision": "allow"}))
        return 0
    print(json.dumps(evaluate_payload(payload), ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
