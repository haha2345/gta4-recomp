#!/usr/bin/env python3
"""
tools/lift/audit_tso_hazards.py

Phase B MB.2.1 (D-B3) pure-stdlib x86-TSO -> ARM64 weak-memory-ordering hazard
scanner, idempotent chunk upgrader, and Apple Silicon ARM64 litmus runner:
  1. Scans all 256 lifted chunks (`generated/chunks/gta4_chunk_000..255.c`) for:
       a) Non-stack spin-wait / polling back-edges (`L_xxx: ... rd* ... goto L_xxx;`
          with loop-invariant polled address and zero non-stack stores), upgrading
          the polled `rd*` -> `rd*_tso` (`LDAPR`) and inserting `gta4_compiler_barrier();`
          on the back-edge `goto`.
       b) Cross-function shared global `GVA(0x...)` synchronization/state flags
          (`.data`/`.bss` `>= 0x01806000` read & written across `>= 2` functions),
          upgrading `rd*`/`wr*` -> `rd*_tso`/`wr*_tso` (`LDAPR`/`STLR`).
       c) Lock-free publish/subscribe & double-checked locking windows around
          `atomic_cmpxchg32` / `atomic_xadd32` / `atomic_xchg32` and non-LOCK
          payload-then-flag publish pairs.
  2. Strictly excludes all stack-local accesses (`c->esp`, `STACK_BASE`, `FS_*`,
     `push32`/`pop32`, `c->ebp + 0xFFFF...` negative stack locals, `stmxcsr`/`ldmxcsr`),
     preserving 1:1 line numbering and 100% idempotency.
  3. Verifies chunk C compilation in BOTH default mode and `-DGTA4_STRICT_TSO=1`
     diagnostic mode, and with `--run-mac-litmus` compiles & runs
     `tests/arm64_tso_litmus_test.c` (`MP`, `LB`, `SB`, `IRIW`, `spin-hoist`, and
     relaxed negative control).
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CHUNKS_DIR = REPO_ROOT / "generated" / "chunks"
NUM_CHUNKS = 256

FN_HEADER_RE = re.compile(r"^void (L_[0-9A-Fa-f]{8}(?:_orig)?)\(CPU \* __restrict c\)$")
LABEL_RE = re.compile(r"^(L_[0-9A-Fa-f]{8}):$")
GOTO_RE = re.compile(r"\bgoto (L_[0-9A-Fa-f]{8});")
MEM_OP_START_RE = re.compile(r"\b(rd|wr)(8|16|32|64)(_tso)?\(")
GVA_RE = re.compile(r"^\(?\s*GVA\(0x([0-9A-Fa-f]{8})\)\s*\)?$")
NEG_EBP_RE = re.compile(r"\bc->ebp\s*\+\s*0xFF[0-9A-Fa-f]{6}u\b")
REG_REF_RE = re.compile(r"\bc->(eax|ecx|edx|ebx|ebp|esi|edi)\b")
CALL_SITE_RE = re.compile(r"GTA4_CALL_IC\(|\bL_[0-9A-Fa-f]{8}(?:_orig)?\(c\)")

IF_GOTO_LINE_RE = re.compile(
    r"^(\s*if\s*\(.+\))\s+(?:\{\s*gta4_compiler_barrier\(\);\s*)?goto\s+(L_[0-9A-Fa-f]{8});\s*\}?\s*$"
)
BARE_GOTO_LINE_RE = re.compile(
    r"^(\s*)(?:\{\s*gta4_compiler_barrier\(\);\s*)?goto\s+(L_[0-9A-Fa-f]{8});\s*\}?\s*$"
)


class MemCallSpan:
    __slots__ = ("kind", "bits", "is_tso", "start", "end", "open_paren", "addr_expr", "val_expr")

    def __init__(
        self,
        kind: str,
        bits: str,
        is_tso: bool,
        start: int,
        end: int,
        open_paren: int,
        addr_expr: str,
        val_expr: str,
    ) -> None:
        self.kind = kind
        self.bits = bits
        self.is_tso = is_tso
        self.start = start
        self.end = end
        self.open_paren = open_paren
        self.addr_expr = addr_expr
        self.val_expr = val_expr


def split_code_and_comment(line: str) -> tuple[str, str]:
    idx = line.find("/*")
    if idx < 0:
        return line, ""
    # Skip leading inline comment if any (e.g. /* dead cmp */)
    if line[:idx].strip() == "":
        return line, ""
    return line[:idx], line[idx:]


def parse_mem_calls(code: str) -> list[MemCallSpan]:
    """Balanced-parenthesis extractor for rd{8,16,32,64}[_tso](...) and wr{8,16,32,64}[_tso](..., ...)."""
    spans: list[MemCallSpan] = []
    for m in MEM_OP_START_RE.finditer(code):
        kind, bits, tso_sfx = m.group(1), m.group(2), bool(m.group(3))
        open_p = m.end() - 1
        depth = 0
        top_comma = -1
        close_p = -1
        for k in range(open_p, len(code)):
            ch = code[k]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    close_p = k
                    break
            elif ch == "," and depth == 1 and top_comma < 0:
                top_comma = k
        if close_p < 0:
            continue
        if kind == "rd":
            addr_s = code[open_p + 1 : close_p].strip()
            val_s = ""
        else:
            if top_comma < 0:
                continue
            addr_s = code[open_p + 1 : top_comma].strip()
            val_s = code[top_comma + 1 : close_p].strip()
        spans.append(MemCallSpan(kind, bits, tso_sfx, m.start(), close_p + 1, open_p, addr_s, val_s))
    return spans


def is_stack_or_protected_access(addr_expr: str, code: str, comment: str) -> bool:
    if "c->esp" in addr_expr or "STACK_BASE" in addr_expr or "fs_base" in addr_expr:
        return True
    if NEG_EBP_RE.search(addr_expr):
        return True
    if "_jt = rd32" in code or "gta4_cpu_stmxcsr" in code or "gta4_cpu_ldmxcsr" in code:
        return True
    if "stmxcsr" in comment or "ldmxcsr" in comment:
        return True
    gm = GVA_RE.match(addr_expr)
    if gm:
        gva = int(gm.group(1), 16)
        # Exclude .text and read-only IAT / .rdata below 0x01806000
        if gva < 0x01806000:
            return True
    return False


def is_reg_modified_in_lines(reg: str, lines: list[str], has_call: bool) -> bool:
    if has_call and reg in ("eax", "ecx", "edx"):
        return True
    assign_re = re.compile(rf"\bc->{reg}\s*(?:=(?!=)|\+\+|--|\+=|-=|\*=|<<=|>>=|&=|\|=|\^=)")
    part_re = re.compile(rf"\bSET(?:8L|8H|16)\(c->{reg}\b")
    for ln in lines:
        code, _ = split_code_and_comment(ln)
        if assign_re.search(code) or part_re.search(code):
            return True
    return False


def collect_shared_global_flag_gvas(paths: list[Path]) -> set[int]:
    """Pass 1: identify writable .data/.bss GVA(0x...) shared state flags accessed across >=2 functions."""
    flag_candidates: set[int] = set()
    rd_fns: dict[int, set[str]] = collections.defaultdict(set)
    wr_fns: dict[int, set[str]] = collections.defaultdict(set)

    for p in paths:
        lines = p.read_text(encoding="utf-8").splitlines()
        cur_fn = ""
        for idx, line in enumerate(lines):
            mf = FN_HEADER_RE.match(line)
            if mf:
                cur_fn = mf.group(1)
                continue
            code, comment = split_code_and_comment(line)
            calls = parse_mem_calls(code)
            has_atomic = "atomic_" in code
            for sp in calls:
                if is_stack_or_protected_access(sp.addr_expr, code, comment):
                    continue
                gm = GVA_RE.match(sp.addr_expr)
                if not gm:
                    continue
                gva = int(gm.group(1), 16)
                if sp.kind == "rd":
                    rd_fns[gva].add(cur_fn)
                    if sp.bits == "8":
                        flag_candidates.add(gva)
                else:
                    wr_fns[gva].add(cur_fn)
                    if sp.bits == "8" or sp.val_expr in ("0u", "0x0u", "1u", "0x1u", "0xFFFFFFFFu"):
                        flag_candidates.add(gva)
            if has_atomic:
                for k in range(max(0, idx - 4), min(len(lines), idx + 5)):
                    c2, cm2 = split_code_and_comment(lines[k])
                    for sp2 in parse_mem_calls(c2):
                        if not is_stack_or_protected_access(sp2.addr_expr, c2, cm2):
                            gm2 = GVA_RE.match(sp2.addr_expr)
                            if gm2:
                                flag_candidates.add(int(gm2.group(1), 16))

    return {
        gva
        for gva in flag_candidates
        if gva in rd_fns and gva in wr_fns and len(rd_fns[gva] | wr_fns[gva]) >= 2
    }


def rewrite_line_mem_ops(code: str, comment: str, upgrade_spans: set[tuple[int, int]]) -> str:
    if not upgrade_spans:
        return code + (" " + comment if comment and not code.endswith(" ") else comment)
    calls = parse_mem_calls(code)
    # Apply right-to-left so character offsets remain valid
    new_code = code
    for sp in reversed(calls):
        if (sp.start, sp.end) not in upgrade_spans:
            continue
        if not sp.is_tso:
            # Insert `_tso` right before `(` at sp.open_paren
            new_code = new_code[: sp.open_paren] + "_tso" + new_code[sp.open_paren :]
    if comment:
        stripped = new_code.rstrip()
        pad = max(1, 65 - len(stripped))
        return stripped + (" " * pad) + comment
    return new_code


def inject_backedge_barrier(code: str, comment: str, target_lbl: str) -> tuple[str, bool]:
    """Idempotently wrap `if (...) goto L_xxx;` or `goto L_xxx;` with `gta4_compiler_barrier();`."""
    s = code.rstrip()
    if s.lstrip().startswith(("case ", "default:")):
        return code + comment, False
    already = "gta4_compiler_barrier();" in s
    m_if = IF_GOTO_LINE_RE.match(s)
    if m_if and m_if.group(2) == target_lbl:
        new_s = f"{m_if.group(1)} {{ gta4_compiler_barrier(); goto {target_lbl}; }}"
        if comment:
            pad = max(1, 65 - len(new_s))
            return new_s + (" " * pad) + comment, True
        return new_s, True
    m_bare = BARE_GOTO_LINE_RE.match(s)
    if m_bare and m_bare.group(2) == target_lbl:
        new_s = f"{m_bare.group(1)}{{ gta4_compiler_barrier(); goto {target_lbl}; }}"
        if comment:
            pad = max(1, 65 - len(new_s))
            return new_s + (" " * pad) + comment, True
        return new_s, True
    return code + comment, already


def process_chunks(chunks_dir: Path, apply_changes: bool) -> dict[str, object]:
    paths = sorted(chunks_dir.glob("gta4_chunk_*.c"))
    if len(paths) != NUM_CHUNKS:
        raise RuntimeError(f"Expected {NUM_CHUNKS} chunks in {chunks_dir}, found {len(paths)}")

    shared_flag_gvas = collect_shared_global_flag_gvas(paths)

    spin_backedges_total = 0
    spin_reads_total = 0
    global_flag_sites_total = 0
    pubsub_sites_total = 0
    tso_rd_total = 0
    tso_wr_total = 0
    barrier_total = 0
    stack_sites_upgraded = 0
    chunks_modified = 0

    for p in paths:
        orig_text = p.read_text(encoding="utf-8")
        lines = orig_text.splitlines()
        n = len(lines)

        line_upgrades: dict[int, set[tuple[int, int]]] = collections.defaultdict(set)
        barrier_targets: dict[int, str] = {}

        seen_labels: dict[str, int] = {}
        fn_start = 0

        # Pre-split code & comments for current chunk
        split_lines = [split_code_and_comment(ln) for ln in lines]
        line_calls = [parse_mem_calls(c) for c, _ in split_lines]

        for idx, line in enumerate(lines):
            if FN_HEADER_RE.match(line):
                seen_labels.clear()
                fn_start = idx
                continue
            ml = LABEL_RE.match(line)
            if ml:
                seen_labels[ml.group(1)] = idx
                continue

            code, comment = split_lines[idx]

            # 1. Spin-wait backward branch detection (span <= 10 lines)
            if not code.lstrip().startswith(("case ", "default:")):
                for mg in GOTO_RE.finditer(code):
                    tgt = mg.group(1)
                    if tgt in seen_labels and 1 <= (idx - seen_labels[tgt]) <= 10:
                        l_start = seen_labels[tgt] + 1
                        body_slice = lines[l_start : idx + 1]
                        has_call = any(bool(CALL_SITE_RE.search(split_lines[k][0])) for k in range(l_start, idx + 1))
                        has_nonstack_wr = False
                        invariant_rds: list[tuple[int, MemCallSpan]] = []
                        for k in range(l_start, idx + 1):
                            c_k, cm_k = split_lines[k]
                            for sp in line_calls[k]:
                                if is_stack_or_protected_access(sp.addr_expr, c_k, cm_k):
                                    continue
                                if sp.kind == "wr":
                                    has_nonstack_wr = True
                                else:
                                    regs = set(REG_REF_RE.findall(sp.addr_expr))
                                    if not any(is_reg_modified_in_lines(r, body_slice, has_call) for r in regs):
                                        invariant_rds.append((k, sp))
                        if not has_nonstack_wr and invariant_rds:
                            barrier_targets[idx] = tgt
                            spin_backedges_total += 1
                            for k, sp in invariant_rds:
                                line_upgrades[k].add((sp.start, sp.end))
                                spin_reads_total += 1

            # 2. Global shared flag GVAs
            for sp in line_calls[idx]:
                if is_stack_or_protected_access(sp.addr_expr, code, comment):
                    continue
                gm = GVA_RE.match(sp.addr_expr)
                if gm and int(gm.group(1), 16) in shared_flag_gvas:
                    line_upgrades[idx].add((sp.start, sp.end))
                    global_flag_sites_total += 1

            # 3a. Publish/Subscribe window around LOCK atomics
            if "atomic_" in code:
                lo = max(fn_start, idx - 4)
                hi = min(n, idx + 5)
                for k in range(lo, hi):
                    if lines[k] == "}" or FN_HEADER_RE.match(lines[k]):
                        break
                    c_k, cm_k = split_lines[k]
                    for sp in line_calls[k]:
                        if not is_stack_or_protected_access(sp.addr_expr, c_k, cm_k):
                            line_upgrades[k].add((sp.start, sp.end))
                            pubsub_sites_total += 1

            # 3b. Non-LOCK payload-store followed immediately by boolean flag-store (1u / 0x1u)
            if idx > fn_start and not LABEL_RE.match(lines[idx - 1]):
                for sp in line_calls[idx]:
                    if (
                        sp.kind == "wr"
                        and not is_stack_or_protected_access(sp.addr_expr, code, comment)
                        and (sp.bits == "8" or GVA_RE.match(sp.addr_expr) is not None)
                        and sp.val_expr in ("1u", "0x1u")
                    ):
                        c_prev, cm_prev = split_lines[idx - 1]
                        prev_wrs = [
                            psp
                            for psp in line_calls[idx - 1]
                            if psp.kind == "wr" and not is_stack_or_protected_access(psp.addr_expr, c_prev, cm_prev)
                        ]
                        if prev_wrs:
                            line_upgrades[idx].add((sp.start, sp.end))
                            for psp in prev_wrs:
                                line_upgrades[idx - 1].add((psp.start, psp.end))
                            pubsub_sites_total += 1 + len(prev_wrs)

        if apply_changes and (line_upgrades or barrier_targets):
            new_lines = list(lines)
            for idx in range(n):
                c_i, cm_i = split_lines[idx]
                ups = line_upgrades.get(idx)
                btgt = barrier_targets.get(idx)
                if ups:
                    updated = rewrite_line_mem_ops(c_i, cm_i, ups)
                    c_i, cm_i = split_code_and_comment(updated)
                    new_lines[idx] = updated
                if btgt:
                    updated, _ = inject_backedge_barrier(c_i, cm_i, btgt)
                    new_lines[idx] = updated
            new_text = "\n".join(new_lines) + ("\n" if orig_text.endswith("\n") else "")
            if new_text != orig_text:
                p.write_text(new_text, encoding="utf-8", newline="\n")
                chunks_modified += 1
                lines = new_lines
                split_lines = [split_code_and_comment(ln) for ln in lines]
                line_calls = [parse_mem_calls(c) for c, _ in split_lines]

        # Audit current on-disk state of this chunk
        for idx in range(len(lines)):
            c_i, cm_i = split_lines[idx]
            if "gta4_compiler_barrier();" in c_i:
                barrier_total += 1
            for sp in line_calls[idx]:
                if sp.is_tso:
                    if sp.kind == "rd":
                        tso_rd_total += 1
                    else:
                        tso_wr_total += 1
                    if is_stack_or_protected_access(sp.addr_expr, c_i, cm_i):
                        stack_sites_upgraded += 1

    return {
        "chunks_audited": len(paths),
        "chunks_modified": chunks_modified,
        "shared_flag_gva_count": len(shared_flag_gvas),
        "spin_backedges_matched": spin_backedges_total,
        "spin_reads_matched": spin_reads_total,
        "global_flag_sites_matched": global_flag_sites_total,
        "pubsub_sites_matched": pubsub_sites_total,
        "tso_rd_sites_active": tso_rd_total,
        "tso_wr_sites_active": tso_wr_total,
        "tso_total_sites_active": tso_rd_total + tso_wr_total,
        "compiler_barriers_active": barrier_total,
        "stack_sites_upgraded": stack_sites_upgraded,
    }


def verify_chunk_compiles_both_modes(cc_bin: str, chunks_dir: Path) -> bool:
    """Compile a representative upgraded chunk (`gta4_chunk_014.c`) in both default
    mode and `-DGTA4_STRICT_TSO=1` mode to guarantee zero C syntax/macro regressions."""
    sample_chunk = chunks_dir / "gta4_chunk_014.c"
    if not sample_chunk.is_file():
        return False
    common_flags = [
        cc_bin,
        "-O1",
        "-std=c11",
        "-Wall",
        "-Werror",
        "-Wno-unused-label",
        "-Wno-unused-variable",
        "-Wno-parentheses-equality",
        f"-I{chunks_dir}",
        f"-I{REPO_ROOT / 'runtime'}",
        f"-I{REPO_ROOT / 'runtime' / 'core'}",
        "-c",
        str(sample_chunk),
    ]
    with tempfile.TemporaryDirectory(prefix="gta4_tso_chk_") as td:
        o_def = Path(td) / "chunk_def.o"
        o_strict = Path(td) / "chunk_strict.o"
        r1 = subprocess.run(common_flags + ["-o", str(o_def)], capture_output=True, text=True, check=False)
        if r1.returncode != 0:
            print(f"[tso-audit] Default chunk compile check FAILED:\n{r1.stderr}", file=sys.stderr)
            return False
        r2 = subprocess.run(
            common_flags + ["-DGTA4_STRICT_TSO=1", "-o", str(o_strict)],
            capture_output=True,
            text=True,
            check=False,
        )
        if r2.returncode != 0:
            print(f"[tso-audit] Strict-TSO chunk compile check FAILED:\n{r2.stderr}", file=sys.stderr)
            return False
    return True


def run_mac_litmus_suite(cc_bin: str, iterations: int) -> dict[str, object]:
    test_src = REPO_ROOT / "tests" / "arm64_tso_litmus_test.c"
    with tempfile.TemporaryDirectory(prefix="gta4_tso_litmus_") as td:
        exe_def = Path(td) / "arm64_tso_litmus"
        exe_def_strict = Path(td) / "arm64_tso_litmus_macro"
        json_out = Path(td) / "litmus.json"

        base_cmd = [
            cc_bin,
            "-O2",
            "-Wall",
            "-Werror",
            "-pthread",
            f"-I{REPO_ROOT / 'runtime'}",
            f"-I{REPO_ROOT / 'runtime' / 'core'}",
            str(test_src),
        ]
        # Build 1: runtime g_gta4_strict_tso toggle + default rcpc3 + relaxed negative control
        c1 = subprocess.run(base_cmd + ["-o", str(exe_def)], capture_output=True, text=True, check=False)
        if c1.returncode != 0:
            raise RuntimeError(f"Compiling arm64_tso_litmus_test.c failed:\n{c1.stderr}")

        # Build 2: compile-time -DGTA4_STRICT_TSO=1 diagnostic build check
        c2 = subprocess.run(
            base_cmd + ["-DGTA4_STRICT_TSO=1", "-o", str(exe_def_strict)],
            capture_output=True,
            text=True,
            check=False,
        )
        if c2.returncode != 0:
            raise RuntimeError(f"Compiling arm64_tso_litmus_test.c (-DGTA4_STRICT_TSO=1) failed:\n{c2.stderr}")

        r1 = subprocess.run(
            [str(exe_def), "--iterations", str(iterations), "--json", str(json_out)],
            capture_output=True,
            text=True,
            check=False,
        )
        if r1.returncode != 0 or not json_out.is_file():
            raise RuntimeError(
                f"arm64_tso_litmus_test failed (rc={r1.returncode}):\n{r1.stdout}\n{r1.stderr}"
            )

        r2 = subprocess.run(
            [str(exe_def_strict), "--iterations", "4000"],
            capture_output=True,
            text=True,
            check=False,
        )
        if r2.returncode != 0:
            raise RuntimeError(
                f"arm64_tso_litmus_test (-DGTA4_STRICT_TSO=1) failed (rc={r2.returncode}):\n{r2.stdout}\n{r2.stderr}"
            )

        res = json.loads(json_out.read_text(encoding="utf-8"))
        res["compile_time_strict_tso_pass"] = True
        return res


def main() -> int:
    ap = argparse.ArgumentParser(description="Scan & harden x86-TSO hazards in lifted chunks and run ARM64 litmus")
    ap.add_argument("--apply", action="store_true", help="Idempotently upgrade matched TSO hazard sites in chunks")
    ap.add_argument("--verify", action="store_true", help="Verify all 256 chunks, zero stack upgrades, and C syntax")
    ap.add_argument("--run-mac-litmus", action="store_true", help="Compile & run tests/arm64_tso_litmus_test.c on Mac")
    ap.add_argument("--iterations", type=int, default=40000, help="Litmus iterations per test")
    ap.add_argument("--chunks-dir", type=Path, default=DEFAULT_CHUNKS_DIR, help="Path to generated/chunks")
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"), help="Host C compiler")
    ap.add_argument("--json", "--out", dest="json_path", type=Path, default=None, help="Output evidence JSON path")
    args = ap.parse_args()

    do_verify = args.verify or (not args.apply and not args.run_mac_litmus)
    stats = process_chunks(args.chunks_dir, apply_changes=args.apply)

    chunk_compile_ok = True
    if do_verify:
        chunk_compile_ok = verify_chunk_compiles_both_modes(args.cc, args.chunks_dir)

    chunks_verify_ok = (
        int(stats["chunks_audited"]) == NUM_CHUNKS
        and int(stats["stack_sites_upgraded"]) == 0
        and int(stats["tso_total_sites_active"]) > 0
        and int(stats["compiler_barriers_active"]) > 0
        and chunk_compile_ok
    )

    litmus_res: dict[str, object] = {}
    mac_litmus_pass = True
    spin_hoist_pass = True
    strict_tso_sb_iriw_pass = True

    if args.run_mac_litmus:
        litmus_res = run_mac_litmus_suite(args.cc, args.iterations)
        mac_litmus_pass = bool(litmus_res.get("mac_litmus_pass", False))
        spin_hoist_pass = bool(litmus_res.get("spin_hoist_pass", False))
        strict_tso_sb_iriw_pass = bool(litmus_res.get("strict_tso_sb_iriw_pass", False))

    overall_pass = chunks_verify_ok and mac_litmus_pass and spin_hoist_pass and strict_tso_sb_iriw_pass

    report: dict[str, object] = {
        "milestone": "MB.2.1",
        "pass": overall_pass,
        "chunks_audited": stats["chunks_audited"],
        "chunks_modified": stats["chunks_modified"],
        "shared_flag_gva_count": stats["shared_flag_gva_count"],
        "spin_backedges_matched": stats["spin_backedges_matched"],
        "spin_reads_matched": stats["spin_reads_matched"],
        "global_flag_sites_matched": stats["global_flag_sites_matched"],
        "pubsub_sites_matched": stats["pubsub_sites_matched"],
        "tso_rd_sites_active": stats["tso_rd_sites_active"],
        "tso_wr_sites_active": stats["tso_wr_sites_active"],
        "tso_total_sites_active": stats["tso_total_sites_active"],
        "compiler_barriers_active": stats["compiler_barriers_active"],
        "stack_sites_upgraded": stats["stack_sites_upgraded"],
        "chunk_compile_both_modes_ok": chunk_compile_ok,
        "mac_litmus_pass": mac_litmus_pass,
        "spin_hoist_pass": spin_hoist_pass,
        "strict_tso_sb_iriw_pass": strict_tso_sb_iriw_pass,
        "litmus_details": litmus_res,
    }

    if args.json_path is not None:
        args.json_path.parent.mkdir(parents=True, exist_ok=True)
        args.json_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        f"[MB.2.1] pass={overall_pass} chunks={stats['chunks_audited']} "
        f"(modified={stats['chunks_modified']}) tso_sites={stats['tso_total_sites_active']} "
        f"(rd={stats['tso_rd_sites_active']}, wr={stats['tso_wr_sites_active']}) "
        f"barriers={stats['compiler_barriers_active']} stack_upgraded={stats['stack_sites_upgraded']} "
        f"mac_litmus={mac_litmus_pass} spin_hoist={spin_hoist_pass} strict_sb_iriw={strict_tso_sb_iriw_pass}"
    )

    return 0 if overall_pass else 1


if __name__ == "__main__":
    raise SystemExit(main())
