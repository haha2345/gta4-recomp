#!/usr/bin/env python3
"""
tools/lift/optimize_chunks_p0.py

In-place idempotent P0 optimizer over generated/chunks/gta4_chunk_000..255.c:
  1. Guards `_gta4_m = g_gta4_mem_base` under `#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)`
     so lifted chunks use pinned register x28 with zero GOT reloads.
  2. Converts indirect jump-table `if (_jt == GVA(0x...)) goto L_...;` chains into
     dense O(1) `switch ((uint32_t)(<idx_expr>))` blocks backed by the exact uint32_t
     table read from GTAIV.exe (verified strictly read-only!).
  3. Re-packs all lifted functions across 256 chunks by weighted Call-Graph BFS
     community clustering (keeping callers & callees in the same compilation unit!).
  4. Re-numbers `GTA4_CALL_IC(c, 0xXXXXu, _ct)` site IDs into a L1D-fit 4096-slot
     table (0x0000..0x0FFF) with zero local neighborhood collisions.

Preserves exact set of function definitions and asserts 0 RECOMP_TODO.
"""
from __future__ import annotations

import collections
import glob
import heapq
import os
import re
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHUNKS_DIR = REPO_ROOT / "generated" / "chunks"
PE_PATH = REPO_ROOT.parent / "Grand Theft Auto IV-TCE" / "GTAIV.exe"
NUM_CHUNKS = 256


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
IC_RE = re.compile(r"GTA4_CALL_IC\(c, 0x[0-9A-Fa-f]+u,")
JT_HEAD_RE = re.compile(
    r"^(\s*)\{ uint32_t _jt = rd32\(\((.+?)\*4 \+ GVA\(0x([0-9A-Fa-f]+)\)\)\);(.*)$"
)
JT_IF_RE = re.compile(
    r"^\s*if \(_jt == GVA\(0x([0-9A-Fa-f]+)\)\) goto (L_[0-9A-Fa-f]{8});"
)
JT_TAIL_RE = re.compile(r"^\s*dispatch_jmp\(c, _jt\); return; \}")
MEM_LOCAL_OLD = "    uint8_t * const _gta4_m = g_gta4_mem_base;\n    (void)_gta4_m;"
MEM_LOCAL_NEW = (
    "#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)\n"
    "    uint8_t * const _gta4_m = g_gta4_mem_base;\n"
    "    (void)_gta4_m;\n"
    "#endif"
)


def parse_chunks(chunks_dir: Path) -> tuple[list[str], dict[str, str]]:
    """Return (header_lines, {fn_name: fn_source_text})."""
    paths = sorted(chunks_dir.glob("gta4_chunk_*.c"))
    assert len(paths) == NUM_CHUNKS, f"Expected {NUM_CHUNKS} chunks, found {len(paths)}"
    funcs: dict[str, str] = {}
    header = ""
    for p in paths:
        text = p.read_text(encoding="utf-8")
        lines = text.splitlines()
        cur_name: str | None = None
        cur_buf: list[str] = []
        hdr_buf: list[str] = []
        for line in lines:
            m = FN_HEADER_RE.match(line)
            if m:
                if cur_name is not None:
                    funcs[cur_name] = "\n".join(cur_buf)
                elif not header:
                    header = "\n".join(hdr_buf).rstrip()
                cur_name = m.group(1)
                cur_buf = [line]
            else:
                if cur_name is not None:
                    cur_buf.append(line)
                else:
                    hdr_buf.append(line)
        if cur_name is not None:
            funcs[cur_name] = "\n".join(cur_buf)
    return header.splitlines(), funcs


def convert_jumptables(fn_src: str, pe: SimplePE) -> tuple[str, int, int]:
    """Convert linear `if (_jt == GVA(...))` JT blocks to dense `switch (idx)`."""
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

        # Read contiguous table entries from PE matching tmap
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

        # Verify every branch target in the block is covered by contiguous table indices
        if len(entries) >= 2 and seen_tvas == set(tmap.keys()):
            # Group identical labels to emit compact fall-through cases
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
    """Order functions via BFS over the call graph (undirected affinity, high-degree roots first)
    and partition sequentially into balanced instruction-weight chunks."""
    undir: dict[str, list[str]] = {fn: [] for fn in adj}
    for u, vs in adj.items():
        for v in vs:
            undir[u].append(v)
            undir[v].append(u)

    # Seed priority: higher degree & larger functions first (entry/hot clusters packed together)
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

    # Safety: ensure no chunk is empty
    assert all(len(c) > 0 for c in chunks), "Empty chunk produced"
    return chunks


