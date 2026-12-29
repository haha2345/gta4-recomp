#!/usr/bin/env python3
"""
tools/qa/audit_pgo_bolt_ic.py

Phase E ME.2.1 (D-E1) Zero-Fake-PASS Auditor for:
  1. `ic`    : Configurable per-thread Inline Cache (`GTA4_CPU_IC_SIZE` default 16384u / 256 KiB,
               8192u / 128 KiB support, compile-time power-of-two & valid-set assertions,
               `GTA4_CPU_IC_MASK`, `dispatch.h:4` cleanup, `gta4_dispatch_get_ic_slots()`,
               `build_android_arm64.sh` IC/PGO wiring, and standalone `cpu_fpcr_safeseh_test.c`
               regression without `dispatch.c`).
  2. `abi`   : Real link-time ABI mismatch sentinel (`gta4_abi_ic_slots_8192` vs
               `gta4_abi_ic_slots_16384`) verified via positive homogenous links and negative
               cross-size links (`8192` vs `16384` in both directions on host `cc` and Android
               NDK `aarch64-linux-android35-clang -fuse-ld=lld -Wl,--gc-sections`).
  3. `undef3`: `android/app/src/main/cpp/CMakeLists.txt` adds all 3 strong profile undefined
               linker flags (`-Wl,--undefined=__llvm_profile_{set_filename,write_file,reset_counters}`)
               exclusively under `GTA4_PGO_MODE=gen`.
  4. `x28`   : `-ffixed-x28` + `+nosve` enforced on Android ARM64 `gta4recomp` target,
               `gta4_runtime`, and `tools/android/build_android_arm64.sh`, plus NDK ARM64
               disassembly check verifying zero stray `x28`/`w28` writes in `dispatch.c`.
  5. `ndk`   : Sources `tools/android/_env.sh` and verifies NDK 28.2 tools (`llvm-profdata`,
               `llvm-bolt`, `llvm-objdump`, `llvm-addr2line`, `aarch64-linux-android35-clang`)
               and `$ANDROID_NDK_HOME/simpleperf/bin/android/arm64/simpleperf` (ELF64 AArch64).
  6. `bnch`  : Deterministic `16384` vs `8192` IC microbenchmark execution, checksum parity,
               and exact `262,144` B vs `131,072` B (`-50%`) IC footprint verification.

Pure Python 3 stdlib only. Dynamically populates `gates` with ONLY passing gate IDs.
Exits 0 iff all 6 required gates pass.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]

REQUIRED_GATES: Tuple[str, ...] = ("ic", "abi", "undef3", "x28", "ndk", "bnch")

PGO_UNDEF_FLAGS: Tuple[str, ...] = (
    "-Wl,--undefined=__llvm_profile_set_filename",
    "-Wl,--undefined=__llvm_profile_write_file",
    "-Wl,--undefined=__llvm_profile_reset_counters",
)


def strip_c_comments(src: str) -> str:
    """Strip /* ... */ and // ... comments while preserving string literals."""
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*'
    )

    def _repl(match: re.Match[str]) -> str:
        s = match.group(0)
        if s.startswith("/") and (s.startswith("/*") or s.startswith("//")):
            return " "
        return s

    return pattern.sub(_repl, src)


def strip_cmake_comments(src: str) -> str:
    """Strip CMake '#' line comments outside double-quoted strings."""
    out_lines: List[str] = []
    for line in src.splitlines():
        in_str = False
        esc = False
        buf: List[str] = []
        for ch in line:
            if esc:
                buf.append(ch)
                esc = False
                continue
            if ch == "\\":
                buf.append(ch)
                esc = True
                continue
            if ch == '"':
                in_str = not in_str
                buf.append(ch)
                continue
            if ch == "#" and not in_str:
                break
            buf.append(ch)
        out_lines.append("".join(buf))
    return "\n".join(out_lines)


def strip_shell_comments(src: str) -> str:
    """Strip shell '#' comments outside quotes for static script inspection."""
    out_lines: List[str] = []
    for line in src.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("#"):
            continue
        out_lines.append(line)
    return "\n".join(out_lines)


def _resolve_file(repo_root: pathlib.Path, rel: str) -> pathlib.Path:
    cand = repo_root / rel
    if cand.is_file():
        return cand
    return REPO_ROOT_DEFAULT / rel


