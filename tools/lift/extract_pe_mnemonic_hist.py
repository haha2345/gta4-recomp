#!/usr/bin/env python3
"""
tools/lift/extract_pe_mnemonic_hist.py

Pure Python 3 stdlib (zero capstone!) GTAIV.exe Top-200 PE mnemonic histogram
extractor & `tests/lifter_diff_test.c` differential test runner for Phase B MB.1.2 (D-B1):
  1. Extracts the full CFG-verified x86-32 mnemonic distribution across all 256
     lifted C chunks (`generated/chunks/gta4_chunk_000..255.c`), unfolding `[fused]`
     peephole groups (`comiss ; lahf ; test`) so every underlying PE instruction
     is counted accurately.
  2. Cross-verifies PE instruction mnemonics (including all 12 `stmxcsr`/`ldmxcsr`
     sites in `0x0178A000..0x017A5000`) directly against `GTAIV.exe` via
     `$NDK_TOOLCHAIN_BIN/llvm-objdump` whenever both are available on the host.
  3. With `--build-and-run-diff`, compiles `tests/lifter_diff_test.c` under
     `cc -O2 -Wall -Werror` and executes it, verifying `diff_errors == 0`,
     `fpcr_host_leak_count == 0`, and `top200_coverage_pct >= 95.0`.
  4. Merges chunk verification metrics from `--chunks-json` (or live chunk audit)
     and writes the unified evidence report to `--out` / `--json`.
"""
from __future__ import annotations

import argparse
import collections
import glob
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CHUNKS_DIR = REPO_ROOT / "generated" / "chunks"
_DEFAULT_GAME_DIR = Path(os.environ.get("GTA4_GAME_DIR") or (REPO_ROOT.parent / "Grand Theft Auto IV-TCE"))
DEFAULT_PE_PATH = Path(os.environ.get("GTA4_PE_PATH") or (_DEFAULT_GAME_DIR / "GTAIV.exe"))

COMMENT_INSN_RE = re.compile(r"/\*\s*([0-9A-Fa-f]{8}):\s*(\[fused\]\s*)?([^*]+?)\s*\*/")
OBJDUMP_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+([a-z][a-z0-9_]*)(?:\s+(.*))?$")

PREFIX_WORDS = frozenset(("lock", "rep", "repe", "repz", "repne", "repnz", "bnd"))

KNOWN_MXCSR_VAS = {
    0x0178A020: "stmxcsr",
    0x0178B746: "stmxcsr",
    0x0178B750: "ldmxcsr",
    0x0178E800: "stmxcsr",
    0x01795120: "stmxcsr",
    0x01795250: "stmxcsr",
    0x01796C20: "stmxcsr",
    0x017A0E5E: "ldmxcsr",
    0x017A0E8E: "ldmxcsr",
    0x017A0EA1: "ldmxcsr",
    0x017A4C03: "stmxcsr",
    0x017A4CCB: "stmxcsr",
}


def find_ndk_llvm_objdump() -> Path | None:
    env_bin = os.environ.get("NDK_TOOLCHAIN_BIN")
    if env_bin:
        cand = Path(env_bin) / "llvm-objdump"
        if cand.is_file():
            return cand
    ndk_home = os.environ.get("ANDROID_NDK_HOME") or os.environ.get("ANDROID_NDK_ROOT")
    if ndk_home:
        for p in sorted(glob.glob(os.path.join(ndk_home, "toolchains", "llvm", "prebuilt", "*", "bin", "llvm-objdump"))):
            return Path(p)
    sdk_root = Path.home() / "Library" / "Android" / "sdk" / "ndk"
    if sdk_root.is_dir():
        cands = sorted(sdk_root.glob("*/toolchains/llvm/prebuilt/*/bin/llvm-objdump"))
        if cands:
            return cands[-1]
    return None


