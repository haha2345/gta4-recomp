#!/usr/bin/env python3
"""
Generate a clean-room BOLT .fdata profile for unstripped ARM64 libgta4recomp.so
from a hardware-collected LLVM IR .profdata file + direct bl call-edge scan.

Output format (standard BOLT fdata):
  1 <caller_sym> <call_off_hex> 1 <callee_sym> 0 0 <weight>
"""

import argparse
import re
import subprocess
import sys
from collections import defaultdict


def parse_profdata(llvm_profdata: str, profdata_path: str) -> dict[str, int]:
    proc = subprocess.Popen(
        [llvm_profdata, "show", "--all-functions", "--counts", profdata_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )
    counts: dict[str, int] = {}
    cur_sym = None
    assert proc.stdout is not None
    for line in proc.stdout:
        s = line.strip()
        if not s or s.startswith("Counters:") or s.startswith("Instrumentation level:") or s.startswith("Total functions:") or s.startswith("Maximum "):
            continue
        if line.startswith("  ") and not line.startswith("    ") and s.endswith(":"):
            raw = s[:-1]
            cur_sym = raw.split(";", 1)[-1]
            continue
        if cur_sym and s.startswith("Block counts: ["):
            inner = s[len("Block counts: ["):].rstrip("]")
            if inner:
                try:
                    entry = int(inner.split(",", 1)[0].strip())
                except ValueError:
                    entry = 0
                if entry > 0:
                    prev = counts.get(cur_sym, 0)
                    if entry > prev:
                        counts[cur_sym] = entry
            cur_sym = None
    rc = proc.wait()
    if rc != 0:
        err = proc.stderr.read() if proc.stderr else ""
        raise RuntimeError(f"llvm-profdata failed (rc={rc}): {err}")
    return counts


def parse_nm_text_syms(llvm_nm: str, so_path: str) -> tuple[dict[str, int], dict[int, str], dict[str, bool]]:
    out = subprocess.check_output(
        [llvm_nm, "-n", "--defined-only", so_path],
        text=True,
        errors="replace",
    )
    sym_addr: dict[str, int] = {}
    addr_sym: dict[int, str] = {}
    is_local: dict[str, bool] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        addr_s, typ, name = parts[0], parts[1], parts[2]
        if typ not in ("T", "t", "W", "w"):
            continue
        try:
            addr = int(addr_s, 16)
        except ValueError:
            continue
        addr_sym[addr] = name
        sym_is_global = typ.isupper()
        # Prefer global/strong symbol if duplicate address
        if name not in sym_addr or typ == "T":
            sym_addr[name] = addr
        if name not in is_local:
            is_local[name] = not sym_is_global
        elif sym_is_global:
            is_local[name] = False
    return sym_addr, addr_sym, is_local


def lookup_hot_count(hot_counts: dict[str, int], sym: str) -> int:
    cnt = hot_counts.get(sym, 0)
    if cnt > 0:
        return cnt
    if ".llvm." in sym:
        base = sym.split(".llvm.", 1)[0]
        return hot_counts.get(base, 0)
    return 0


def scan_bl_edges(
    llvm_objdump: str,
    so_path: str,
    hot_counts: dict[str, int],
    sym_addr: dict[str, int],
) -> tuple[list[tuple[str, int, str, int]], int]:
    fn_hdr_re = re.compile(r"^([0-9a-fA-F]+)\s+<([^>]+)>:$")
    bl_re = re.compile(r"^\s*([0-9a-fA-F]+):\s+(?:bl|b)\s+0x([0-9a-fA-F]+)\s+<([^>+]+)>")

    proc = subprocess.Popen(
        [llvm_objdump, "-d", "--no-show-raw-insn", so_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        errors="replace",
    )
    edges: dict[tuple[str, int, str], int] = defaultdict(int)
    cur_fn = None
    cur_fn_addr = 0
    cur_fn_cnt = 0
    hot_fns_seen = 0
    assert proc.stdout is not None
    for line in proc.stdout:
        mh = fn_hdr_re.match(line)
        if mh:
            cur_fn_addr = int(mh.group(1), 16)
            cur_fn = mh.group(2)
            cur_fn_cnt = lookup_hot_count(hot_counts, cur_fn)
            if cur_fn_cnt > 0:
                hot_fns_seen += 1
            continue
        if not cur_fn or cur_fn_cnt <= 0:
            continue
        mb = bl_re.match(line)
        if not mb:
            continue
        insn_addr = int(mb.group(1), 16)
        callee = mb.group(3)
        if callee == cur_fn or callee.endswith("@plt") or callee.startswith("$"):
            continue
        if callee not in sym_addr:
            continue
        # Only emit inter-function edges (callers & callees)
        callee_cnt = lookup_hot_count(hot_counts, callee)
        if callee_cnt <= 0:
            continue
        weight = min(cur_fn_cnt, callee_cnt)
        # Keep edge count bounded so BOLT doesn't overflow uint64 sums
        if weight > 50_000_000:
            weight = 50_000_000
        off = insn_addr - cur_fn_addr
        if off >= 0:
            key = (cur_fn, off, callee)
            if weight > edges[key]:
                edges[key] = weight
    proc.wait()
    out_edges = [(c, o, d, w) for (c, o, d), w in edges.items()]
    out_edges.sort(key=lambda x: x[3], reverse=True)
    return out_edges, hot_fns_seen


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--llvm-profdata", required=True)
    ap.add_argument("--llvm-nm", required=True)
    ap.add_argument("--llvm-objdump", required=True)
    ap.add_argument("--profdata", required=True)
    ap.add_argument("--so", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--max-edges", type=int, default=120000)
    args = ap.parse_args()

    hot_counts = parse_profdata(args.llvm_profdata, args.profdata)
    print(f"[BOLT_FDATA] Parsed {len(hot_counts)} hot functions (entry count > 0) from profdata")
    sym_addr, _, is_local = parse_nm_text_syms(args.llvm_nm, args.so)
    print(f"[BOLT_FDATA] Loaded {len(sym_addr)} text symbols from {args.so}")
    edges, hot_seen = scan_bl_edges(args.llvm_objdump, args.so, hot_counts, sym_addr)
    if args.max_edges > 0 and len(edges) > args.max_edges:
        edges = edges[: args.max_edges]

    with open(args.out, "w", encoding="utf-8") as f:
        for caller, off, callee, weight in edges:
            c_fmt = f"{caller}/1" if is_local.get(caller, False) else caller
            d_fmt = f"{callee}/1" if is_local.get(callee, False) else callee
            f.write(f"1 {c_fmt} {off:x} 1 {d_fmt} 0 0 {weight}\n")
    print(f"[BOLT_FDATA] Wrote {len(edges)} edges across {hot_seen} hot functions -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