def resolve_ndk_env(repo_root: pathlib.Path) -> Dict[str, Any]:
    """Source tools/android/_env.sh under bash and verify NDK 28.2 tools + simpleperf."""
    env_sh = _resolve_file(repo_root, "tools/android/_env.sh")
    if not env_sh.is_file():
        return {"ok": False, "errors": [f"missing _env.sh: {env_sh}"], "tools": {}}

    probe = (
        'source "$1" >/dev/null 2>&1 && '
        'printf "ANDROID_NDK_HOME=%s\\nNDK_TOOLCHAIN_BIN=%s\\nADB=%s\\n" '
        '"${ANDROID_NDK_HOME:-}" "${NDK_TOOLCHAIN_BIN:-}" "${ADB:-}"'
    )
    proc = subprocess.run(
        ["bash", "-c", probe, "_", str(env_sh)],
        capture_output=True,
        text=True,
        timeout=15,
    )
    if proc.returncode != 0:
        return {
            "ok": False,
            "errors": [f"sourcing _env.sh failed rc={proc.returncode}: {proc.stderr.strip()}"],
            "tools": {},
        }

    kv: Dict[str, str] = {}
    for line in proc.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k.strip()] = v.strip()

    ndk_home_s = kv.get("ANDROID_NDK_HOME", "")
    ndk_bin_s = kv.get("NDK_TOOLCHAIN_BIN", "")
    errors: List[str] = []
    if not ndk_home_s:
        errors.append("ANDROID_NDK_HOME empty after sourcing _env.sh")
    if not ndk_bin_s:
        errors.append("NDK_TOOLCHAIN_BIN empty after sourcing _env.sh")
    if "28.2" not in ndk_home_s:
        errors.append(f"ANDROID_NDK_HOME is not NDK 28.2: {ndk_home_s!r}")

    ndk_home = pathlib.Path(ndk_home_s) if ndk_home_s else pathlib.Path("/nonexistent")
    ndk_bin = pathlib.Path(ndk_bin_s) if ndk_bin_s else pathlib.Path("/nonexistent")

    host_tools = (
        "aarch64-linux-android35-clang",
        "llvm-profdata",
        "llvm-bolt",
        "llvm-objdump",
        "llvm-addr2line",
    )
    verified_tools: Dict[str, str] = {}
    tool_versions: Dict[str, str] = {}
    for tname in host_tools:
        tp = ndk_bin / tname
        if not (tp.is_file() and os.access(tp, os.X_OK) and tp.stat().st_size > 0):
            errors.append(f"missing or non-executable NDK host tool: {tp}")
        else:
            verified_tools[tname] = str(tp)
            if tname in ("llvm-profdata", "llvm-bolt", "llvm-objdump", "llvm-addr2line"):
                vproc = subprocess.run(
                    [str(tp), "--version"],
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                if vproc.returncode != 0:
                    errors.append(f"{tname} --version failed rc={vproc.returncode}")
                else:
                    first_line = next(
                        (ln.strip() for ln in vproc.stdout.splitlines() if ln.strip()),
                        "",
                    )
                    tool_versions[tname] = first_line

    simpleperf_p = ndk_home / "simpleperf" / "bin" / "android" / "arm64" / "simpleperf"
    simpleperf_elf_aarch64 = False
    simpleperf_size = 0
    if not (simpleperf_p.is_file() and simpleperf_p.stat().st_size > 65536):
        errors.append(f"missing or truncated target arm64 simpleperf: {simpleperf_p}")
    else:
        simpleperf_size = simpleperf_p.stat().st_size
        with simpleperf_p.open("rb") as fp:
            hdr = fp.read(20)
        if len(hdr) == 20 and hdr[:4] == b"\x7fELF" and hdr[4] == 2 and hdr[5] == 1:
            (_etype, emachine) = struct.unpack("<HH", hdr[16:20])
            simpleperf_elf_aarch64 = emachine == 0xB7  # EM_AARCH64
        if not simpleperf_elf_aarch64:
            errors.append(f"simpleperf is not ELF64 LE EM_AARCH64: {simpleperf_p}")
        else:
            verified_tools["simpleperf_android_arm64"] = str(simpleperf_p)

    return {
        "ok": len(errors) == 0,
        "android_ndk_home": ndk_home_s,
        "ndk_toolchain_bin": ndk_bin_s,
        "adb": kv.get("ADB", ""),
        "tools": verified_tools,
        "tool_versions": tool_versions,
        "simpleperf_elf64_aarch64": simpleperf_elf_aarch64,
        "simpleperf_size_bytes": simpleperf_size,
        "errors": errors,
    }


def audit_ic_sources_static(repo_root: pathlib.Path) -> Dict[str, Any]:
    """Static contract audit of cpu.h, dispatch.h, dispatch.c, and build_android_arm64.sh."""
    errors: List[str] = []

    cpu_h = repo_root / "runtime/core/cpu.h"
    disp_h = repo_root / "runtime/core/dispatch.h"
    disp_c = repo_root / "runtime/core/dispatch.c"
    build_sh = repo_root / "tools/android/build_android_arm64.sh"

    for p, label in (
        (cpu_h, "runtime/core/cpu.h"),
        (disp_h, "runtime/core/dispatch.h"),
        (disp_c, "runtime/core/dispatch.c"),
        (build_sh, "tools/android/build_android_arm64.sh"),
    ):
        if not p.is_file():
            errors.append(f"missing required file: {label}")
    if errors:
        return {"ok": False, "errors": errors}

    cpu_raw = cpu_h.read_text(encoding="utf-8")
    disp_h_raw = disp_h.read_text(encoding="utf-8")
    disp_c_raw = disp_c.read_text(encoding="utf-8")
    build_sh_raw = build_sh.read_text(encoding="utf-8")

    # Pure C11 header check on cpu.h and dispatch.h (no '//' comments)
    for rel_name, txt in (("runtime/core/cpu.h", cpu_raw), ("runtime/core/dispatch.h", disp_h_raw)):
        for lineno, line in enumerate(txt.splitlines(), 1):
            if "//" in line:
                errors.append(f"{rel_name}:{lineno} contains C++ '//' comment")

    cpu_nc = strip_c_comments(cpu_raw)
    disp_h_nc = strip_c_comments(disp_h_raw)
    disp_c_nc = strip_c_comments(disp_c_raw)
    build_sh_nc = strip_shell_comments(build_sh_raw)

    if not re.search(r"#\s*ifndef\s+GTA4_CPU_IC_SIZE\b", cpu_nc):
        errors.append("cpu.h missing '#ifndef GTA4_CPU_IC_SIZE' guard")
    if not re.search(r"#\s*define\s+GTA4_CPU_IC_SIZE\s+16384u\b", cpu_nc):
        errors.append("cpu.h default GTA4_CPU_IC_SIZE is not 16384u")
    if "GTA4_CPU_IC_MASK" not in cpu_nc:
        errors.append("cpu.h missing GTA4_CPU_IC_MASK definition")
    if "8192u" not in cpu_nc or "16384u" not in cpu_nc:
        errors.append("cpu.h missing 8192u/16384u IC size checks")
    if "gta4_abi_ic_slots_8192" not in cpu_nc or "gta4_abi_ic_slots_16384" not in cpu_nc:
        errors.append("cpu.h missing gta4_abi_ic_slots_{8192,16384} declarations")

    # Verify dispatch.h line 4 stale '4096-slot' is gone and getter is exported
    header_top = "\n".join(disp_h_raw.splitlines()[:12])
    if "4096-slot" in header_top:
        errors.append("dispatch.h top header comment still contains stale '4096-slot'")
    if not re.search(r"\buint32_t\s+gta4_dispatch_get_ic_slots\s*\(\s*void\s*\)\s*;", disp_h_nc):
        errors.append("dispatch.h missing 'uint32_t gta4_dispatch_get_ic_slots(void);'")

    # Verify dispatch.c defines sentinel & getter and has no hardcoded 16384/0x3FFF in code
    if not re.search(r"\buint32_t\s+gta4_dispatch_get_ic_slots\s*\(\s*void\s*\)", disp_c_nc):
        errors.append("dispatch.c missing gta4_dispatch_get_ic_slots(void) definition")
    if "GTA4_ABI_IC_SENTINEL_SYM" not in disp_c_nc:
        errors.append("dispatch.c missing GTA4_ABI_IC_SENTINEL_SYM definition")
    if re.search(r"\b16384u?\b|\b0x3FFF[uU]?\b", disp_c_nc):
        errors.append("dispatch.c contains hardcoded 16384 / 0x3FFF literal instead of GTA4_CPU_IC_SIZE")

    # Verify build_android_arm64.sh wires GTA4_CPU_IC_SIZE, -ffixed-x28, +nosve, PGO_MODE
    if "GTA4_CPU_IC_SIZE" not in build_sh_nc or "-DGTA4_CPU_IC_SIZE=" not in build_sh_nc:
        errors.append("build_android_arm64.sh missing GTA4_CPU_IC_SIZE -> -DGTA4_CPU_IC_SIZE wiring")
    if "-ffixed-x28" not in build_sh_nc:
        errors.append("build_android_arm64.sh missing -ffixed-x28")
    if "+nosve" not in build_sh_nc:
        errors.append("build_android_arm64.sh missing +nosve")
    for pgo_tok in ("off)", "gen)", "use)", "-fprofile-generate", "-fprofile-use="):
        if pgo_tok not in build_sh_nc:
            errors.append(f"build_android_arm64.sh missing PGO token: {pgo_tok}")

    return {"ok": len(errors) == 0, "errors": errors}


def _extract_cmake_command_blocks(cmake_nc: str, cmd_name: str) -> List[str]:
    """Extract balanced `cmd_name(...)` argument bodies from comment-stripped CMake text."""
    blocks: List[str] = []
    pat = re.compile(rf"\b{re.escape(cmd_name)}\s*\(", re.IGNORECASE)
    pos = 0
    while True:
        m = pat.search(cmake_nc, pos)
        if not m:
            break
        start = m.end()
        depth = 1
        i = start
        in_str = False
        while i < len(cmake_nc) and depth > 0:
            ch = cmake_nc[i]
            if ch == '"' and (i == 0 or cmake_nc[i - 1] != "\\"):
                in_str = not in_str
            elif not in_str:
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
            i += 1
        if depth == 0:
            blocks.append(cmake_nc[start : i - 1])
        pos = i
    return blocks


def audit_cmake_pgo_and_x28(repo_root: pathlib.Path) -> Dict[str, Any]:
    """Audit android/app/src/main/cpp/CMakeLists.txt (and root CMakeLists.txt) for undef3 and x28."""
    undef3_errors: List[str] = []
    x28_errors: List[str] = []

    android_cmake = repo_root / "android/app/src/main/cpp/CMakeLists.txt"
    if not android_cmake.is_file():
        android_cmake = _resolve_file(repo_root, "android/app/src/main/cpp/CMakeLists.txt")
    root_cmake = repo_root / "CMakeLists.txt"
    if not root_cmake.is_file():
        root_cmake = _resolve_file(repo_root, "CMakeLists.txt")

    if not android_cmake.is_file():
        msg = f"missing Android CMakeLists.txt: {android_cmake}"
        return {
            "undef3_ok": False,
            "x28_ok": False,
            "undef3_errors": [msg],
            "x28_errors": [msg],
        }

    ac_nc = strip_cmake_comments(android_cmake.read_text(encoding="utf-8"))

    # 1. Extract the PGO_MODE == "gen" branch up to elseif/else/endif
    gen_match = re.search(
        r'if\s*\(\s*[A-Za-z0-9_]+\s+STREQUAL\s+"gen"\s*\)(.*?)(?:\belseif\s*\(|\belse\s*\(|\bendif\s*\()',
        ac_nc,
        re.DOTALL | re.IGNORECASE,
    )
    if not gen_match:
        undef3_errors.append("Could not locate PGO_MODE STREQUAL \"gen\" block in Android CMakeLists.txt")
    else:
        gen_body = gen_match.group(1)
        for flag in PGO_UNDEF_FLAGS:
            if flag not in gen_body:
                undef3_errors.append(f"PGO gen block missing required linker flag: {flag}")
        if "-fprofile-generate" not in gen_body:
            undef3_errors.append("PGO gen block missing -fprofile-generate")

    # Ensure GTA4_PGO_LINK_FLAGS is actually linked onto gta4recomp
    tlo_blocks = _extract_cmake_command_blocks(ac_nc, "target_link_options")
    gta4recomp_tlo = [
        b for b in tlo_blocks if re.match(r"\s*gta4recomp\b", b)
    ]
    if not any("GTA4_PGO_LINK_FLAGS" in b for b in gta4recomp_tlo):
        undef3_errors.append("target_link_options(gta4recomp ...) does not include ${GTA4_PGO_LINK_FLAGS}")

    # Ensure the 3 undefined flags are NOT unconditionally outside the gen block
    if gen_match:
        outside_gen = ac_nc[: gen_match.start()] + ac_nc[gen_match.end() :]
        for flag in PGO_UNDEF_FLAGS:
            if flag in outside_gen:
                undef3_errors.append(f"Flag {flag} leaked outside PGO_MODE=gen block")

    # Verify GTA4_CPU_IC_SIZE is wired onto gta4recomp and gta4_runtime
    tcd_blocks = _extract_cmake_command_blocks(ac_nc, "target_compile_definitions")
    if not any(re.match(r"\s*gta4recomp\b", b) and "GTA4_CPU_IC_SIZE=" in b for b in tcd_blocks):
        undef3_errors.append("Android CMakeLists.txt missing GTA4_CPU_IC_SIZE definition on gta4recomp")
    if not any(re.match(r"\s*gta4_runtime\b", b) and "GTA4_CPU_IC_SIZE=" in b for b in tcd_blocks):
        undef3_errors.append("Android CMakeLists.txt missing GTA4_CPU_IC_SIZE definition on gta4_runtime")

    # 2. Verify -ffixed-x28 on BOTH gta4recomp and gta4_runtime, plus +nosve
    tco_blocks = _extract_cmake_command_blocks(ac_nc, "target_compile_options")
    gta4recomp_tco = [b for b in tco_blocks if re.match(r"\s*gta4recomp\b", b)]
    gta4runtime_tco = [b for b in tco_blocks if re.match(r"\s*gta4_runtime\b", b)]

    if not gta4recomp_tco:
        x28_errors.append("Missing target_compile_options(gta4recomp ...) in Android CMakeLists.txt")
    elif not any(re.search(r"(?:^|\s)-ffixed-x28(?:\s|$)", b) for b in gta4recomp_tco):
        x28_errors.append("target_compile_options(gta4recomp ...) is missing -ffixed-x28")

    if not gta4runtime_tco:
        x28_errors.append("Missing target_compile_options(gta4_runtime ...) in Android CMakeLists.txt")
    elif not any(re.search(r"(?:^|\s)-ffixed-x28(?:\s|$)", b) for b in gta4runtime_tco):
        x28_errors.append("target_compile_options(gta4_runtime ...) is missing -ffixed-x28")

    if "+nosve" not in ac_nc:
        x28_errors.append("Android CMakeLists.txt missing +nosve in ARM64 ISA flags")
    if re.search(r"\+(?:sve2?|cssc|mops)\b", ac_nc):
        x28_errors.append("Android CMakeLists.txt contains forbidden +sve/+cssc/+mops ISA extension")

    build_sh = _resolve_file(repo_root, "tools/android/build_android_arm64.sh")
    if build_sh.is_file():
        b_nc = strip_shell_comments(build_sh.read_text(encoding="utf-8"))
        if "-ffixed-x28" not in b_nc or "+nosve" not in b_nc:
            x28_errors.append("build_android_arm64.sh missing -ffixed-x28 or +nosve")
    else:
        x28_errors.append("missing tools/android/build_android_arm64.sh")

    if root_cmake.is_file():
        rc_nc = strip_cmake_comments(root_cmake.read_text(encoding="utf-8"))
        if "GTA4_CPU_IC_SIZE" not in rc_nc:
            undef3_errors.append("Root CMakeLists.txt missing GTA4_CPU_IC_SIZE support")

    return {
        "undef3_ok": len(undef3_errors) == 0,
        "x28_ok": len(x28_errors) == 0,
        "undef3_errors": undef3_errors,
        "x28_errors": x28_errors,
    }


def verify_ndk_arm64_x28_object(
    repo_root: pathlib.Path,
    ndk_info: Dict[str, Any],
) -> Dict[str, Any]:
    """Cross-compile dispatch.c with NDK clang -ffixed-x28 and verify zero illegal x28/w28 writes."""
    tools = ndk_info.get("tools", {})
    clang_p = tools.get("aarch64-linux-android35-clang", "")
    objdump_p = tools.get("llvm-objdump", "")
    if not (clang_p and objdump_p):
        return {"ok": False, "error": "NDK clang or llvm-objdump unavailable"}

    disp_c = _resolve_file(repo_root, "runtime/core/dispatch.c")
    core_inc = disp_c.parent

    with tempfile.TemporaryDirectory(prefix="gta4_x28_probe_") as td:
        obj_p = pathlib.Path(td) / "dispatch_arm64.o"
        cproc = subprocess.run(
            [
                clang_p,
                "-O3",
                "-std=c11",
                "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
                "-mtune=cortex-x4",
                "-ffixed-x28",
                "-fPIC",
                "-DGTA4_CPU_IC_SIZE=8192u",
                f"-I{core_inc}",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-c",
                str(disp_c),
                "-o",
                str(obj_p),
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if cproc.returncode != 0:
            return {
                "ok": False,
                "error": f"NDK ARM64 compile of dispatch.c failed: {cproc.stderr.strip()}",
            }

        dproc = subprocess.run(
            [objdump_p, "-d", str(obj_p)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if dproc.returncode != 0:
            return {"ok": False, "error": f"llvm-objdump failed rc={dproc.returncode}"}

        # Every x28 appearance in dispatch.o must ONLY be the intentional trampoline
        # (`str x28, [sp, #-16]!`, `mov x28, x17`, `ldr x28, [sp], #16`) inside dispatch/ic_slow.
        bad_x28_lines: List[str] = []
        trampoline_x28_hits = 0
        for line in dproc.stdout.splitlines():
            if not re.search(r"\b[xw]28\b", line):
                continue
            if re.search(r"\b(?:str|ldr)\s+x28,\s*\[sp\b|\bmov\s+x28,\s*x17\b", line):
                trampoline_x28_hits += 1
            else:
                bad_x28_lines.append(line.strip())

        return {
            "ok": len(bad_x28_lines) == 0 and trampoline_x28_hits >= 2,
            "trampoline_x28_hits": trampoline_x28_hits,
            "illegal_x28_lines": bad_x28_lines[:10],
        }


def compile_and_run_ic_ab_suite(repo_root: pathlib.Path) -> Dict[str, Any]:
    """Compile & run tests/ic_ab_test.c for default, 16384u, 8192u, plus negative #error probes."""
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
    if not cc:
        return {"ic_ok": False, "bnch_ok": False, "errors": ["host cc/clang not found"]}

    test_c = _resolve_file(repo_root, "tests/ic_ab_test.c")
    disp_c = _resolve_file(repo_root, "runtime/core/dispatch.c")
    mem_c = _resolve_file(repo_root, "runtime/core/mem.c")
    core_dir = (repo_root / "runtime/core") if (repo_root / "runtime/core/cpu.h").is_file() else (REPO_ROOT_DEFAULT / "runtime/core")

    errors: List[str] = []
    for p, lbl in ((test_c, "tests/ic_ab_test.c"), (disp_c, "runtime/core/dispatch.c"), (mem_c, "runtime/core/mem.c")):
        if not p.is_file():
            errors.append(f"missing source: {lbl}")
    if errors:
        return {"ic_ok": False, "bnch_ok": False, "errors": errors}

    runs: Dict[str, Dict[str, Any]] = {}
    with tempfile.TemporaryDirectory(prefix="gta4_ic_ab_") as td:
        td_p = pathlib.Path(td)
        for tag, defs, exp_slots in (
            ("default", [], 16384),
            ("ic16384", ["-DGTA4_CPU_IC_SIZE=16384u"], 16384),
            ("ic8192", ["-DGTA4_CPU_IC_SIZE=8192u"], 8192),
        ):
            bin_p = td_p / f"ic_ab_{tag}"
            out_j = td_p / f"ic_ab_{tag}.json"
            c_cmd = [
                cc,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                *defs,
                f"-I{core_dir}",
                str(test_c),
                str(disp_c),
                str(mem_c),
                "-o",
                str(bin_p),
            ]
            cproc = subprocess.run(c_cmd, capture_output=True, text=True, timeout=60)
            if cproc.returncode != 0:
                errors.append(f"compile {tag} failed rc={cproc.returncode}: {cproc.stderr.strip()}")
                continue
            rproc = subprocess.run(
                [str(bin_p), "--expect-slots", str(exp_slots), "--bench-iters", "2000000", "--json", str(out_j)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if rproc.returncode != 0 or not out_j.is_file():
                errors.append(f"run {tag} failed rc={rproc.returncode}: {rproc.stderr.strip()}")
                continue
            data = json.loads(out_j.read_text(encoding="utf-8"))
            runs[tag] = data
            if data.get("pass") is not True:
                errors.append(f"{tag} reported pass != true")
            if data.get("compile_ic_slots") != exp_slots or data.get("runtime_ic_slots") != exp_slots:
                errors.append(f"{tag} slot mismatch: {data.get('compile_ic_slots')}/{data.get('runtime_ic_slots')} != {exp_slots}")

        # Negative compile-time assertions: non-power-of-2 (10000u) and unsupported power-of-2 (4096u) MUST fail
        probe_c = td_p / "bad_ic_probe.c"
        probe_c.write_text('#include "cpu.h"\nint main(void) { return (int)sizeof(CPU); }\n', encoding="utf-8")
        for bad_val in ("10000u", "4096u", "0u"):
            bproc = subprocess.run(
                [cc, "-std=c11", f"-DGTA4_CPU_IC_SIZE={bad_val}", f"-I{core_dir}", "-c", str(probe_c), "-o", str(td_p / "bad.o")],
                capture_output=True,
                text=True,
                timeout=30,
            )
            if bproc.returncode == 0:
                errors.append(f"compile-time guard failed to reject invalid GTA4_CPU_IC_SIZE={bad_val}")

        # Standalone regression: tests/cpu_fpcr_safeseh_test.c WITHOUT dispatch.c MUST still compile & pass with -Wall -Werror
        fpcr_test = _resolve_file(repo_root, "tests/cpu_fpcr_safeseh_test.c")
        tls_c = _resolve_file(repo_root, "runtime/core/tls_seh.c")
        runtime_dir = core_dir.parent
        fpcr_ok = False
        if fpcr_test.is_file() and tls_c.is_file():
            fpcr_bin = td_p / "cpu_fpcr_safeseh_test"
            fpcr_json = td_p / "fpcr.json"
            f_cproc = subprocess.run(
                [
                    cc,
                    "-O2",
                    "-Wall",
                    "-Werror",
                    "-pthread",
                    f"-I{runtime_dir}",
                    f"-I{core_dir}",
                    str(fpcr_test),
                    str(tls_c),
                    str(mem_c),
                    "-lm",
                    "-o",
                    str(fpcr_bin),
                ],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if f_cproc.returncode != 0:
                errors.append(f"standalone cpu_fpcr_safeseh_test compile failed: {f_cproc.stderr.strip()}")
            else:
                f_rproc = subprocess.run(
                    [str(fpcr_bin), "--json", str(fpcr_json)],
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                if f_rproc.returncode != 0 or not fpcr_json.is_file():
                    errors.append(f"standalone cpu_fpcr_safeseh_test run failed rc={f_rproc.returncode}")
                else:
                    fdata = json.loads(fpcr_json.read_text(encoding="utf-8"))
                    fpcr_ok = fdata.get("pass") is True and fdata.get("fpcr_host_leak_count") == 0
                    if not fpcr_ok:
                        errors.append("standalone cpu_fpcr_safeseh_test reported failure")
        else:
            errors.append("missing cpu_fpcr_safeseh_test.c or tls_seh.c")

    # Evaluate microbenchmark gate (`bnch`)
    bnch_errors: List[str] = []
    bnch_summary: Dict[str, Any] = {}
    r16 = runs.get("ic16384", {})
    r8 = runs.get("ic8192", {})
    b16 = r16.get("benchmark", {}) if isinstance(r16, dict) else {}
    b8 = r8.get("benchmark", {}) if isinstance(r8, dict) else {}

    if not b16 or not b8:
        bnch_errors.append("missing benchmark payloads for ic16384 or ic8192")
    else:
        ic_bytes_16 = r16.get("ic_sizeof_bytes", 0)
        ic_bytes_8 = r8.get("ic_sizeof_bytes", 0)
        cpu_bytes_16 = r16.get("cpu_sizeof_bytes", 0)
        cpu_bytes_8 = r8.get("cpu_sizeof_bytes", 0)
        chk16 = b16.get("checksum_hex", "")
        chk8 = b8.get("checksum_hex", "")
        if ic_bytes_16 != 262144 or ic_bytes_8 != 131072:
            bnch_errors.append(f"unexpected IC byte sizes: 16k={ic_bytes_16}, 8k={ic_bytes_8}")
        if cpu_bytes_16 != 262432 or cpu_bytes_8 != 131360:
            bnch_errors.append(f"unexpected CPU byte sizes: 16k={cpu_bytes_16}, 8k={cpu_bytes_8}")
        if not chk16 or chk16 == "0x0000000000000000" or chk16 != chk8:
            bnch_errors.append(f"benchmark checksum mismatch: 16k={chk16} vs 8k={chk8}")
        for k in ("monomorphic_elapsed_ns", "poly2_elapsed_ns", "ws12k_elapsed_ns"):
            if int(b16.get(k, 0)) <= 0 or int(b8.get(k, 0)) <= 0:
                bnch_errors.append(f"non-positive timing for {k}")
        if float(b16.get("ws12k_mops_per_sec", 0.0)) <= 0.0 or float(b8.get("ws12k_mops_per_sec", 0.0)) <= 0.0:
            bnch_errors.append("non-positive ws12k_mops_per_sec")

        bnch_summary = {
            "iterations": b16.get("iterations"),
            "checksum_parity_hex": chk16,
            "ic16384_bytes": ic_bytes_16,
            "ic8192_bytes": ic_bytes_8,
            "saved_bytes_per_cpu_thread": ic_bytes_16 - ic_bytes_8,
            "ic16384": b16,
            "ic8192": b8,
        }

    return {
        "ic_ok": len(errors) == 0 and fpcr_ok,
        "bnch_ok": len(errors) == 0 and len(bnch_errors) == 0,
        "standalone_fpcr_safeseh_pass": fpcr_ok,
        "runs": runs,
        "benchmark_comparison": bnch_summary,
        "errors": errors,
        "bnch_errors": bnch_errors,
    }


def run_abi_mismatch_link_tests(
    repo_root: pathlib.Path,
    ndk_info: Dict[str, Any],
) -> Dict[str, Any]:
    """Run real link-time ABI mismatch negative tests (8192 vs 16384 in both directions) + NDK lld --gc-sections test."""
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
    if not cc:
        return {"ok": False, "errors": ["host cc/clang not found"]}

    test_c = _resolve_file(repo_root, "tests/ic_ab_test.c")
    disp_c = _resolve_file(repo_root, "runtime/core/dispatch.c")
    mem_c = _resolve_file(repo_root, "runtime/core/mem.c")
    core_dir = (repo_root / "runtime/core") if (repo_root / "runtime/core/cpu.h").is_file() else (REPO_ROOT_DEFAULT / "runtime/core")

    errors: List[str] = []
    details: Dict[str, Any] = {}

    # Check lifted table sentinel presence if generated/chunks/gta4_lifted_table.c exists
    lifted_tbl = repo_root / "generated/chunks/gta4_lifted_table.c"
    if not lifted_tbl.is_file():
        lifted_tbl = REPO_ROOT_DEFAULT / "generated/chunks/gta4_lifted_table.c"
    if lifted_tbl.is_file():
        # Read only tail 2 KiB for speed on the 47K-line file
        with lifted_tbl.open("rb") as fp:
            fp.seek(max(0, lifted_tbl.stat().st_size - 2048))
            tail_txt = fp.read().decode("utf-8", errors="replace")
        has_tbl_sentinel = "GTA4_REQUIRE_IC_ABI_MATCH" in tail_txt
        details["gta4_lifted_table_has_sentinel"] = has_tbl_sentinel
        if not has_tbl_sentinel:
            errors.append("generated/chunks/gta4_lifted_table.c missing GTA4_REQUIRE_IC_ABI_MATCH sentinel")

    with tempfile.TemporaryDirectory(prefix="gta4_abi_link_") as td:
        td_p = pathlib.Path(td)
        mem_o = td_p / "mem.o"
        disp_8_o = td_p / "disp_8192.o"
        disp_16_o = td_p / "disp_16384.o"
        cons_8_o = td_p / "cons_8192.o"
        cons_16_o = td_p / "cons_16384.o"

        compile_jobs = [
            ("mem", [cc, "-std=c11", "-O2", f"-I{core_dir}", "-c", str(mem_c), "-o", str(mem_o)]),
            ("disp_8192", [cc, "-std=c11", "-O2", "-DGTA4_CPU_IC_SIZE=8192u", f"-I{core_dir}", "-c", str(disp_c), "-o", str(disp_8_o)]),
            ("disp_16384", [cc, "-std=c11", "-O2", "-DGTA4_CPU_IC_SIZE=16384u", f"-I{core_dir}", "-c", str(disp_c), "-o", str(disp_16_o)]),
            ("cons_8192", [cc, "-std=c11", "-O2", "-DGTA4_CPU_IC_SIZE=8192u", f"-I{core_dir}", "-c", str(test_c), "-o", str(cons_8_o)]),
            ("cons_16384", [cc, "-std=c11", "-O2", "-DGTA4_CPU_IC_SIZE=16384u", f"-I{core_dir}", "-c", str(test_c), "-o", str(cons_16_o)]),
        ]
        for label, cmd in compile_jobs:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            if proc.returncode != 0:
                errors.append(f"ABI object compile {label} failed: {proc.stderr.strip()}")
                return {"ok": False, "errors": errors, "details": details}

        # Negative link 1: dispatch=8192 + consumer=16384 -> MUST fail citing gta4_abi_ic_slots_16384
        neg1 = subprocess.run(
            [cc, str(disp_8_o), str(cons_16_o), str(mem_o), "-pthread", "-o", str(td_p / "bad1")],
            capture_output=True,
            text=True,
            timeout=30,
        )
        neg1_out = (neg1.stdout + "\n" + neg1.stderr).strip()
        neg1_caught = (neg1.returncode != 0) and ("gta4_abi_ic_slots_16384" in neg1_out)
        details["host_disp8192_vs_cons16384"] = {
            "rc": neg1.returncode,
            "caught": neg1_caught,
            "expected_missing_symbol": "gta4_abi_ic_slots_16384",
        }
        if not neg1_caught:
            errors.append(f"Host negative link (disp=8192, cons=16384) not caught: rc={neg1.returncode} out={neg1_out[:240]}")

        # Negative link 2: dispatch=16384 + consumer=8192 -> MUST fail citing gta4_abi_ic_slots_8192
        neg2 = subprocess.run(
            [cc, str(disp_16_o), str(cons_8_o), str(mem_o), "-pthread", "-o", str(td_p / "bad2")],
            capture_output=True,
            text=True,
            timeout=30,
        )
        neg2_out = (neg2.stdout + "\n" + neg2.stderr).strip()
        neg2_caught = (neg2.returncode != 0) and ("gta4_abi_ic_slots_8192" in neg2_out)
        details["host_disp16384_vs_cons8192"] = {
            "rc": neg2.returncode,
            "caught": neg2_caught,
            "expected_missing_symbol": "gta4_abi_ic_slots_8192",
        }
        if not neg2_caught:
            errors.append(f"Host negative link (disp=16384, cons=8192) not caught: rc={neg2.returncode} out={neg2_out[:240]}")

        # Negative link 3: Android NDK clang + ld.lld --gc-sections with pure lifted sentinel TU
        ndk_clang = ndk_info.get("tools", {}).get("aarch64-linux-android35-clang", "")
        if ndk_clang:
            lifted_stub_c = td_p / "lifted_table_stub.c"
            lifted_stub_c.write_text(
                '#include "cpu.h"\n'
                '#include "dispatch.h"\n'
                "const gta4_func_entry_t g_gta4_lifted_funcs[1] = { { 0u, NULL } };\n"
                "const uint32_t g_gta4_lifted_count = 0u;\n"
                "void gta4_register_kernel32_shims(void) {}\n"
                "void gta4_register_user32_gdi32_shims(void) {}\n"
                "void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}\n"
                "void gta4_register_crypt32_wintrust_shims(void) {}\n"
                "void gta4_register_ws2_32_shims(void) {}\n"
                "void gta4_register_misc_win32_shims(void) {}\n"
                "void gta4_register_d3d9_shims(void) {}\n"
                "void gta4_register_dinput8_shims(void) {}\n"
                "void gta4_register_dsound_shims(void) {}\n"
                "void gta4_register_media_shims(void) {}\n"
                "void gta4_register_steam_rgsc_shims(void) {}\n"
                "void gta4_register_vcomp_shims(void) {}\n"
                "void gta4_register_native_overrides(void) {}\n"
                "void gta4_register_rage_fixes(void) {}\n",
                encoding="utf-8",
            )
            ndk_disp_o = td_p / "ndk_disp_8192.o"
            ndk_mem_o = td_p / "ndk_mem_8192.o"
            ndk_lifted_16_o = td_p / "ndk_lifted_16384.o"
            ndk_lifted_8_o = td_p / "ndk_lifted_8192.o"
            ndk_common = [
                ndk_clang,
                "-std=c11",
                "-O3",
                "-fPIC",
                "-ffunction-sections",
                "-fdata-sections",
                "-ffixed-x28",
                "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
                f"-I{core_dir}",
            ]
            for cmd in (
                [*ndk_common, "-DGTA4_CPU_IC_SIZE=8192u", "-c", str(disp_c), "-o", str(ndk_disp_o)],
                [*ndk_common, "-DGTA4_CPU_IC_SIZE=8192u", "-c", str(mem_c), "-o", str(ndk_mem_o)],
                [*ndk_common, "-DGTA4_CPU_IC_SIZE=16384u", "-DGTA4_REQUIRE_IC_ABI_SENTINEL=1", "-c", str(lifted_stub_c), "-o", str(ndk_lifted_16_o)],
                [*ndk_common, "-DGTA4_CPU_IC_SIZE=8192u", "-DGTA4_REQUIRE_IC_ABI_SENTINEL=1", "-c", str(lifted_stub_c), "-o", str(ndk_lifted_8_o)],
            ):
                p = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
                if p.returncode != 0:
                    errors.append(f"NDK ABI object compile failed: {p.stderr.strip()}")
                    return {"ok": False, "errors": errors, "details": details}

            ndk_pos = subprocess.run(
                [
                    ndk_clang,
                    "-shared",
                    "-fuse-ld=lld",
                    "-Wl,--gc-sections",
                    str(ndk_disp_o),
                    str(ndk_mem_o),
                    str(ndk_lifted_8_o),
                    "-o",
                    str(td_p / "libabi_ok.so"),
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            ndk_neg = subprocess.run(
                [
                    ndk_clang,
                    "-shared",
                    "-fuse-ld=lld",
                    "-Wl,--gc-sections",
                    str(ndk_disp_o),
                    str(ndk_mem_o),
                    str(ndk_lifted_16_o),
                    "-o",
                    str(td_p / "libabi_bad.so"),
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            ndk_neg_out = (ndk_neg.stdout + "\n" + ndk_neg.stderr).strip()
            ndk_caught = (
                ndk_pos.returncode == 0
                and ndk_neg.returncode != 0
                and "gta4_abi_ic_slots_16384" in ndk_neg_out
            )
            details["ndk_lld_gc_sections_disp8192_vs_lifted16384"] = {
                "positive_rc": ndk_pos.returncode,
                "negative_rc": ndk_neg.returncode,
                "caught": ndk_caught,
                "expected_missing_symbol": "gta4_abi_ic_slots_16384",
            }
            if not ndk_caught:
                errors.append(
                    f"NDK ld.lld --gc-sections ABI check failed: pos_rc={ndk_pos.returncode} "
                    f"neg_rc={ndk_neg.returncode} out={ndk_neg_out[:240]}"
                )

    return {"ok": len(errors) == 0, "details": details, "errors": errors}


def run_audit(repo_root: pathlib.Path) -> Dict[str, Any]:
    static_ic = audit_ic_sources_static(repo_root)
    cmake_res = audit_cmake_pgo_and_x28(repo_root)
    ndk_res = resolve_ndk_env(repo_root)
    ndk_x28_obj = (
        verify_ndk_arm64_x28_object(repo_root, ndk_res)
        if ndk_res.get("ok")
        else {"ok": False, "error": "skipped due to NDK check failure"}
    )
    ic_suite = compile_and_run_ic_ab_suite(repo_root)
    abi_res = run_abi_mismatch_link_tests(repo_root, ndk_res)

    gate_results: Dict[str, bool] = {
        "ic": bool(static_ic.get("ok") and ic_suite.get("ic_ok")),
        "abi": bool(abi_res.get("ok")),
        "undef3": bool(cmake_res.get("undef3_ok")),
        "x28": bool(cmake_res.get("x28_ok") and ndk_x28_obj.get("ok")),
        "ndk": bool(ndk_res.get("ok")),
        "bnch": bool(ic_suite.get("bnch_ok")),
    }

    passing_gates: List[str] = [g for g in REQUIRED_GATES if gate_results.get(g) is True]
    overall_pass = len(passing_gates) == len(REQUIRED_GATES)

    all_errors: List[str] = []
    for err_list in (
        static_ic.get("errors", []),
        ic_suite.get("errors", []),
        ic_suite.get("bnch_errors", []),
        abi_res.get("errors", []),
        cmake_res.get("undef3_errors", []),
        cmake_res.get("x28_errors", []),
        ndk_res.get("errors", []),
    ):
        all_errors.extend(err_list)
    if not ndk_x28_obj.get("ok"):
        all_errors.append(f"ndk_x28_object: {ndk_x28_obj.get('error', ndk_x28_obj.get('illegal_x28_lines'))}")

    return {
        "schema_version": "2.1.0",
        "phase": "E",
        "milestone": "ME.2.1",
        "decision_ref": "D-E1",
        "pass": overall_pass,
        "gates": passing_gates,
        "gate_status": gate_results,
        "ic_static": static_ic,
        "ic_runtime_and_standalone": {
            "ic_ok": ic_suite.get("ic_ok"),
            "standalone_fpcr_safeseh_pass": ic_suite.get("standalone_fpcr_safeseh_pass"),
            "default_slots": ic_suite.get("runs", {}).get("default", {}).get("compile_ic_slots"),
            "ic16384_slots": ic_suite.get("runs", {}).get("ic16384", {}).get("compile_ic_slots"),
            "ic8192_slots": ic_suite.get("runs", {}).get("ic8192", {}).get("compile_ic_slots"),
        },
        "abi_sentinel": abi_res,
        "cmake_pgo_and_x28": {
            **cmake_res,
            "ndk_arm64_dispatch_x28_probe": ndk_x28_obj,
        },
        "ndk_toolchain": ndk_res,
        "benchmark": ic_suite.get("benchmark_comparison", {}),
        "errors": all_errors,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Phase E ME.2.1 (D-E1) PGO/BOLT/IC & ABI Sentinel Auditor")
    parser.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT, help="Repository root path")
    parser.add_argument("--json", type=pathlib.Path, default=None, help="Output JSON evidence path")
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    report = run_audit(repo_root)

    if args.json is not None:
        out_p = args.json if args.json.is_absolute() else (repo_root / args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"[ME.2.1] pass={report['pass']} gates={report['gates']} "
        f"errors={len(report['errors'])}"
    )
    if report["errors"]:
        for err in report["errors"]:
            print(f"  [ERR] {err}", file=sys.stderr)
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