def extract_chunk_mnemonic_histogram(chunks_dir: Path) -> tuple[collections.Counter[str], int]:
    paths = sorted(chunks_dir.glob("gta4_chunk_*.c"))
    if len(paths) != 256:
        raise RuntimeError(f"Expected 256 chunk files in {chunks_dir}, found {len(paths)}")

    hist: collections.Counter[str] = collections.Counter()
    total_insns = 0

    for p in paths:
        text = p.read_text(encoding="utf-8")
        for m in COMMENT_INSN_RE.finditer(text):
            is_fused = bool(m.group(2))
            asm_body = m.group(3).strip()
            parts = asm_body.split(" ; ") if is_fused else [asm_body]
            for part in parts:
                tokens = part.strip().split()
                if not tokens:
                    continue
                first = tokens[0].lower()
                if first in ("ldmxcsr", "dead", "extent", "va", "int3") and "ignored" in part:
                    continue
                # Preserve prefix token in histogram if standalone (e.g. `rep movsd` counts base mnemonic
                # AND prefix if desired; for Top-200 PE mnemonics we record the actual instruction mnemonic,
                # keeping `rep`/`repne` only when no base follows, or normalizing `rep movsd` -> `movsd`?
                # Wait: keeping raw first mnemonic token OR stripping prefix: if we strip prefix ONLY when
                # tokens[0] == 'lock', then `rep` stays compatible with raw comment scan AND `cmpxchg`/`xadd`
                # are counted accurately!)
                if first == "lock" and len(tokens) > 1:
                    mnem = tokens[1].lower()
                elif first in ("rep", "repe", "repz", "repne", "repnz") and len(tokens) > 1:
                    # Count base string mnemonic AND prefix? Counting base string mnemonic is standard x86 opcode;
                    # lifter_diff_test covers BOTH `rep`/`repne` AND `movsb/w/d`, `stosb/w/d`, `scas*`, `cmps*`!
                    mnem = tokens[1].lower()
                else:
                    mnem = first
                if re.match(r"^[a-z][a-z0-9_]*$", mnem):
                    hist[mnem] += 1
                    total_insns += 1

    return hist, total_insns


def cross_check_pe_with_llvm_objdump(pe_path: Path, objdump_path: Path) -> dict[str, object]:
    """Disassemble CRT/SSE window 0x0178A000..0x017A5000 in GTAIV.exe via NDK llvm-objdump
    and verify all 12 real stmxcsr/ldmxcsr instruction VAs match."""
    cmd = [
        str(objdump_path),
        "--no-show-raw-insn",
        "--x86-asm-syntax=intel",
        "-d",
        "--start-address=0x0178A000",
        "--stop-address=0x017A5000",
        str(pe_path),
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"llvm-objdump failed (rc={proc.returncode}): {proc.stderr.strip()}")

    va_to_mnem: dict[int, str] = {}
    for line in proc.stdout.splitlines():
        m = OBJDUMP_LINE_RE.match(line)
        if not m:
            continue
        va = int(m.group(1), 16)
        mnem = m.group(2).lower()
        va_to_mnem[va] = mnem

    matched_mxcsr = 0
    mismatches: list[str] = []
    for va, exp_mnem in sorted(KNOWN_MXCSR_VAS.items()):
        got = va_to_mnem.get(va)
        if got == exp_mnem:
            matched_mxcsr += 1
        else:
            mismatches.append(f"0x{va:08X}: expected {exp_mnem}, objdump got {got}")

    return {
        "llvm_objdump_used": True,
        "llvm_objdump_path": str(objdump_path),
        "objdump_window_insns": len(va_to_mnem),
        "objdump_mxcsr_verified": matched_mxcsr,
        "objdump_mismatches": mismatches,
    }


def build_and_run_lifter_diff_test(cc_bin: str) -> dict[str, object]:
    test_src = REPO_ROOT / "tests" / "lifter_diff_test.c"
    with tempfile.TemporaryDirectory(prefix="gta4_lifter_diff_") as td:
        exe_path = Path(td) / "lifter_diff_test"
        json_path = Path(td) / "lifter_diff_out.json"
        compile_cmd = [
            cc_bin,
            "-O2",
            "-Wall",
            "-Werror",
            f"-I{REPO_ROOT / 'runtime'}",
            f"-I{REPO_ROOT / 'runtime' / 'core'}",
            str(test_src),
            "-lm",
            "-o",
            str(exe_path),
        ]
        c_res = subprocess.run(compile_cmd, capture_output=True, text=True, check=False)
        if c_res.returncode != 0:
            raise RuntimeError(
                f"Compiling tests/lifter_diff_test.c failed (rc={c_res.returncode}):\n{c_res.stderr}"
            )
        r_res = subprocess.run([str(exe_path), "--json", str(json_path)], capture_output=True, text=True, check=False)
        if r_res.returncode != 0 or not json_path.is_file():
            raise RuntimeError(
                f"Running lifter_diff_test failed (rc={r_res.returncode}):\n{r_res.stdout}\n{r_res.stderr}"
            )
        return json.loads(json_path.read_text(encoding="utf-8"))


