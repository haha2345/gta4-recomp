#!/usr/bin/env python3
"""
tools/qa/audit_shadow_striping.py

Phase C (MC.3.1 / D-C4, D-C6, D-C7) Shadow Quality, R32F Vogel Striping Fix,
SGSRv2 mv_uv_max Bounds, and 2,354 BYOG SPIR-V Structural Verifier Runner.

Capabilities:
  1. Audits all 5 ShadowQuality call sites + README.md documentation contract,
     and verifies pure C11 (-std=c11 -Wall -Wextra -Werror -pedantic) header
     compatibility of runtime/rage_fixes/rage_fixes.h and
     runtime/d3d9_bridge/vulkan_shader_spv.h.
  2. Compiles and runs tests/vulkan_spv_and_vvl_test.cpp with clang++ -std=c++20
     against the real BYOG game directory ($GTA4_GAME_DIR), writing --spv-json
     (docs/phases/evidence/phaseC/c31.json).
  3. Provides a deterministic high-frequency vertical shadow-striping energy
     estimator for 8-bit PNG/raw luminance patches (reusable by MC.5.3 A/B).
  4. --self-test executes positive + negative fault-injection controls proving
     fail-closed detection of missing call sites, C++ syntax in rage_fixes.h,
     SPIR-V OOB/regression JSON tampering, and synthetic vertical shadow striping.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Sequence, Tuple


SHADOW_SITES: Tuple[Tuple[str, int], ...] = (
    ("runtime/rage_fixes/rage_fixes.cpp", 2),
    ("android/app/src/main/cpp/jni_bridge.cpp", 2),
    ("runtime/native_overrides/rage_hotspots_neon.cpp", 1),
)

LEGACY_BROKEN_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"\(hrs_env\[0\]\s*==\s*'1'\)\s*\?\s*3u\s*:\s*2u"),
    re.compile(r"\(hrs_env\[0\]\s*==\s*'1'\)\s*\?\s*2u\s*:\s*1u"),
    re.compile(r"\(tier\s*==\s*1\s*\|\|\s*force_hi\)\s*\?\s*1024u\s*:\s*512u"),
)


def compute_vertical_striping_ratio(rows: Sequence[Sequence[float]]) -> float:
    """
    Compute horizontal high-frequency vertical-striping energy ratio on a 2D
    luminance patch. Vertical stripes oscillate rapidly along X (columns) while
    remaining coherent along Y (rows).
    """
    if not rows or len(rows) < 4 or len(rows[0]) < 8:
        raise ValueError("luminance patch must be at least 4x8")
    h = len(rows)
    w = len(rows[0])
    # Average vertically across short column segments to isolate vertical bands
    col_profile = [0.0] * w
    for x in range(w):
        s = 0.0
        for y in range(h):
            s += float(rows[y][x])
        col_profile[x] = s / float(h)

    # Second-difference horizontal high-pass energy vs first-difference smooth gradient energy
    hp_energy = 0.0
    total_var = 0.0
    mean_v = sum(col_profile) / float(w)
    for x in range(w):
        dv = col_profile[x] - mean_v
        total_var += dv * dv
    for x in range(1, w - 1):
        lap = col_profile[x - 1] - 2.0 * col_profile[x] + col_profile[x + 1]
        hp_energy += (0.25 * lap) * (0.25 * lap)

    denom = max(total_var, 1e-6)
    return hp_energy / denom


def audit_shadow_sources(repo_root: pathlib.Path) -> Dict[str, Any]:
    errors: List[str] = []
    hdr_path = repo_root / "runtime/rage_fixes/rage_fixes.h"
    spv_hdr_path = repo_root / "runtime/d3d9_bridge/vulkan_shader_spv.h"
    spv_cpp_path = repo_root / "runtime/d3d9_bridge/vulkan_shader_spv.cpp"
    readme_path = repo_root / "README.md"

    for req in (hdr_path, spv_hdr_path, spv_cpp_path, readme_path):
        if not req.is_file():
            errors.append(f"missing required file: {req}")
    if errors:
        return {"ok": False, "errors": errors, "site_counts": {}}

    hdr_txt = hdr_path.read_text(encoding="utf-8")
    if "gta4_resolve_shadow_quality" not in hdr_txt:
        errors.append("rage_fixes.h missing gta4_resolve_shadow_quality")
    # Forbid C++ single-line comments or C++-only keywords in pure-C11 rage_fixes.h
    for lineno, line in enumerate(hdr_txt.splitlines(), 1):
        if "//" in line:
            errors.append(f"rage_fixes.h:{lineno} contains C++ '//' comment")
        if re.search(r"\b(nullptr|constexpr|namespace|class|template|static_cast|reinterpret_cast)\b", line):
            errors.append(f"rage_fixes.h:{lineno} contains C++-only keyword")

    site_counts: Dict[str, int] = {}
    total_calls = 0
    for rel_p, expected_cnt in SHADOW_SITES:
        fp = repo_root / rel_p
        if not fp.is_file():
            errors.append(f"missing shadow call-site file: {rel_p}")
            continue
        txt = fp.read_text(encoding="utf-8")
        cnt = len(re.findall(r"\bgta4_resolve_shadow_quality\s*\(", txt))
        site_counts[rel_p] = cnt
        total_calls += cnt
        if cnt != expected_cnt:
            errors.append(f"{rel_p}: expected {expected_cnt} gta4_resolve_shadow_quality calls, found {cnt}")
        for pat in LEGACY_BROKEN_PATTERNS:
            if pat.search(txt):
                errors.append(f"{rel_p}: legacy non-monotonic GTA4_HIGH_RES_SHADOWS ternary still present")

    if total_calls != 5:
        errors.append(f"expected 5 total shadow quality call sites, found {total_calls}")

    readme_txt = readme_path.read_text(encoding="utf-8")
    if "GTA4_HIGH_RES_SHADOWS=0" not in readme_txt or "{1,1,1}" not in readme_txt or "{2,3,3}" not in readme_txt:
        errors.append("README.md missing unified {1,2,3} / {1,1,1} / {2,3,3} shadow quality contract")

    spv_cpp_txt = spv_cpp_path.read_text(encoding="utf-8")
    if "m.add_ubo(0u, 1u, 3u)" in spv_cpp_txt:
        errors.append("vulkan_shader_spv.cpp still contains OOB add_ubo(0u, 1u, 3u)")
    if "m.add_ubo(0u, 1u, 4u)" not in spv_cpp_txt or "mv_uv_max" not in spv_cpp_txt:
        errors.append("vulkan_shader_spv.cpp missing add_ubo(0u, 1u, 4u) or independent mv_uv_max")
    if "0.5f + 0.5f * (rk / rad)" not in spv_cpp_txt:
        errors.append("vulkan_shader_spv.cpp emit_vogel_cov missing radial bias*(0.5+0.5*rk/rad)")

    return {
        "ok": len(errors) == 0,
        "errors": errors,
        "site_counts": site_counts,
        "total_calls": total_calls,
    }


def verify_c11_headers(repo_root: pathlib.Path) -> Tuple[bool, str]:
    clang = shutil.which("clang")
    if not clang:
        return False, "clang not found in PATH"

    c_src = (
        "#include <stdint.h>\n"
        '#include "rage_fixes/rage_fixes.h"\n'
        '#include "d3d9_bridge/vulkan_shader_spv.h"\n'
        "int main(void) {\n"
        "    uint32_t sq0 = gta4_resolve_shadow_quality(0, \"0\");\n"
        "    uint32_t sq2 = gta4_resolve_shadow_quality(2, NULL);\n"
        "    float b = gta4_vk_resolve_r32f_shadow_bias(5.0f, NULL);\n"
        "    uint32_t q = gta4_vk_quantize_r32f_shadow_bias(b);\n"
        "    return (sq0 == 1u && sq2 == 3u && b < 0.0f && q != 0u && GTA4_VK_TRANSLATOR_ABI == 8u) ? 0 : 1;\n"
        "}\n"
    )
    with tempfile.TemporaryDirectory(prefix="gta4_c11_hdr_") as td:
        c_file = pathlib.Path(td) / "c11_check.c"
        bin_file = pathlib.Path(td) / "c11_check"
        c_file.write_text(c_src, encoding="utf-8")
        cmd = [
            clang,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{repo_root / 'runtime'}",
            str(c_file),
            "-o",
            str(bin_file),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            return False, f"C11 compile failed: {comp.stderr.strip()}"
        run = subprocess.run([str(bin_file)], capture_output=True, text=True)
        if run.returncode != 0:
            return False, f"C11 probe binary exited {run.returncode}"
    return True, "pure C11 strict compile + probe execution passed"


def validate_spv_report(spv_data: Dict[str, Any]) -> Tuple[bool, List[str]]:
    errs: List[str] = []
    expected = {
        "rgxa_unique_compiled": 2354,
        "builtin_helpers_compiled": 13,
        "spv_structural_errors": 0,
        "oob_ubo_negative_caught": True,
        "shadow_quality_5sites_monotonic": True,
        "r32f_bias_non_cancelling": True,
        "r32f_bias_polarity_verified": True,
        "mv_uv_max_unclipped": True,
        "translator_abi": 8,
        "pass": True,
    }
    for k, v in expected.items():
        actual = spv_data.get(k)
        if actual != v:
            errs.append(f"c31.{k}: expected {v!r}, got {actual!r}")
    return len(errs) == 0, errs


def run_spv_suite(
    repo_root: pathlib.Path,
    game_dir: pathlib.Path,
    spv_json_out: pathlib.Path,
) -> Tuple[bool, Dict[str, Any], str]:
    clangxx = shutil.which("clang++")
    if not clangxx:
        return False, {}, "clang++ not found in PATH"

    test_cpp = repo_root / "tests/vulkan_spv_and_vvl_test.cpp"
    sm3_cpp = repo_root / "runtime/d3d9_bridge/sm3_ir.cpp"
    spv_cpp = repo_root / "runtime/d3d9_bridge/vulkan_shader_spv.cpp"
    for src in (test_cpp, sm3_cpp, spv_cpp):
        if not src.is_file():
            return False, {}, f"missing C++ source: {src}"

    spv_json_out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="gta4_spv_suite_") as td:
        bin_path = pathlib.Path(td) / "vulkan_spv_and_vvl_test"
        comp_cmd = [
            clangxx,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{repo_root / 'runtime'}",
            f"-I{repo_root / 'runtime/d3d9_bridge'}",
            f"-I{repo_root / 'runtime/rage_fixes'}",
            str(test_cpp),
            str(sm3_cpp),
            str(spv_cpp),
            "-o",
            str(bin_path),
        ]
        comp = subprocess.run(comp_cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            return False, {}, f"C++20 build failed:\n{comp.stderr}"

        run_cmd = [
            str(bin_path),
            "--game-dir",
            str(game_dir),
            "--json",
            str(spv_json_out),
        ]
        run = subprocess.run(run_cmd, capture_output=True, text=True)
        if not spv_json_out.is_file():
            return False, {}, f"SPV suite did not emit {spv_json_out}: {run.stderr}"
        spv_data = json.loads(spv_json_out.read_text(encoding="utf-8"))
        valid, errs = validate_spv_report(spv_data)
        if run.returncode != 0 or not valid:
            return False, spv_data, f"SPV suite failed (rc={run.returncode}): {errs} {run.stderr.strip()}"
        return True, spv_data, run.stdout.strip()


def run_self_tests(repo_root: pathlib.Path, base_spv_report: Dict[str, Any] | None) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    def add_case(cid: str, ok: bool, detail: str) -> None:
        cases.append({"id": cid, "passed": ok, "detail": detail})

    # 1. Negative fault injection: dropping a shadow call site must fail audit_shadow_sources
    with tempfile.TemporaryDirectory(prefix="gta4_sq_fi_") as td:
        fake_root = pathlib.Path(td)
        for rel in (
            "runtime/rage_fixes/rage_fixes.h",
            "runtime/rage_fixes/rage_fixes.cpp",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "runtime/native_overrides/rage_hotspots_neon.cpp",
            "runtime/d3d9_bridge/vulkan_shader_spv.h",
            "runtime/d3d9_bridge/vulkan_shader_spv.cpp",
            "README.md",
        ):
            dst = fake_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(repo_root / rel, dst)

        # Positive control on clean copy
        pos_res = audit_shadow_sources(fake_root)
        add_case("pos_clean_5sites", bool(pos_res["ok"]), "clean 5-site copy passes static audit")

        # Mutate 1 call site in rage_hotspots_neon.cpp
        neon_p = fake_root / "runtime/native_overrides/rage_hotspots_neon.cpp"
        neon_p.write_text(
            neon_p.read_text(encoding="utf-8").replace("gta4_resolve_shadow_quality", "/*dropped*/(uint32_t)", 1),
            encoding="utf-8",
        )
        neg_site = audit_shadow_sources(fake_root)
        add_case("neg_missing_5th_site_caught", not neg_site["ok"], f"errors={neg_site['errors'][:1]}")

        # Restore neon, inject C++ syntax into rage_fixes.h
        shutil.copy2(repo_root / "runtime/native_overrides/rage_hotspots_neon.cpp", neon_p)
        hdr_p = fake_root / "runtime/rage_fixes/rage_fixes.h"
        hdr_p.write_text(hdr_p.read_text(encoding="utf-8") + "\n// forbidden cpp comment\n", encoding="utf-8")
        neg_cpp_hdr = audit_shadow_sources(fake_root)
        c11_ok, _ = verify_c11_headers(fake_root)
        add_case("neg_cpp_in_rage_fixes_h_caught", (not neg_cpp_hdr["ok"]), f"errors={neg_cpp_hdr['errors'][:1]}")

        # Restore rage_fixes.h, inject OOB add_ubo(0u, 1u, 3u) into vulkan_shader_spv.cpp
        shutil.copy2(repo_root / "runtime/rage_fixes/rage_fixes.h", hdr_p)
        spv_p = fake_root / "runtime/d3d9_bridge/vulkan_shader_spv.cpp"
        spv_p.write_text(
            spv_p.read_text(encoding="utf-8").replace("m.add_ubo(0u, 1u, 4u)", "m.add_ubo(0u, 1u, 3u)"),
            encoding="utf-8",
        )
        neg_ubo = audit_shadow_sources(fake_root)
        add_case("neg_sgsr2_ubo3_regression_caught", not neg_ubo["ok"], f"errors={neg_ubo['errors'][:1]}")

    # 2. Validate SPV JSON gate rejects every single required assertion mutation
    template = dict(base_spv_report) if base_spv_report else {
        "rgxa_unique_compiled": 2354,
        "builtin_helpers_compiled": 13,
        "spv_structural_errors": 0,
        "oob_ubo_negative_caught": True,
        "shadow_quality_5sites_monotonic": True,
        "r32f_bias_non_cancelling": True,
        "r32f_bias_polarity_verified": True,
        "mv_uv_max_unclipped": True,
        "translator_abi": 8,
        "pass": True,
    }
    for field, bad_val in (
        ("rgxa_unique_compiled", 2353),
        ("spv_structural_errors", 1),
        ("oob_ubo_negative_caught", False),
        ("shadow_quality_5sites_monotonic", False),
        ("r32f_bias_non_cancelling", False),
        ("r32f_bias_polarity_verified", False),
        ("mv_uv_max_unclipped", False),
        ("translator_abi", 7),
    ):
        tampered = dict(template)
        tampered[field] = bad_val
        ok_t, errs_t = validate_spv_report(tampered)
        add_case(f"neg_c31_{field}_caught", not ok_t, f"errs={errs_t}")

    # 3. Synthetic vertical facial shadow-striping detector positive vs negative control
    smooth_face = [[120.0 + 0.8 * x + 0.3 * y for x in range(64)] for y in range(32)]
    striped_face = [
        [120.0 + 0.8 * x + 0.3 * y + (14.0 if (x % 2 == 0) else -14.0) for x in range(64)]
        for y in range(32)
    ]
    r_smooth = compute_vertical_striping_ratio(smooth_face)
    r_striped = compute_vertical_striping_ratio(striped_face)
    striping_ok = (r_smooth < 0.01) and (r_striped > 0.35) and (r_striped > r_smooth * 50.0)
    add_case(
        "striping_energy_estimator_ab",
        striping_ok,
        f"smooth_ratio={r_smooth:.6f} striped_ratio={r_striped:.6f}",
    )

    all_passed = all(bool(c["passed"]) for c in cases)
    return all_passed, cases


def atomic_write_json(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main() -> int:
    default_repo = pathlib.Path(__file__).resolve().parents[2]
    default_game = os.environ.get("GTA4_GAME_DIR", "")
    default_game_path = pathlib.Path(default_game) if default_game else (default_repo.parent / "Grand Theft Auto IV-TCE")

    ap = argparse.ArgumentParser(description="Audit Phase C MC.3.1 shadow quality, R32F striping fix, and 2,354 SPIR-V suite")
    ap.add_argument("--repo-root", type=pathlib.Path, default=default_repo)
    ap.add_argument("--game-dir", type=pathlib.Path, default=default_game_path)
    ap.add_argument("--run-spv-suite", action="store_true", help="Compile & run tests/vulkan_spv_and_vvl_test.cpp")
    ap.add_argument("--self-test", action="store_true", help="Run positive & negative fault-injection self-tests")
    ap.add_argument("--spv-json", type=pathlib.Path, default=None, help="Output path for SPV C++20 suite JSON (c31.json)")
    ap.add_argument("--json", type=pathlib.Path, default=None, help="Output path for audit summary JSON (c31s.json)")
    args = ap.parse_args()

    repo_root = args.repo_root.resolve()
    game_dir = args.game_dir.resolve()

    src_audit = audit_shadow_sources(repo_root)
    c11_ok, c11_detail = verify_c11_headers(repo_root)

    spv_ok = True
    spv_data: Dict[str, Any] = {}
    spv_detail = "skipped"
    if args.run_spv_suite:
        spv_out = args.spv_json if args.spv_json else (repo_root / "docs/phases/evidence/phaseC/c31.json")
        if not spv_out.is_absolute():
            spv_out = repo_root / spv_out
        spv_ok, spv_data, spv_detail = run_spv_suite(repo_root, game_dir, spv_out)

    self_test_ok = True
    self_test_cases: List[Dict[str, Any]] = []
    if args.self_test:
        self_test_ok, self_test_cases = run_self_tests(repo_root, spv_data if spv_data else None)

    passed = bool(src_audit["ok"] and c11_ok and spv_ok and self_test_ok)
    summary: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MC.3.1",
        "source_audit_ok": bool(src_audit["ok"]),
        "source_audit_errors": src_audit["errors"],
        "shadow_site_counts": src_audit.get("site_counts", {}),
        "shadow_sites_total": src_audit.get("total_calls", 0),
        "c11_header_compat_ok": c11_ok,
        "c11_header_detail": c11_detail,
        "spv_suite_executed": bool(args.run_spv_suite),
        "spv_suite_ok": spv_ok,
        "spv_suite_detail": spv_detail,
        "rgxa_unique_compiled": spv_data.get("rgxa_unique_compiled", 0),
        "spv_structural_errors": spv_data.get("spv_structural_errors", -1),
        "oob_ubo_negative_caught": bool(spv_data.get("oob_ubo_negative_caught", False)),
        "shadow_quality_5sites_monotonic": bool(spv_data.get("shadow_quality_5sites_monotonic", False) and src_audit["ok"]),
        "r32f_bias_non_cancelling": bool(spv_data.get("r32f_bias_non_cancelling", False)),
        "r32f_bias_polarity_verified": bool(spv_data.get("r32f_bias_polarity_verified", False)),
        "mv_uv_max_unclipped": bool(spv_data.get("mv_uv_max_unclipped", False)),
        "self_test_executed": bool(args.self_test),
        "self_test_ok": self_test_ok,
        "self_test_case_count": len(self_test_cases),
        "self_test_cases": self_test_cases,
        "pass": passed,
    }

    if args.json:
        out_p = args.json if args.json.is_absolute() else (repo_root / args.json)
        atomic_write_json(out_p, summary)

    print(
        f"[audit_shadow_striping] src_ok={src_audit['ok']} c11_ok={c11_ok} "
        f"spv_ok={spv_ok} self_test_ok={self_test_ok} "
        f"cases={len(self_test_cases)} -> {'PASS' if passed else 'FAIL'}"
    )
    if not passed:
        print(json.dumps(summary, ensure_ascii=False, indent=2), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
