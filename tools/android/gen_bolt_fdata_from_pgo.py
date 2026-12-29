#!/usr/bin/env python3
"""
Generate a clean-room BOLT .fdata profile for unstripped ARM64 libgta4recomp.so
from a hardware-collected LLVM IR .profdata file + direct bl/b call-edge scan.

Output format (standard llvm-bolt fdata):
  1 <caller_sym> <call_off_hex> 1 <callee_sym> 0 0 <weight>

Pure Python 3 stdlib only. Rejects missing, empty, or malformed profdata / ELF
inputs with a non-zero exit code.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from collections import defaultdict


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]


def _resolve_ndk_toolchain_bin() -> str:
    ndk_bin = os.environ.get("NDK_TOOLCHAIN_BIN", "").strip()
    if ndk_bin and Path(ndk_bin).is_dir():
        return ndk_bin

    ndk_home = os.environ.get("ANDROID_NDK_HOME", "").strip()
    if ndk_home:
        for tag in ("darwin-arm64", "darwin-x86_64", "linux-x86_64"):
            cand = Path(ndk_home) / "toolchains" / "llvm" / "prebuilt" / tag / "bin"
            if cand.is_dir():
                return str(cand)

    env_sh = SCRIPT_DIR / "_env.sh"
    if env_sh.is_file():
        proc = subprocess.run(
            ["bash", "-c", 'source "$1" >/dev/null 2>&1 && printf "%s" "${NDK_TOOLCHAIN_BIN:-}"', "_", str(env_sh)],
            capture_output=True,
            text=True,
            timeout=15,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            cand = Path(proc.stdout.strip())
            if cand.is_dir():
                return str(cand)
    return ""


def _resolve_tool(explicit_val: str | None, tool_name: str, ndk_bin: str) -> str:
    if explicit_val:
        p = Path(explicit_val)
        if not (p.is_file() and os.access(p, os.X_OK)):
            raise RuntimeError(f"Tool not found or not executable: {explicit_val}")
        return str(p)
    if ndk_bin:
        cand = Path(ndk_bin) / tool_name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise RuntimeError(
        f"Missing required NDK tool '{tool_name}' (pass --{tool_name} or set NDK_TOOLCHAIN_BIN)"
    )


def parse_profdata(llvm_profdata: str, profdata_path: str) -> tuple[dict[str, int], int]:
    pf = Path(profdata_path)
    if not pf.is_file():
        raise RuntimeError(f"profdata file not found: {profdata_path}")
    if pf.stat().st_size == 0:
        raise RuntimeError(f"profdata file is empty (0 bytes): {profdata_path}")

    proc = subprocess.Popen(
        [llvm_profdata, "show", "--all-functions", "--counts", str(pf)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )
    counts: dict[str, int] = {}
    total_functions = 0
    cur_sym: str | None = None
    cur_fn_count = 0
    assert proc.stdout is not None
    for line in proc.stdout:
        s = line.strip()
        if (
            not s
            or s.startswith("Counters:")
            or s.startswith("Instrumentation level:")
            or s.startswith("Total functions:")
            or s.startswith("Maximum ")
        ):
            continue
        if line.startswith("  ") and not line.startswith("    ") and s.endswith(":"):
            raw = s[:-1].strip()
            if raw:
                cur_sym = raw.split(";", 1)[-1].split(":", 1)[-1]
                cur_fn_count = 0
            continue
        if cur_sym and s.startswith("Function count:"):
            val_s = s.split(":", 1)[1].strip()
            try:
                cur_fn_count = int(val_s)
            except ValueError as exc:
                proc.wait()
                raise RuntimeError(
                    f"Non-integer Function count in profdata for {cur_sym}: {val_s!r}"
                ) from exc
            if cur_fn_count < 0:
                proc.wait()
                raise RuntimeError(
                    f"Negative Function count in profdata for {cur_sym}: {cur_fn_count}"
                )
            continue
        if cur_sym and s.startswith("Block counts: ["):
            if not s.endswith("]"):
                err = proc.stderr.read() if proc.stderr else ""
                proc.wait()
                raise RuntimeError(f"Malformed Block counts line for {cur_sym}: {s!r} {err}".strip())
            total_functions += 1
            inner = s[len("Block counts: [") : -1].strip()
            hot_val = cur_fn_count
            if inner:
                block_vals: list[int] = []
                for tok in inner.split(","):
                    tok_s = tok.strip()
                    if not tok_s:
                        continue
                    try:
                        val = int(tok_s)
                    except ValueError as exc:
                        proc.wait()
                        raise RuntimeError(
                            f"Non-integer counter in profdata for {cur_sym}: {tok_s!r}"
                        ) from exc
                    if val < 0:
                        proc.wait()
                        raise RuntimeError(
                            f"Negative counter in profdata for {cur_sym}: {val}"
                        )
                    block_vals.append(val)
                if block_vals:
                    # LLVM IR PGO spanning-tree instrumentation may omit counter 0 on the entry block
                    # while placing non-zero counters on internal loop/branch edges.
                    blk_hot = block_vals[0] if block_vals[0] > 0 else max(block_vals)
                    if blk_hot > hot_val:
                        hot_val = blk_hot
            if hot_val > 0:
                prev = counts.get(cur_sym, 0)
                if hot_val > prev:
                    counts[cur_sym] = hot_val
            cur_sym = None
            cur_fn_count = 0

    err_txt = proc.stderr.read() if proc.stderr else ""
    rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f"llvm-profdata failed (rc={rc}): {err_txt.strip()}")
    if total_functions == 0:
        raise RuntimeError(f"Malformed or empty profdata (0 function records): {profdata_path}")
    if not counts:
        raise RuntimeError(
            f"Profdata contains {total_functions} functions but 0 hot functions (all counts == 0): {profdata_path}"
        )
    return counts, total_functions


def parse_nm_text_syms(llvm_nm: str, so_path: str) -> tuple[dict[str, int], dict[int, str], dict[str, bool]]:
    sp = Path(so_path)
    if not sp.is_file() or sp.stat().st_size < 64:
        raise RuntimeError(f"Target ELF binary missing or truncated: {so_path}")
    with sp.open("rb") as fp:
        magic = fp.read(4)
    if magic != b"\x7fELF":
        raise RuntimeError(f"Target binary is not a valid ELF file: {so_path}")

    proc = subprocess.run(
        [llvm_nm, "-n", "--defined-only", str(sp)],
        capture_output=True,
        text=True,
        errors="replace",
    )
    if proc.returncode != 0:
        raise RuntimeError(f"llvm-nm failed (rc={proc.returncode}): {proc.stderr.strip()}")

    sym_addr: dict[str, int] = {}
    addr_sym: dict[int, str] = {}
    is_local: dict[str, bool] = {}
    for line in proc.stdout.splitlines():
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
        if name not in sym_addr or typ == "T":
            sym_addr[name] = addr
        if name not in is_local:
            is_local[name] = not sym_is_global
        elif sym_is_global:
            is_local[name] = False

    if not sym_addr:
        raise RuntimeError(
            f"No defined text symbols found in {so_path} (ensure unstripped ELF is passed)"
        )
    return sym_addr, addr_sym, is_local


def lookup_hot_count(hot_counts: dict[str, int], sym: str) -> int:
    cnt = hot_counts.get(sym, 0)
    if cnt > 0:
        return cnt
    for sep in (".llvm.", ".__uniq."):
        if sep in sym:
            base = sym.split(sep, 1)[0]
            cnt = hot_counts.get(base, 0)
            if cnt > 0:
                return cnt
    return 0


def scan_bl_edges(
    llvm_objdump: str,
    so_path: str,
    hot_counts: dict[str, int],
    sym_addr: dict[str, int],
) -> tuple[list[tuple[str, int, str, int]], int]:
    fn_hdr_re = re.compile(r"^([0-9a-fA-F]+)\s+<([^>]+)>:$")
    bl_re = re.compile(r"^\s*([0-9a-fA-F]+):\s+(?:bl|b)\s+(?:0x)?([0-9a-fA-F]+)\s+<([^>+]+)>")

    proc = subprocess.Popen(
        [llvm_objdump, "-d", "--no-show-raw-insn", so_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )
    edges: dict[tuple[str, int, str], int] = defaultdict(int)
    cur_fn: str | None = None
    cur_fn_addr = 0
    cur_fn_cnt = 0
    hot_fns_seen = 0
    assert proc.stdout is not None
    for line in proc.stdout:
        c0 = line[0] if line else ""
        if c0 and c0 not in " \t\n":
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
        if "bl" not in line and "\tb" not in line and " b " not in line:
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
        callee_cnt = lookup_hot_count(hot_counts, callee)
        if callee_cnt <= 0:
            continue
        weight = min(cur_fn_cnt, callee_cnt)
        # Keep edge weight bounded so BOLT does not overflow uint64 sums
        if weight > 50_000_000:
            weight = 50_000_000
        off = insn_addr - cur_fn_addr
        if off >= 0:
            key = (cur_fn, off, callee)
            if weight > edges[key]:
                edges[key] = weight

    err_txt = proc.stderr.read() if proc.stderr else ""
    rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f"llvm-objdump failed (rc={rc}): {err_txt.strip()}")

    out_edges = [(c, o, d, w) for (c, o, d), w in edges.items()]
    out_edges.sort(key=lambda x: (-x[3], x[0], x[1], x[2]))
    return out_edges, hot_fns_seen


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Generate clean-room llvm-bolt .fdata from NDK 28.2 PGO .profdata + unstripped ARM64 ELF"
    )
    ap.add_argument("--llvm-profdata", default=None, help="Path to NDK llvm-profdata")
    ap.add_argument("--llvm-nm", default=None, help="Path to NDK llvm-nm")
    ap.add_argument("--llvm-objdump", default=None, help="Path to NDK llvm-objdump")
    ap.add_argument("--profdata", required=True, help="Input merged .profdata file")
    ap.add_argument(
        "--so",
        "--binary",
        "--symbols",
        dest="so",
        required=True,
        help="Input unstripped ARM64 shared library / ELF binary",
    )
    ap.add_argument("--out", required=True, help="Output BOLT .fdata file path")
    ap.add_argument("--json", dest="json_out", default=None, help="Optional JSON report path")
    ap.add_argument("--max-edges", type=int, default=120000, help="Maximum call edges to emit")
    args = ap.parse_args(argv)

    out_path = Path(args.out)
    try:
        ndk_bin = _resolve_ndk_toolchain_bin()
        llvm_profdata = _resolve_tool(args.llvm_profdata, "llvm-profdata", ndk_bin)
        llvm_nm = _resolve_tool(args.llvm_nm, "llvm-nm", ndk_bin)
        llvm_objdump = _resolve_tool(args.llvm_objdump, "llvm-objdump", ndk_bin)

        hot_counts, total_fns = parse_profdata(llvm_profdata, args.profdata)
        print(
            f"[BOLT_FDATA] Parsed {len(hot_counts)}/{total_fns} hot functions from {args.profdata}"
        )
        sym_addr, _, is_local = parse_nm_text_syms(llvm_nm, args.so)
        print(f"[BOLT_FDATA] Loaded {len(sym_addr)} text symbols from {args.so}")
        edges, hot_seen = scan_bl_edges(llvm_objdump, args.so, hot_counts, sym_addr)
        if args.max_edges > 0 and len(edges) > args.max_edges:
            edges = edges[: args.max_edges]

        if not edges:
            if out_path.exists():
                out_path.unlink()
            raise RuntimeError(
                f"Zero inter-function call edges matched between profdata ({len(hot_counts)} hot fns) "
                f"and {args.so} ({hot_seen} hot symbols matched)"
            )

        out_path.parent.mkdir(parents=True, exist_ok=True)
        tmp_out = out_path.with_suffix(out_path.suffix + ".tmp")
        with tmp_out.open("w", encoding="utf-8") as f:
            for caller, off, callee, weight in edges:
                c_fmt = f"{caller}/1" if is_local.get(caller, False) else caller
                d_fmt = f"{callee}/1" if is_local.get(callee, False) else callee
                f.write(f"1 {c_fmt} {off:x} 1 {d_fmt} 0 0 {weight}\n")
        tmp_out.replace(out_path)

        fdata_bytes = out_path.stat().st_size
        fdata_sha256 = hashlib.sha256(out_path.read_bytes()).hexdigest()
        report = {
            "schema_version": "2.1.0",
            "profdata": str(Path(args.profdata).resolve()),
            "binary": str(Path(args.so).resolve()),
            "out_fdata": str(out_path.resolve()),
            "total_profdata_functions": total_fns,
            "hot_profdata_functions": len(hot_counts),
            "defined_text_symbols": len(sym_addr),
            "hot_functions_disassembled": hot_seen,
            "edges_emitted": len(edges),
            "fdata_bytes": fdata_bytes,
            "fdata_sha256": fdata_sha256,
            "pass": True,
        }
        if args.json_out:
            jp = Path(args.json_out)
            jp.parent.mkdir(parents=True, exist_ok=True)
            jp.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

        print(
            f"[BOLT_FDATA] Wrote {len(edges)} edges ({fdata_bytes} bytes) across "
            f"{hot_seen} hot functions -> {args.out}"
        )
        return 0
    except Exception as exc:
        print(f"[BOLT_FDATA] [ERR] {exc}", file=sys.stderr)
        if args.json_out:
            jp = Path(args.json_out)
            jp.parent.mkdir(parents=True, exist_ok=True)
            err_rep = {
                "schema_version": "2.1.0",
                "profdata": args.profdata,
                "binary": args.so,
                "out_fdata": args.out,
                "error": str(exc),
                "pass": False,
            }
            jp.write_text(json.dumps(err_rep, indent=2) + "\n", encoding="utf-8")
        return 1


if __name__ == "__main__":
    sys.exit(main())