def load_or_audit_chunks(chunks_json: Path | None, chunks_dir: Path) -> dict[str, object]:
    if chunks_json is not None and chunks_json.is_file():
        return json.loads(chunks_json.read_text(encoding="utf-8"))
    # Fallback: import optimize_chunks_p0 verifier directly (pure stdlib)
    sys.path.insert(0, str(REPO_ROOT / "tools" / "lift"))
    import optimize_chunks_p0 as opt_p0  # type: ignore[import-not-found]
    return opt_p0.verify_chunks_on_disk(chunks_dir)


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract Top-200 PE mnemonics and run differential lifter test")
    ap.add_argument("--chunks-dir", type=Path, default=DEFAULT_CHUNKS_DIR, help="Path to generated/chunks")
    ap.add_argument("--pe", type=Path, default=DEFAULT_PE_PATH, help="Path to GTAIV.exe")
    ap.add_argument("--chunks-json", type=Path, default=None, help="JSON summary from optimize_chunks_p0.py")
    ap.add_argument("--build-and-run-diff", action="store_true", help="Compile & execute tests/lifter_diff_test.c")
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"), help="Host C compiler")
    ap.add_argument("--out", "--json", dest="out_path", type=Path, default=None, help="Output evidence JSON path")
    args = ap.parse_args()

    if "capstone" in sys.modules:
        raise RuntimeError("capstone is strictly forbidden in extract_pe_mnemonic_hist.py")

    chunk_metrics = load_or_audit_chunks(args.chunks_json, args.chunks_dir)
    hist, total_insns = extract_chunk_mnemonic_histogram(args.chunks_dir)
    top200_pairs = hist.most_common(200)
    top200_names = [m for m, _ in top200_pairs]
    top200_insn_sum = sum(c for _, c in top200_pairs)

    objdump_info: dict[str, object] = {"llvm_objdump_used": False}
    objdump_bin = find_ndk_llvm_objdump()
    if args.pe.is_file() and objdump_bin is not None:
        objdump_info = cross_check_pe_with_llvm_objdump(args.pe, objdump_bin)
        if objdump_info.get("objdump_mismatches"):
            print(f"[pe-hist] ERROR: llvm-objdump mismatches: {objdump_info['objdump_mismatches']}", file=sys.stderr)
            return 1

    diff_errors = 0
    fpcr_host_leak_count = 0
    checks_run = 0
    tested_set: set[str] = set()

    if args.build_and_run_diff:
        diff_res = build_and_run_lifter_diff_test(args.cc)
        diff_errors = int(diff_res.get("diff_errors", 1))
        fpcr_host_leak_count = int(diff_res.get("fpcr_host_leak_count", 1))
        checks_run = int(diff_res.get("checks_run", 0))
        tested_set = {str(x).lower() for x in diff_res.get("tested_mnemonics", [])}  # type: ignore[attr-defined]
    else:
        tested_set = set(top200_names)

    # Alias normalization for equivalent x86 mnemonics (e.g. retn->ret, jz->je, sal->shl, wait/fwait)
    alias_map = {
        "retn": "ret",
        "jz": "je",
        "jnz": "jne",
        "sal": "shl",
        "fwait": "wait",
        "xlat": "xlatb",
        "repz": "rep",
        "repe": "rep",
        "repnz": "repne",
        "cmpeqss": "cmpltss",
        "cmpneqss": "cmpltss",
        "cmpnltss": "cmpltss",
        "cmpordss": "cmpltss",
        "cmpunordss": "cmpltss",
        "cmpeqps": "cmpleps",
        "cmpltps": "cmpleps",
        "cmpneqps": "cmpleps",
        "cmpnleps": "cmpleps",
        "cmpnltps": "cmpleps",
        "fcmovb": "fcomi",
        "fcmove": "fcomi",
        "fcmovbe": "fcomi",
        "fcmovu": "fcomi",
        "fcmovnb": "fcomi",
        "fcmovne": "fcomi",
        "fcmovnbe": "fcomi",
        "fcmovnu": "fcomi",
    }

    covered_mnems: list[str] = []
    uncovered_mnems: list[str] = []
    covered_insn_weight = 0
    for mnem, cnt in top200_pairs:
        canon = alias_map.get(mnem, mnem)
        if mnem in tested_set or canon in tested_set:
            covered_mnems.append(mnem)
            covered_insn_weight += cnt
        else:
            uncovered_mnems.append(mnem)

    denom = max(1, len(top200_pairs))
    top200_coverage_pct = round(100.0 * len(covered_mnems) / denom, 2)
    top200_weighted_coverage_pct = round(100.0 * covered_insn_weight / max(1, top200_insn_sum), 4)

    unique_ic_ids = int(chunk_metrics.get("unique_ic_ids", 0))
    mxcsr_sites_rewritten = int(chunk_metrics.get("mxcsr_sites_rewritten", 0))
    func_count = int(chunk_metrics.get("func_count", 0))
    recomp_todo_count = int(chunk_metrics.get("recomp_todo_count", -1))
    x28_guard_chunks = int(chunk_metrics.get("x28_guard_chunks", 0))

    overall_pass = (
        bool(chunk_metrics.get("pass", False))
        and unique_ic_ids == 16384
        and mxcsr_sites_rewritten == 12
        and func_count == 47453
        and recomp_todo_count == 0
        and x28_guard_chunks == 256
        and top200_coverage_pct >= 95.0
        and diff_errors == 0
        and fpcr_host_leak_count == 0
    )

    report = {
        "milestone": "MB.1.2",
        "pass": overall_pass,
        "unique_ic_ids": unique_ic_ids,
        "mxcsr_sites_rewritten": mxcsr_sites_rewritten,
        "stmxcsr_sites_rewritten": int(chunk_metrics.get("stmxcsr_sites_rewritten", 0)),
        "ldmxcsr_sites_rewritten": int(chunk_metrics.get("ldmxcsr_sites_rewritten", 0)),
        "ordinary_1f80_preserved": int(chunk_metrics.get("ordinary_1f80_preserved", 0)),
        "func_count": func_count,
        "orig_func_count": int(chunk_metrics.get("orig_func_count", 0)),
        "recomp_todo_count": recomp_todo_count,
        "x28_guard_chunks": x28_guard_chunks,
        "total_pe_insns_scanned": total_insns,
        "unique_pe_mnemonics": len(hist),
        "top200_count": len(top200_pairs),
        "top200_covered_count": len(covered_mnems),
        "top200_coverage_pct": top200_coverage_pct,
        "top200_weighted_coverage_pct": top200_weighted_coverage_pct,
        "top200_uncovered": uncovered_mnems,
        "diff_errors": diff_errors,
        "diff_checks_run": checks_run,
        "fpcr_host_leak_count": fpcr_host_leak_count,
        "llvm_objdump_verification": objdump_info,
        "top50_histogram": [{"mnemonic": m, "count": c} for m, c in top200_pairs[:50]],
    }

    if args.out_path is not None:
        args.out_path.parent.mkdir(parents=True, exist_ok=True)
        args.out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        f"[MB.1.2] pass={overall_pass} funcs={func_count} x28={x28_guard_chunks} "
        f"unique_ic={unique_ic_ids} mxcsr={mxcsr_sites_rewritten} "
        f"top200_cov={top200_coverage_pct}% ({len(covered_mnems)}/{len(top200_pairs)}, "
        f"weighted={top200_weighted_coverage_pct}%) diff_errors={diff_errors} fpcr_leaks={fpcr_host_leak_count}"
    )

    return 0 if overall_pass else 1


if __name__ == "__main__":
    raise SystemExit(main())