def main() -> int:
    print(f"[opt-p0] Reading PE: {PE_PATH}")
    pe = SimplePE(PE_PATH)
    print(f"[opt-p0] Parsing {NUM_CHUNKS} chunks from {CHUNKS_DIR}...")
    header_lines, funcs = parse_chunks(CHUNKS_DIR)
    orig_names = set(funcs.keys())
    print(f"[opt-p0] Loaded {len(funcs)} lifted functions.")

    # Compute baseline cross-chunk ratio using current chunk files
    orig_chunks: list[list[str]] = []
    for p in sorted(CHUNKS_DIR.glob("gta4_chunk_*.c")):
        txt = p.read_text(encoding="utf-8")
        orig_chunks.append([m.group(1) for line in txt.splitlines() if (m := FN_HEADER_RE.match(line))])
    adj_before, _ = build_call_graph(funcs)
    cross_b, total_b = cross_chunk_ratio(adj_before, orig_chunks)
    print(f"[opt-p0] Baseline cross-chunk unique edges: {cross_b}/{total_b} ({100.0 * cross_b / max(1, total_b):.2f}%)")

    total_jt_conv = 0
    total_jt_kept = 0
    total_x28_guarded = 0
    new_funcs: dict[str, str] = {}
    for fn, src in funcs.items():
        if MEM_LOCAL_OLD in src and "GTA4_LIFTED_FIXED_X28" not in src:
            src = src.replace(MEM_LOCAL_OLD, MEM_LOCAL_NEW, 1)
            total_x28_guarded += 1
        src, conv, kept = convert_jumptables(src, pe)
        total_jt_conv += conv
        total_jt_kept += kept
        new_funcs[fn] = src

    print(f"[opt-p0] X28 guards applied: {total_x28_guarded}")
    print(f"[opt-p0] Jump tables converted to dense switch(idx): {total_jt_conv} (kept linear: {total_jt_kept})")

    adj_after, weights = build_call_graph(new_funcs)
    new_chunks = pack_callgraph_bfs(adj_after, weights, NUM_CHUNKS)
    cross_a, total_a = cross_chunk_ratio(adj_after, new_chunks)
    print(f"[opt-p0] Clustered cross-chunk unique edges: {cross_a}/{total_a} ({100.0 * cross_a / max(1, total_a):.2f}%)")

    # Renumber IC sites sequentially mod 4096 in BFS call-graph order so local neighbors never collide
    ic_seq = 0
    total_todos = 0
    for ci, fn_list in enumerate(new_chunks):
        chunk_parts: list[str] = list(header_lines)
        chunk_parts.append("")
        for fn in fn_list:
            src = new_funcs[fn]
            def _repl_ic(_m: re.Match[str]) -> str:
                nonlocal ic_seq
                sid = ic_seq & 0x0FFF
                ic_seq += 1
                return f"GTA4_CALL_IC(c, 0x{sid:04X}u,"
            src = IC_RE.sub(_repl_ic, src)
            if "RECOMP_TODO(" in src:
                total_todos += src.count("RECOMP_TODO(")
            chunk_parts.append(src)
            chunk_parts.append("")
        out_path = CHUNKS_DIR / f"gta4_chunk_{ci:03d}.c"
        out_path.write_text("\n".join(chunk_parts), encoding="utf-8", newline="\n")

    # Invariant checks
    assert total_todos == 0, f"Found {total_todos} RECOMP_TODO!"
    written_names = {fn for cl in new_chunks for fn in cl}
    assert written_names == orig_names, f"Function set mismatch! {len(written_names)} vs {len(orig_names)}"
    print(f"[opt-p0] Renumbered {ic_seq} GTA4_CALL_IC sites into 4096 L1D-fit slots.")
    print(f"[opt-p0] DONE: {len(written_names)} functions preserved, 0 RECOMP_TODO.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
