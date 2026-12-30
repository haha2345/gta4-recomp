#!/usr/bin/env python3
"""
tools/lift/optimize_chunks_p0.py

In-place idempotent optimizer & verifier over generated/chunks/gta4_chunk_000..255.c:
  1. Guards `_gta4_m = g_gta4_mem_base` under `#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)`
     so lifted chunks use pinned register x28 with zero GOT reloads.
  2. Converts indirect jump-table `if (_jt == GVA(0x...)) goto L_...;` chains into
     dense O(1) `switch ((uint32_t)(<idx_expr>))` blocks backed by the exact uint32_t
     table read from GTAIV.exe.
  3. Re-packs freshly lifted functions across 256 chunks by weighted Call-Graph BFS
     community clustering (preserving existing chunk assignment on already-clustered
     chunks unless `--repack` is explicitly requested).
  4. Re-numbers `GTA4_CALL_IC(c, 0xXXXXu, _ct)` site IDs across all 16384 slots
     (`0x0000..0x3FFF`) with zero local neighborhood collisions.
  5. Idempotently rewrites ONLY the 12 genuine `stmxcsr` (8) and `ldmxcsr` (4)
     instruction sites matched strictly by trailing instruction comment
     `/* <VA>: (stmxcsr|ldmxcsr) dword ptr [...] */`, leaving ordinary `0x00001F80u`
     displacements (e.g. `gta4_chunk_033.c:2008`, `gta4_chunk_152.c:225,848`) untouched.

Pure Python 3 stdlib (zero capstone / pefile dependencies).
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import re
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CHUNKS_DIR = REPO_ROOT / "generated" / "chunks"
_DEFAULT_GAME_DIR = Path(os.environ.get("GTA4_GAME_DIR") or (REPO_ROOT.parent / "Grand Theft Auto IV-TCE"))
DEFAULT_PE_PATH = Path(os.environ.get("GTA4_PE_PATH") or (_DEFAULT_GAME_DIR / "GTAIV.exe"))
NUM_CHUNKS = 256
IC_SLOT_COUNT = 16384
IC_SLOT_MASK = IC_SLOT_COUNT - 1  # 0x3FFF


class SimplePE:
    """Minimal stdlib-only PE32 section VA -> bytes reader (zero external deps)."""

    def __init__(self, path: Path) -> None:
        self.data = path.read_bytes()
        e_lfanew = struct.unpack_from("<I", self.data, 0x3C)[0]
        assert self.data[e_lfanew : e_lfanew + 4] == b"PE\x00\x00", "Not a PE file"
        num_sec = struct.unpack_from("<H", self.data, e_lfanew + 6)[0]
        opt_sz = struct.unpack_from("<H", self.data, e_lfanew + 20)[0]
        opt_off = e_lfanew + 24
        self.image_base = struct.unpack_from("<I", self.data, opt_off + 28)[0]
        sec_off = opt_off + opt_sz
        self.sections: list[tuple[int, int, int, int]] = []
        for i in range(num_sec):
            o = sec_off + i * 40
            vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", self.data, o + 8)
            self.sections.append((self.image_base + vaddr, max(vsize, rsize), rptr, rsize))

    def read_u32(self, va: int) -> int | None:
        for start, span, rptr, rsize in self.sections:
            if start <= va < start + span:
                off = va - start
                if off + 4 <= rsize and rptr + off + 4 <= len(self.data):
                    return struct.unpack_from("<I", self.data, rptr + off)[0]
                return None
        return None


FN_HEADER_RE = re.compile(r"^void (L_[0-9A-Fa-f]{8}(?:_orig)?)\(CPU \* __restrict c\)$")
CALL_RE = re.compile(r"\b(L_[0-9A-Fa-f]{8}(?:_orig)?)\(c\)")
IC_RE = re.compile(r"GTA4_CALL_IC\(c, (0x[0-9A-Fa-f]+u),")
IC_ANY_RE = re.compile(r"GTA4_(?:CALL|TAIL)_IC(?:_MONO[12])?\(c, (0x[0-9A-Fa-f]+u),")
E10_TAIL_DIRECT_RE = re.compile(
    r"^(\s*)((?:L_[0-9A-Fa-f]{8}(?:_orig)?|gta4_(?:native|crt_native)_[A-Za-z0-9_]+))\(c\);\s*return;(.*)$"
)
E10_TAIL_IC_RE = re.compile(
    r"GTA4_CALL_IC\(c,\s*(0x[0-9A-Fa-f]+u),\s*(_ct)\);\s*return;"
)
E10_TAIL_JMP_RE = re.compile(
    r"dispatch_jmp\(c,\s*([^)]+)\);\s*return;"
)
E10_CALL_IC_EXACT_RE = re.compile(
    r"GTA4_CALL_IC\(c,\s*(0x[0-9A-Fa-f]+u),\s*(_ct)\)"
)
E10_TAIL_IC_EXACT_RE = re.compile(
    r"GTA4_TAIL_IC\(c,\s*(0x[0-9A-Fa-f]+u),\s*(_ct)\)"
)
JT_HEAD_RE = re.compile(
    r"^(\s*)\{ uint32_t _jt = rd32\(\((.+?)\*4 \+ GVA\(0x([0-9A-Fa-f]+)\)\)\);(.*)$"
)
JT_IF_RE = re.compile(
    r"^\s*if \(_jt == GVA\(0x([0-9A-Fa-f]+)\)\) goto (L_[0-9A-Fa-f]{8});"
)
JT_TAIL_RE = re.compile(r"^\s*dispatch_jmp\(c, _jt\); return; \}")

# Strictly match ONLY genuine stmxcsr / ldmxcsr instruction lines via trailing VA+mnemonic comment
STMXCSR_LINE_RE = re.compile(
    r"^(\s*)(wr32(?:_tso)?)\((.+),\s*(?:0x00001F80u|gta4_cpu_stmxcsr\(c\))\);\s*"
    r"(/\*\s*([0-9A-Fa-f]{8}):\s*stmxcsr\s+dword\s+ptr\s+\[([^\]]+)\]\s*\*/)\s*$"
)
LDMXCSR_LINE_RE = re.compile(
    r"^(\s*)(?:/\*\s*ldmxcsr ignored[^*]*\*/|gta4_cpu_ldmxcsr\(c,\s*rd32(?:_tso)?\(.+\)\);)\s*"
    r"(/\*\s*([0-9A-Fa-f]{8}):\s*ldmxcsr\s+dword\s+ptr\s+\[([^\]]+)\]\s*\*/)\s*$"
)
ANY_MXCSR_COMMENT_RE = re.compile(
    r"/\*\s*([0-9A-Fa-f]{8}):\s*(stmxcsr|ldmxcsr)\b[^*]*\*/"
)

# Ordinary 0x00001F80u displacements that must NEVER be altered
PROTECTED_1F80_VAS = {
    "0169F276": ("gta4_chunk_033.c", "mov dword ptr [esp + 0x1f80], 0"),
    "014FCAB4": ("gta4_chunk_152.c", "lea esi, [edi + 0x1f80]"),
    "014F6ACC": ("gta4_chunk_152.c", "lea ecx, [esi + 0x1f80]"),
}

MEM_LOCAL_OLD = "    uint8_t * const _gta4_m = g_gta4_mem_base;\n    (void)_gta4_m;"
MEM_LOCAL_NEW = (
    "#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)\n"
    "    uint8_t * const _gta4_m = g_gta4_mem_base;\n"
    "    (void)_gta4_m;\n"
    "#endif"
)

_MEM_REG_DISP_RE = re.compile(r"^([a-z]{3})\s*([+-])\s*(0x[0-9A-Fa-f]+|\d+)$")
_MEM_REG_ONLY_RE = re.compile(r"^([a-z]{3})$")
_MEM_IMM_ONLY_RE = re.compile(r"^(0x[0-9A-Fa-f]+|\d+)$")


def mem_operand_to_c_addr(mem_expr: str) -> str:
    s = mem_expr.strip()
    m = _MEM_REG_DISP_RE.match(s)
    if m:
        reg, sign, imm_s = m.groups()
        val = int(imm_s, 0)
        disp_u32 = (val if sign == "+" else -val) & 0xFFFFFFFF
        return f"(c->{reg} + 0x{disp_u32:08X}u)"
    m = _MEM_REG_ONLY_RE.match(s)
    if m:
        return f"(c->{m.group(1)})"
    m = _MEM_IMM_ONLY_RE.match(s)
    if m:
        return f"GVA(0x{int(m.group(1), 0) & 0xFFFFFFFF:08X})"
    raise ValueError(f"Unsupported mxcsr memory operand syntax: [{mem_expr}]")


def rewrite_mxcsr_sites_in_func(fn_src: str) -> tuple[str, int, int]:
    """Idempotently rewrite real stmxcsr/ldmxcsr lines matched by trailing VA+mnemonic comment."""
    out: list[str] = []
    st_cnt = 0
    ld_cnt = 0
    for line in fn_src.splitlines():
        ms = STMXCSR_LINE_RE.match(line)
        if ms:
            indent, wr_fn, addr_expr, comment, _va, _mem = ms.groups()
            stmt = f"{wr_fn}({addr_expr}, gta4_cpu_stmxcsr(c));"
            out.append(f"{indent}{stmt:<60} {comment}")
            st_cnt += 1
            continue
        ml = LDMXCSR_LINE_RE.match(line)
        if ml:
            indent, comment, _va, mem_op = ml.groups()
            addr_expr = mem_operand_to_c_addr(mem_op)
            stmt = f"gta4_cpu_ldmxcsr(c, rd32({addr_expr}));"
            out.append(f"{indent}{stmt:<60} {comment}")
            ld_cnt += 1
            continue
        out.append(line)
    return "\n".join(out), st_cnt, ld_cnt


def parse_chunks(chunks_dir: Path) -> tuple[list[str], dict[str, str], list[list[str]]]:
    """Return (header_lines, {fn_name: fn_source_text}, orig_chunk_fn_lists)."""
    paths = sorted(chunks_dir.glob("gta4_chunk_*.c"))
    assert len(paths) == NUM_CHUNKS, f"Expected {NUM_CHUNKS} chunks, found {len(paths)}"
    funcs: dict[str, str] = {}
    orig_chunks: list[list[str]] = []
    header = ""
    for p in paths:
        text = p.read_text(encoding="utf-8")
        lines = text.splitlines()
        cur_name: str | None = None
        cur_buf: list[str] = []
        hdr_buf: list[str] = []
        fn_order: list[str] = []
        for line in lines:
            m = FN_HEADER_RE.match(line)
            if m:
                if cur_name is not None:
                    funcs[cur_name] = "\n".join(cur_buf)
                elif not header:
                    header = "\n".join(hdr_buf).rstrip()
                cur_name = m.group(1)
                fn_order.append(cur_name)
                cur_buf = [line]
            else:
                if cur_name is not None:
                    cur_buf.append(line)
                else:
                    hdr_buf.append(line)
        if cur_name is not None:
            funcs[cur_name] = "\n".join(cur_buf)
        orig_chunks.append(fn_order)
    return header.splitlines(), funcs, orig_chunks


def convert_jumptables(fn_src: str, pe: SimplePE | None) -> tuple[str, int, int]:
    """Convert linear `if (_jt == GVA(...))` JT blocks to dense `switch (idx)`."""
    if pe is None:
        return fn_src, 0, 0
    lines = fn_src.splitlines()
    out: list[str] = []
    converted = 0
    kept = 0
    i = 0
    n = len(lines)
    while i < n:
        hm = JT_HEAD_RE.match(lines[i])
        if not hm:
            out.append(lines[i])
            i += 1
            continue
        indent = hm.group(1)
        idx_expr = hm.group(2).strip()
        tbl_va = int(hm.group(3), 16)
        comment = hm.group(4)

        j = i + 1
        tmap: dict[int, str] = {}
        ok = True
        while j < n:
            if JT_TAIL_RE.match(lines[j]):
                break
            im = JT_IF_RE.match(lines[j])
            if not im:
                ok = False
                break
            tva = int(im.group(1), 16)
            lbl = im.group(2)
            tmap[tva] = lbl
            j += 1

        if not ok or j >= n or len(tmap) < 2:
            kept += 1
            out.append(lines[i])
            i += 1
            continue

        entries: list[tuple[int, str]] = []
        seen_tvas: set[int] = set()
        k = 0
        while k < 1024:
            val = pe.read_u32(tbl_va + k * 4)
            if val is None or val not in tmap:
                break
            entries.append((k, tmap[val]))
            seen_tvas.add(val)
            k += 1

        if len(entries) >= 2 and seen_tvas == set(tmap.keys()):
            lbl_to_cases: dict[str, list[int]] = collections.defaultdict(list)
            for idx_k, lbl in entries:
                lbl_to_cases[lbl].append(idx_k)
            out.append(f"{indent}switch ((uint32_t)({idx_expr})) {{{comment}")
            for lbl, ks in lbl_to_cases.items():
                case_hdr = " ".join(f"case {ck}u:" for ck in ks)
                out.append(f"{indent}  {case_hdr} goto {lbl};")
            out.append(
                f"{indent}  default: {{ uint32_t _jt = rd32((({idx_expr})*4 + GVA(0x{tbl_va:08X}))); "
                f"dispatch_jmp(c, _jt); return; }}"
            )
            out.append(f"{indent}}}")
            converted += 1
            i = j + 1
        else:
            kept += 1
            out.append(lines[i])
            i += 1
    return "\n".join(out), converted, kept


def build_call_graph(funcs: dict[str, str]) -> tuple[dict[str, set[str]], dict[str, int]]:
    callers_and_callees: dict[str, set[str]] = {fn: set() for fn in funcs}
    weights: dict[str, int] = {}
    for fn, src in funcs.items():
        lines = src.count("\n") + 1
        weights[fn] = max(1, lines)
        for m in CALL_RE.finditer(src):
            tgt = m.group(1)
            if tgt != fn and tgt in funcs:
                callers_and_callees[fn].add(tgt)
    return callers_and_callees, weights


def cross_chunk_ratio(adj: dict[str, set[str]], chunks: list[list[str]]) -> tuple[int, int]:
    fn_to_chunk: dict[str, int] = {}
    for ci, lst in enumerate(chunks):
        for fn in lst:
            fn_to_chunk[fn] = ci
    total = 0
    cross = 0
    for fn, tgts in adj.items():
        c0 = fn_to_chunk[fn]
        for t in tgts:
            total += 1
            if fn_to_chunk[t] != c0:
                cross += 1
    return cross, total


def pack_callgraph_bfs(adj: dict[str, set[str]], weights: dict[str, int], num_chunks: int) -> list[list[str]]:
    """Order functions via BFS over the call graph and partition into balanced chunks."""
    undir: dict[str, list[str]] = {fn: [] for fn in adj}
    for u, vs in adj.items():
        for v in vs:
            undir[u].append(v)
            undir[v].append(u)

    order_seeds = sorted(adj.keys(), key=lambda fn: (-(len(undir[fn])), -weights[fn], fn))
    visited: set[str] = set()
    bfs_order: list[str] = []
    q: collections.deque[str] = collections.deque()

    for seed in order_seeds:
        if seed in visited:
            continue
        visited.add(seed)
        q.append(seed)
        while q:
            u = q.popleft()
            bfs_order.append(u)
            for v in sorted(undir[u], key=lambda x: (-len(adj[x]), x)):
                if v not in visited:
                    visited.add(v)
                    q.append(v)

    assert len(bfs_order) == len(adj)
    total_w = sum(weights[fn] for fn in bfs_order)
    target_w = total_w / num_chunks

    chunks: list[list[str]] = [[] for _ in range(num_chunks)]
    ci = 0
    acc_w = 0
    rem_w = total_w
    for idx, fn in enumerate(bfs_order):
        w = weights[fn]
        rem_funcs = len(bfs_order) - idx
        rem_chunks = num_chunks - ci
        if ci < num_chunks - 1 and chunks[ci] and (
            acc_w + w * 0.5 > target_w or rem_funcs <= rem_chunks
        ):
            ci += 1
            acc_w = 0
            target_w = rem_w / max(1, (num_chunks - ci))
        chunks[ci].append(fn)
        acc_w += w
        rem_w -= w

    assert all(len(c) > 0 for c in chunks), "Empty chunk produced"
    return chunks


def verify_chunks_on_disk(chunks_dir: Path) -> dict[str, object]:
    paths = sorted(chunks_dir.glob("gta4_chunk_*.c"))
    if len(paths) != NUM_CHUNKS:
        raise RuntimeError(f"Expected {NUM_CHUNKS} chunk files, found {len(paths)}")

    func_count = 0
    orig_func_count = 0
    recomp_todo_count = 0
    x28_guard_chunks = 0
    unprotected_local_mem_funcs = 0
    ic_ids: set[int] = set()
    total_ic_sites = 0

    stmxcsr_rewritten = 0
    ldmxcsr_rewritten = 0
    legacy_mxcsr_sites: list[str] = []
    rewritten_vas: list[str] = []
    protected_found: dict[str, bool] = {va: False for va in PROTECTED_1F80_VAS}

    for p in paths:
        text = p.read_text(encoding="utf-8")
        if "#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)" in text:
            x28_guard_chunks += 1
        # Check for any unguarded _gta4_m definition
        raw_local_defs = text.count("uint8_t * const _gta4_m = g_gta4_mem_base;")
        guarded_defs = text.count(MEM_LOCAL_NEW)
        if raw_local_defs != guarded_defs:
            unprotected_local_mem_funcs += abs(raw_local_defs - guarded_defs)

        for m_ic in IC_ANY_RE.finditer(text):
            sid = int(m_ic.group(1)[:-1], 16)
            ic_ids.add(sid)
            total_ic_sites += 1

        for line_no, line in enumerate(text.splitlines(), 1):
            m_fn = FN_HEADER_RE.match(line)
            if m_fn:
                func_count += 1
                if m_fn.group(1).endswith("_orig"):
                    orig_func_count += 1
            if "RECOMP_TODO(" in line:
                recomp_todo_count += 1

            m_any_mx = ANY_MXCSR_COMMENT_RE.search(line)
            if m_any_mx:
                va_hex, mnem = m_any_mx.group(1).upper(), m_any_mx.group(2)
                if mnem == "stmxcsr":
                    if "gta4_cpu_stmxcsr(c)" in line and STMXCSR_LINE_RE.match(line):
                        stmxcsr_rewritten += 1
                        rewritten_vas.append(f"0x{va_hex}:stmxcsr")
                    else:
                        legacy_mxcsr_sites.append(f"{p.name}:{line_no}:{line.strip()}")
                elif mnem == "ldmxcsr":
                    if "gta4_cpu_ldmxcsr(c," in line and LDMXCSR_LINE_RE.match(line):
                        ldmxcsr_rewritten += 1
                        rewritten_vas.append(f"0x{va_hex}:ldmxcsr")
                    else:
                        legacy_mxcsr_sites.append(f"{p.name}:{line_no}:{line.strip()}")

            for pva, (exp_chunk, exp_asm) in PROTECTED_1F80_VAS.items():
                if f"/* {pva}: {exp_asm} */" in line:
                    if p.name == exp_chunk and "0x00001F80u" in line and "mxcsr" not in line:
                        protected_found[pva] = True

    mxcsr_sites_rewritten = stmxcsr_rewritten + ldmxcsr_rewritten
    ordinary_1f80_preserved = sum(1 for v in protected_found.values() if v)
    unique_ic_ids = len(ic_ids)
    max_ic_id = max(ic_ids) if ic_ids else 0

    errors: list[str] = []
    if func_count != 47453:
        errors.append(f"func_count={func_count} != 47453")
    if orig_func_count != 120:
        errors.append(f"orig_func_count={orig_func_count} != 120")
    if recomp_todo_count != 0:
        errors.append(f"recomp_todo_count={recomp_todo_count} != 0")
    if x28_guard_chunks != NUM_CHUNKS or unprotected_local_mem_funcs != 0:
        errors.append(
            f"x28_guard_chunks={x28_guard_chunks}/{NUM_CHUNKS}, unprotected={unprotected_local_mem_funcs}"
        )
    if unique_ic_ids != IC_SLOT_COUNT or max_ic_id != IC_SLOT_MASK:
        errors.append(f"unique_ic_ids={unique_ic_ids} (expected {IC_SLOT_COUNT}), max_ic_id=0x{max_ic_id:X}")
    if stmxcsr_rewritten != 8 or ldmxcsr_rewritten != 4 or mxcsr_sites_rewritten != 12:
        errors.append(
            f"mxcsr_sites_rewritten={mxcsr_sites_rewritten} (st={stmxcsr_rewritten}, ld={ldmxcsr_rewritten}) != 12"
        )
    if legacy_mxcsr_sites:
        errors.append(f"legacy_mxcsr_sites_remaining={len(legacy_mxcsr_sites)}: {legacy_mxcsr_sites[:3]}")
    if ordinary_1f80_preserved != len(PROTECTED_1F80_VAS):
        errors.append(f"ordinary_1f80_preserved={ordinary_1f80_preserved}/{len(PROTECTED_1F80_VAS)}: {protected_found}")

    return {
        "pass": len(errors) == 0,
        "chunks_dir": str(chunks_dir),
        "chunk_count": len(paths),
        "func_count": func_count,
        "orig_func_count": orig_func_count,
        "recomp_todo_count": recomp_todo_count,
        "x28_guard_chunks": x28_guard_chunks,
        "total_ic_sites": total_ic_sites,
        "unique_ic_ids": unique_ic_ids,
        "ic_mask_hex": f"0x{IC_SLOT_MASK:04X}",
        "stmxcsr_sites_rewritten": stmxcsr_rewritten,
        "ldmxcsr_sites_rewritten": ldmxcsr_rewritten,
        "mxcsr_sites_rewritten": mxcsr_sites_rewritten,
        "mxcsr_vas": rewritten_vas,
        "ordinary_1f80_preserved": ordinary_1f80_preserved,
        "errors": errors,
    }


def rewrite_e10_aot_in_func(
    fn_name: str,
    fn_src: str,
    hot_fns: set[str],
    chunk_targets: list[dict[str, object]],
) -> tuple[str, dict[str, int]]:
    """Apply E10 musttail (direct tail calls) & PGO Top-K monomorphic devirt macros idempotently.

    Preserves 100% of lifted function CFG hashes for LLVM IR-PGO (`-fprofile-use`):
      - Direct tail calls (`L_XXXX(c); return;`) -> `GTA4_TAIL_DIRECT(c, L_XXXX);` (0 CFG delta, hard musttail)
      - Indirect tail calls (`GTA4_CALL_IC(...); return;`) remain single-call statements so LLVM
        matches IR-PGO profiles first, then inlines the 7-insn `dispatch_icall` / `gta4_e10_call_ic_mono*`
        and automatically emits ARM64 tail branches (`br`/`b`) before `return;`.
      - Cold switch `default: dispatch_jmp(c, _jt); return;` stays on `dispatch_jmp` to avoid
        NDK 28 ThinLTO `HotColdSplitting` + `musttail` verifier crashes.
    """
    stats = {"tail_direct": 0, "tail_ic": 0, "tail_jmp": 0, "devirt_call": 0, "devirt_tail": 0}
    in_hot = fn_name in hot_fns and len(chunk_targets) > 0
    out: list[str] = []
    for line in fn_src.splitlines():
        m_td = E10_TAIL_DIRECT_RE.match(line)
        if m_td:
            indent, sym, rest = m_td.groups()
            line = f"{indent}GTA4_TAIL_DIRECT(c, {sym});{rest}"
            stats["tail_direct"] += 1
        elif in_hot and "GVA(0x0180" not in line and "_MONO" not in line and "GTA4_CALL_IC(" in line:
            is_tail = "return;" in line
            if len(chunk_targets) >= 2:
                t1, t2 = chunk_targets[0], chunk_targets[1]
                rep = (
                    f"GTA4_CALL_IC_MONO2(c, \\1, \\2, {t1['va']}u, {t1['sym']}, "
                    f"{t2['va']}u, {t2['sym']})"
                )
            else:
                t1 = chunk_targets[0]
                rep = f"GTA4_CALL_IC_MONO1(c, \\1, \\2, {t1['va']}u, {t1['sym']})"
            new_line, n_dc = E10_CALL_IC_EXACT_RE.subn(rep, line)
            if n_dc:
                line = new_line
                if is_tail:
                    stats["devirt_tail"] += n_dc
                else:
                    stats["devirt_call"] += n_dc
        out.append(line)
    return "\n".join(out), stats


def apply_optimizations(
    chunks_dir: Path,
    pe_path: Path,
    force_repack: bool = False,
    e10_hints_path: Path | None = None,
) -> int:
    pe: SimplePE | None = None
    if pe_path.is_file():
        print(f"[opt-p0] Reading PE: {pe_path}")
        pe = SimplePE(pe_path)
    else:
        print(f"[opt-p0] Note: PE not found at {pe_path}; skipping new PE jump-table reads")

    e10_chunks_map: dict[str, dict[str, object]] | None = None
    if e10_hints_path is not None:
        hints_data = json.loads(e10_hints_path.read_text(encoding="utf-8"))
        e10_chunks_map = hints_data.get("chunks", {})
        print(
            f"[opt-p0] E10 AOT pass enabled: hints={e10_hints_path} "
            f"(devirt_chunks={len(e10_chunks_map)}, entries={hints_data.get('selected_entries')})"
        )

    print(f"[opt-p0] Parsing {NUM_CHUNKS} chunks from {chunks_dir}...")
    header_lines, funcs, orig_chunks = parse_chunks(chunks_dir)
    orig_names = set(funcs.keys())
    print(f"[opt-p0] Loaded {len(funcs)} lifted functions.")

    adj_before, _ = build_call_graph(funcs)
    cross_b, total_b = cross_chunk_ratio(adj_before, orig_chunks)
    print(
        f"[opt-p0] Baseline cross-chunk unique edges: {cross_b}/{total_b} "
        f"({100.0 * cross_b / max(1, total_b):.2f}%)"
    )

    total_jt_conv = 0
    total_jt_kept = 0
    total_x28_guarded = 0
    total_stmxcsr = 0
    total_ldmxcsr = 0
    already_has_switch_jt = False
    new_funcs: dict[str, str] = {}

    for fn, src in funcs.items():
        if "switch ((uint32_t)(" in src:
            already_has_switch_jt = True
        if MEM_LOCAL_OLD in src and "GTA4_LIFTED_FIXED_X28" not in src:
            src = src.replace(MEM_LOCAL_OLD, MEM_LOCAL_NEW, 1)
            total_x28_guarded += 1
        src, conv, kept = convert_jumptables(src, pe)
        total_jt_conv += conv
        total_jt_kept += kept
        src, st_c, ld_c = rewrite_mxcsr_sites_in_func(src)
        total_stmxcsr += st_c
        total_ldmxcsr += ld_c
        new_funcs[fn] = src

    print(f"[opt-p0] X28 guards newly applied: {total_x28_guarded}")
    print(f"[opt-p0] Jump tables newly converted: {total_jt_conv} (kept linear: {total_jt_kept})")
    print(
        f"[opt-p0] MXCSR sites canonicalized: {total_stmxcsr + total_ldmxcsr} "
        f"(stmxcsr={total_stmxcsr}, ldmxcsr={total_ldmxcsr})"
    )

    if force_repack or total_x28_guarded > 0 or not already_has_switch_jt:
        adj_after, weights = build_call_graph(new_funcs)
        target_chunks = pack_callgraph_bfs(adj_after, weights, NUM_CHUNKS)
        cross_a, total_a = cross_chunk_ratio(adj_after, target_chunks)
        print(
            f"[opt-p0] Clustered cross-chunk unique edges: {cross_a}/{total_a} "
            f"({100.0 * cross_a / max(1, total_a):.2f}%)"
        )
    else:
        target_chunks = orig_chunks
        print("[opt-p0] Preserving existing call-graph chunk assignment for strict line-number stability.")

    ic_seq = 0
    total_todos = 0
    chunks_modified = 0
    e10_totals = {"tail_direct": 0, "tail_ic": 0, "tail_jmp": 0, "devirt_call": 0, "devirt_tail": 0}
    for ci, fn_list in enumerate(target_chunks):
        chunk_name = f"gta4_chunk_{ci:03d}.c"
        e10_cinfo = e10_chunks_map.get(chunk_name, {}) if e10_chunks_map is not None else {}
        hot_fns = set(e10_cinfo.get("hot_fns", [])) if e10_cinfo else set()  # type: ignore[arg-type]
        chunk_targets = list(e10_cinfo.get("targets", [])) if e10_cinfo else []  # type: ignore[arg-type]

        chunk_parts: list[str] = list(header_lines)
        chunk_parts.append("")
        for fn in fn_list:
            src = new_funcs[fn]

            def _repl_ic(_m: re.Match[str]) -> str:
                nonlocal ic_seq
                sid = ic_seq & IC_SLOT_MASK
                ic_seq += 1
                return f"GTA4_CALL_IC(c, 0x{sid:04X}u,"

            src = IC_RE.sub(_repl_ic, src)
            if e10_chunks_map is not None:
                src, st = rewrite_e10_aot_in_func(fn, src, hot_fns, chunk_targets)
                for k, v in st.items():
                    e10_totals[k] += v
            if "RECOMP_TODO(" in src:
                total_todos += src.count("RECOMP_TODO(")
            chunk_parts.append(src)
            chunk_parts.append("")
        out_path = chunks_dir / chunk_name
        new_text = "\n".join(chunk_parts)
        old_text = out_path.read_text(encoding="utf-8") if out_path.is_file() else ""
        if new_text != old_text:
            out_path.write_text(new_text, encoding="utf-8", newline="\n")
            chunks_modified += 1

    assert total_todos == 0, f"Found {total_todos} RECOMP_TODO!"
    written_names = {fn for cl in target_chunks for fn in cl}
    assert written_names == orig_names, f"Function set mismatch! {len(written_names)} vs {len(orig_names)}"
    print(
        f"[opt-p0] Renumbered {ic_seq} GTA4_CALL_IC sites across {IC_SLOT_COUNT} slots "
        f"(modified {chunks_modified}/{NUM_CHUNKS} chunk files)."
    )
    if e10_chunks_map is not None:
        print(
            f"[opt-p0] E10 AOT transforms: tail_direct={e10_totals['tail_direct']} "
            f"tail_ic={e10_totals['tail_ic']} tail_jmp={e10_totals['tail_jmp']} "
            f"devirt_call={e10_totals['devirt_call']} devirt_tail={e10_totals['devirt_tail']}"
        )
    return chunks_modified


def main() -> int:
    ap = argparse.ArgumentParser(description="Idempotent P0/Phase-B chunk optimizer & verifier")
    ap.add_argument("--apply", action="store_true", help="Apply idempotent IC/MXCSR/X28/JT optimizations")
    ap.add_argument("--verify", action="store_true", help="Verify all 256 chunk invariants")
    ap.add_argument("--repack", action="store_true", help="Force re-clustering functions across 256 chunks")
    ap.add_argument("--chunks-dir", type=Path, default=DEFAULT_CHUNKS_DIR, help="Path to generated/chunks")
    ap.add_argument("--pe", type=Path, default=DEFAULT_PE_PATH, help="Path to GTAIV.exe")
    ap.add_argument("--e10-aot-hints", type=Path, default=None, help="Apply E10 musttail + PGO Top-K devirt pass")
    ap.add_argument("--json", type=Path, default=None, help="Write JSON verification summary to path")
    args = ap.parse_args()

    do_apply = args.apply or (not args.apply and not args.verify)
    do_verify = args.verify or (not args.apply and not args.verify)

    chunks_modified = 0
    if do_apply:
        chunks_modified = apply_optimizations(
            args.chunks_dir, args.pe, force_repack=args.repack, e10_hints_path=args.e10_aot_hints
        )

    report: dict[str, object] = {"chunks_modified": chunks_modified}
    if do_verify:
        vrep = verify_chunks_on_disk(args.chunks_dir)
        vrep["chunks_modified"] = chunks_modified
        report = vrep
        print(
            f"[opt-p0] VERIFY: pass={report['pass']} funcs={report['func_count']} "
            f"(orig={report['orig_func_count']}) x28={report['x28_guard_chunks']}/{NUM_CHUNKS} "
            f"unique_ic={report['unique_ic_ids']} mxcsr_rewritten={report['mxcsr_sites_rewritten']} "
            f"todos={report['recomp_todo_count']}"
        )
        if not report["pass"]:
            for err in report.get("errors", []):  # type: ignore[union-attr]
                print(f"[opt-p0] ERROR: {err}", file=sys.stderr)

    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if do_verify and not report.get("pass", False):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
