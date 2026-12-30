#!/usr/bin/env python3
"""
tools/lift/gen_e10_devirt_hints.py

Extracts the Top-50 hottest monomorphic/dominant indirect call targets from
the Phase E IR-PGO profile (`build/pgo/gta4_y700_full.profdata`) for E10
(`GTA4_EXP_AOT_DEVIRT_TOPK=1`).

Safety invariants:
  - Strictly excludes synthetic HLE/COM thunks (VA >= 0x0E000000).
  - Strictly scans runtime/ for every dynamically registered override VA so we
    NEVER emit a direct L_XXXXXXXX guard that could bypass a runtime override
    (such as E02 staggered rendering hooks or rage_fixes hooks).
  - Allows unconditionally-wired NATIVE_DIRECT_OVERRIDES symbols (e.g.
    gta4_native_grc_set_render_state, gta4_native_grc_push_ps_const_f) ONLY
    when they are NOT shadowed by a separate conditional/E02 hook.
  - Restricts guard injection to hot lifted functions (PGO count >= 50,000)
    within each hot chunk so cold call sites pay zero extra compare overhead.
"""
from __future__ import annotations

import argparse
import ast
import json
import os
import re
import subprocess
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]

def load_native_direct_overrides() -> dict[int, str]:
    src = (REPO_ROOT / "tools" / "lift" / "gta4_lift.py").read_text(encoding="utf-8")
    tree = ast.parse(src)
    for node in tree.body:
        if isinstance(node, ast.Assign):
            for t in node.targets:
                if isinstance(t, ast.Name) and t.id == "NATIVE_DIRECT_OVERRIDES":
                    return ast.literal_eval(node.value)
    return {}

DEFAULT_PROFDATA = REPO_ROOT / "build" / "pgo" / "gta4_y700_full.profdata"
DEFAULT_OUT = REPO_ROOT / "docs" / "experiments" / "evidence" / "e10_pgo_topk_hints.json"
DEFAULT_LLVM_PROFDATA = Path(
    os.environ.get(
        "LLVM_PROFDATA",
        "/Users/mysterio/Library/Android/sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-profdata",
    )
)


def collect_runtime_override_vas() -> set[int]:
    """Scan runtime/ for every VA passed to override registration tables/calls."""
    vas: set[int] = set()
    # Explicit calls: register_override*(0xXXXXXXXXu, ...)
    call_re = re.compile(r"register_override[a-zA-Z0-9_]*\s*\(\s*0x([0-9A-Fa-f]{6,8})u?")
    # Table rows: { 0xXXXXXXXXu, sym, ... } in native_overrides / rage_fixes
    row_re = re.compile(r"\{\s*0x([0-9A-Fa-f]{6,8})u?\s*,\s*[a-zA-Z_][a-zA-Z0-9_]*")
    # Constant macros: GTA4_VA_* = 0xXXXXXXXXu
    va_const_re = re.compile(r"GTA4_VA_[A-Z0-9_]+\s*=\s*0x([0-9A-Fa-f]{6,8})u?")
    for sub in ("runtime/native_overrides", "runtime/rage_fixes", "runtime/core"):
        d = REPO_ROOT / sub
        if not d.is_dir():
            continue
        for p in d.rglob("*"):
            if p.suffix not in (".c", ".cpp", ".h"):
                continue
            txt = p.read_text(encoding="utf-8", errors="ignore")
            for rx in (call_re, row_re, va_const_re):
                for m in rx.finditer(txt):
                    va = int(m.group(1), 16)
                    if 0x00400000 <= va < 0x02000000:
                        vas.add(va)
    return vas


def collect_lifted_decls(decls_path: Path) -> set[str]:
    syms: set[str] = set()
    rx = re.compile(r"extern\s+void\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(")
    for line in decls_path.read_text(encoding="utf-8").splitlines():
        m = rx.match(line.strip())
        if m:
            syms.add(m.group(1))
    return syms


def parse_profdata(llvm_profdata: Path, profdata: Path):
    cmd = [str(llvm_profdata), "show", "--ic-targets", "--counts", "--all-functions", str(profdata)]
    res = subprocess.run(cmd, capture_output=True, text=True, check=True)

    fn_max_counts: dict[str, int] = {}
    chunk_ic_targets: dict[str, dict[str, int]] = {}

    cur_fn: str | None = None
    cur_chunk: str | None = None
    in_ic = False
    chunk_re = re.compile(r"(gta4_chunk_\d{3}\.c);dispatch_icall$")
    ic_row_re = re.compile(r"\[\s*(\d+),\s*([^,]+),\s*(\d+)\s*\]")

    for line in res.stdout.splitlines():
        if line.startswith("  ") and not line.startswith("    ") and line.endswith(":"):
            cur_fn = line.strip()[:-1]
            m = chunk_re.search(cur_fn)
            cur_chunk = m.group(1) if m else None
            in_ic = False
        elif cur_fn and line.startswith("    Block counts: ["):
            inner = line.split("[", 1)[1].rsplit("]", 1)[0].strip()
            if inner:
                mx = max(int(x.strip()) for x in inner.split(",") if x.strip())
                short = cur_fn.split(";")[-1]
                if short.startswith("L_") and mx > fn_max_counts.get(short, 0):
                    fn_max_counts[short] = mx
        elif "Indirect Target Results:" in line:
            in_ic = True
        elif in_ic and "[" in line and cur_chunk:
            m = ic_row_re.search(line)
            if m:
                site = int(m.group(1))
                sym = m.group(2).strip().split(";")[-1]
                cnt = int(m.group(3))
                # Site 1 is the primary IC hit call site (`slot->fn(c)` for VA < 0x0E000000)
                if site == 1 and cnt > 0:
                    d = chunk_ic_targets.setdefault(cur_chunk, {})
                    d[sym] = d.get(sym, 0) + cnt
        elif in_ic and not line.startswith("\t") and not line.startswith("      "):
            in_ic = False

    return fn_max_counts, chunk_ic_targets


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--profdata", type=Path, default=DEFAULT_PROFDATA)
    ap.add_argument("--llvm-profdata", type=Path, default=DEFAULT_LLVM_PROFDATA)
    ap.add_argument("--chunks-dir", type=Path, default=REPO_ROOT / "generated" / "chunks")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--top-k", type=int, default=50)
    ap.add_argument("--min-count", type=int, default=1_000_000)
    ap.add_argument("--min-share", type=float, default=0.25)
    ap.add_argument("--min-hot-fn-count", type=int, default=50_000)
    args = ap.parse_args()

    decls_syms = collect_lifted_decls(args.chunks_dir / "gta4_lifted_decls.h")
    runtime_ovr_vas = collect_runtime_override_vas()

    native_direct_overrides = load_native_direct_overrides()
    # Map NATIVE_DIRECT_OVERRIDES symbol -> VA (only symbols explicitly wired in gta4_lift.py)
    native_sym_to_va: dict[str, int] = {
        sym: va for va, sym in native_direct_overrides.items()
        if sym in decls_syms
    }
    native_vas = set(native_direct_overrides.keys())
    # Dynamic/conditional override VAs that are NOT static NATIVE_DIRECT_OVERRIDES must be excluded
    dynamic_only_ovr_vas = runtime_ovr_vas - native_vas
    # Also exclude any E02 staggered-rendering VAs explicitly just in case
    e02_protected_vas = {
        0x014AE480, 0x012BCB30, 0x00F646D0, 0x00F648A0, 0x00F64FC0,
        0x00EA01F0, 0x00EA0300, 0x00DA86A0,
    }
    forbidden_vas = dynamic_only_ovr_vas | e02_protected_vas

    fn_max_counts, chunk_ic_targets = parse_profdata(args.llvm_profdata, args.profdata)

    # Map each chunk file -> list of hot lifted functions defined inside it
    chunk_hot_fns: dict[str, list[str]] = {}
    fn_hdr_re = re.compile(r"^void (L_[0-9A-Fa-f]{8}(?:_orig)?)\(CPU \* __restrict c\)$")
    for cp in sorted(args.chunks_dir.glob("gta4_chunk_*.c")):
        hot: list[str] = []
        for line in cp.read_text(encoding="utf-8").splitlines():
            m = fn_hdr_re.match(line)
            if m:
                fn = m.group(1)
                if fn_max_counts.get(fn, 0) >= args.min_hot_fn_count:
                    hot.append(fn)
        if hot:
            chunk_hot_fns[cp.name] = hot

    # Rank candidate (chunk, sym, va, count, share)
    candidates: list[dict] = []
    lifted_sym_re = re.compile(r"^L_([0-9A-Fa-f]{8})$")
    for chunk_name, sym_counts in chunk_ic_targets.items():
        tot = sum(sym_counts.values())
        if tot < args.min_count:
            continue
        hot_fns = chunk_hot_fns.get(chunk_name, [])
        if not hot_fns:
            continue
        ranked = sorted(sym_counts.items(), key=lambda kv: kv[1], reverse=True)
        for sym, cnt in ranked[:2]:
            share = cnt / tot
            if cnt < args.min_count or share < args.min_share:
                continue
            va: int | None = None
            kind = "lifted"
            ml = lifted_sym_re.match(sym)
            if ml:
                va = int(ml.group(1), 16)
                if va in runtime_ovr_vas or va in forbidden_vas:
                    continue
                if sym not in decls_syms:
                    continue
            elif sym in native_sym_to_va:
                va = native_sym_to_va[sym]
                if va in e02_protected_vas:
                    continue
                kind = "native_override"
            else:
                continue
            candidates.append({
                "chunk": chunk_name,
                "va": f"0x{va:08X}",
                "va_int": va,
                "sym": sym,
                "kind": kind,
                "count": cnt,
                "chunk_ic_total": tot,
                "share": round(share, 4),
            })

    candidates.sort(key=lambda x: x["count"], reverse=True)
    top_entries = candidates[: args.top_k]

    # Group by chunk (max 2 targets per chunk)
    by_chunk: dict[str, dict] = {}
    for e in top_entries:
        c = by_chunk.setdefault(e["chunk"], {
            "chunk": e["chunk"],
            "hot_fns": chunk_hot_fns.get(e["chunk"], []),
            "targets": [],
        })
        if len(c["targets"]) < 2 and all(t["va"] != e["va"] for t in c["targets"]):
            c["targets"].append({
                "va": e["va"],
                "sym": e["sym"],
                "kind": e["kind"],
                "count": e["count"],
                "share": e["share"],
            })

    payload = {
        "schema_version": "1.0.0",
        "profdata": str(args.profdata.relative_to(REPO_ROOT)),
        "top_k_requested": args.top_k,
        "selected_entries": len(top_entries),
        "selected_chunks": len(by_chunk),
        "total_guarded_pgo_calls": sum(e["count"] for e in top_entries),
        "runtime_override_vas_scanned": len(runtime_ovr_vas),
        "chunks": by_chunk,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    print(f"[E10_HINTS] Wrote {args.out}: entries={len(top_entries)} chunks={len(by_chunk)} "
          f"guarded_pgo_calls={payload['total_guarded_pgo_calls']/1e6:.2f}M")
    for i, e in enumerate(top_entries[:20], 1):
        print(f"  {i:2d}. {e['chunk']} -> {e['va']} ({e['sym']}, {e['kind']}) "
              f"cnt={e['count']/1e6:.2f}M ({e['share']*100:.1f}%) hot_fns={len(chunk_hot_fns[e['chunk']])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
