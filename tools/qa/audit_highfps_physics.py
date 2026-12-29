#!/usr/bin/env python3
"""
tools/qa/audit_highfps_physics.py

Phase E Milestone ME.1.1 (D-E3 / GAP-P1-17) Zero-Fake-PASS Auditor:
  Verifies all 9 required gates for docs/phases/evidence/phaseE/e11.json:
    1. 0ovlp : 0 overlap between g_rage_fixes_phaseE_hook_table[8] and all 120
               AOT _orig functions + all 18 baseline g_rage_fixes_hook_table[18] hooks.
    2. nofab : Zero fabricated VAs — every manifest & C++ Phase E hook VA genuinely
               exists in generated/chunks/gta4_lifted_table.c (47,333 lifted entries),
               GTAIV.exe .text (SHA-256 409B3C97..., prologue & RTTI/xref verified),
               and resolves non-NULL via gta4_dispatch_lookup(va).
    3. h18   : All 18 baseline rage_fixes hooks remain intact (count == 18, exact VAs &
               symbols unchanged for L1 ELF audit), pure C11 header cleanliness on
               runtime/rage_fixes/rage_fixes.h (zero // comments, clang -std=c11 -Werror),
               Android NDK ARM64 (-ffixed-x28 +nosve, check_y700_arm64_isa.sh SVE=MOPS=CSSC=0),
               and gta4_fixes_is_cutscene_active() 60 FPS cutscene cap.
    4. tl05  : TL-05 CTimer::Update (0x01260CC0) sub-ms error diffusion & timestep clamp.
    5. lt3   : 60Hz vs 90Hz physics & QTE drift strictly < 3.0% across all 14 metrics.
    6. hb    : CHeli::ProcessFlyingCarStuff (0x014FB920) & CBoat::ProcessPhysics (0x0172A4B0).
    7. nm    : fragInstNMGta::SwitchToNM (0x01658830) & PreSimUpdate (0x01659110).
    8. dth   : ped_death_anim_fix_tbogt (0x0165B600 & 0x0165BE90).
    9. qte   : Decrypted trilogy script.img .sco QTE predicate + button scaling without
               duplicate hooks on 0x01528490 / 0x01528450.

  Includes built-in fault-injection negative self-tests (9 faults, 1 per gate) + positive
  control to guarantee zero fake PASS.

Pure Python 3 stdlib only (zero third-party pip packages).
"""

from __future__ import annotations

import argparse
import copy
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Set, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import locate_phaseE_vas as locator  # noqa: E402

REQUIRED_GATES: Tuple[str, ...] = (
    "0ovlp",
    "nofab",
    "h18",
    "tl05",
    "lt3",
    "hb",
    "nm",
    "dth",
    "qte",
)

EXPECTED_BASELINE_18: Tuple[Tuple[int, str], ...] = (
    (0x01528490, "override_IS_BUTTON_JUST_PRESSED"),
    (0x01528450, "override_IS_CONTROL_JUST_PRESSED"),
    (0x0167CF20, "override_CBike_ProcessPhysics"),
    (0x015D7660, "override_CCamScripted_Process"),
    (0x015D6560, "override_CCamFinal_ProcessVirtual"),
    (0x015DBF30, "override_CCamFpsWeapon_Process"),
    (0x013B6BC0, "override_CCamAimWeapon_Process"),
    (0x014A65D0, "override_CObject_ProcessControl"),
    (0x014A7000, "override_CObject_ProcessPhysics"),
    (0x015282E0, "override_GET_MOUSE_INPUT"),
    (0x015283D0, "override_GET_POSITION_OF_ANALOGUE_STICKS"),
    (0x01563D20, "override_DRAW_SPRITE"),
    (0x01563D80, "override_DRAW_SPRITE_WITH_UV"),
    (0x00F64B80, "override_CViewportMobilePhone_ResetWindow"),
    (0x00F390A0, "override_CMenuManager_RenderMenuMain"),
    (0x00F3A7D0, "override_CMenuManager_RenderMenuOverlay"),
    (0x00F3EF20, "override_CMenuManager_RenderHelperQueued"),
    (0x00F405E0, "override_CMenuManager_DrawHelperText"),
)


def find_ndk_toolchain_bin() -> Optional[pathlib.Path]:
    candidates: List[pathlib.Path] = []
    for env_key in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT"):
        val = os.environ.get(env_key)
        if val:
            candidates.append(pathlib.Path(val))
    sdk_root = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT")
    if sdk_root:
        candidates.append(pathlib.Path(sdk_root) / "ndk" / "28.2.13676358")
    home = pathlib.Path.home()
    candidates.extend(
        [
            home / "Library/Android/sdk/ndk/28.2.13676358",
            home / "Android/Sdk/ndk/28.2.13676358",
        ]
    )
    for ndk in candidates:
        for host_tag in ("darwin-arm64", "darwin-x86_64", "linux-x86_64"):
            tbin = ndk / "toolchains/llvm/prebuilt" / host_tag / "bin"
            if (tbin / "aarch64-linux-android35-clang++").is_file():
                return tbin
    return None


def parse_hook_table_entries(cpp_txt: str, table_name: str) -> List[Tuple[int, str]]:
    m = re.search(
        rf"\b{re.escape(table_name)}\s*\[[^\]]+\]\s*=\s*\{{(.*?)\}}\s*;",
        cpp_txt,
        re.DOTALL,
    )
    if not m:
        return []
    out: List[Tuple[int, str]] = []
    for em in re.finditer(r"\{\s*0x([0-9A-Fa-f]{8})u?\s*,\s*([A-Za-z0-9_]+)\s*\}", m.group(1)):
        out.append((int(em.group(1), 16), em.group(2)))
    return out


def check_pure_c11_header(repo_root: pathlib.Path) -> Tuple[bool, List[str]]:
    errs: List[str] = []
    hdr_path = repo_root / "runtime/rage_fixes/rage_fixes.h"
    txt = hdr_path.read_text(encoding="utf-8")
    for lineno, line in enumerate(txt.splitlines(), start=1):
        if "//" in line:
            errs.append(f"rage_fixes.h:{lineno} contains forbidden // C++ comment")
    res = subprocess.run(
        [
            "clang",
            "-x",
            "c",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Wno-unused-function",
            "-Werror",
            "-Wpedantic",
            "-fsyntax-only",
            str(hdr_path),
        ],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        errs.append(f"clang -std=c11 rage_fixes.h failed: {res.stderr.strip()}")
    return len(errs) == 0, errs


def evaluate_static_and_manifest_contracts(
    manifest: Dict[str, Any],
    fresh_manifest: Dict[str, Any],
    aot_orig_vas: Set[int],
    lifted_map: Dict[int, str],
    rf_h_txt: str,
    rf_cpp_txt: str,
    unit_metrics: Dict[str, Any],
    unit_stdout: str,
    c11_ok: bool,
    ndk_ok: bool,
) -> Dict[str, bool]:
    """Pure deterministic gate evaluator used for both real audit & fault-injection self-tests."""
    base_entries = parse_hook_table_entries(rf_cpp_txt, "g_rage_fixes_hook_table")
    pe_entries = parse_hook_table_entries(rf_cpp_txt, "g_rage_fixes_phaseE_hook_table")

    manifest_hooks = manifest.get("phaseE_hook_table", {}).get("hooks", [])
    fresh_hooks = fresh_manifest.get("phaseE_hook_table", {}).get("hooks", [])
    manifest_vas = [int(str(h.get("va", "0x0")), 16) for h in manifest_hooks]
    fresh_vas = [int(str(h.get("va", "0x0")), 16) for h in fresh_hooks]
    cpp_pe_vas = [va for va, _sym in pe_entries]
    base_vas_set = {va for va, _sym in base_entries}

    # 1. h18
    h18_ok = (
        c11_ok
        and ndk_ok
        and tuple(base_entries) == EXPECTED_BASELINE_18
        and "gta4_fixes_is_cutscene_active" in rf_h_txt
        and "gta4_fixes_is_cutscene_active" in rf_cpp_txt
        and "[PASS] h18:" in unit_stdout
    )

    # 2. 0ovlp
    ovlp_aot = set(cpp_pe_vas) & aot_orig_vas
    ovlp_base = set(cpp_pe_vas) & base_vas_set
    ovlp_manifest_aot = set(manifest_vas) & aot_orig_vas
    ovlp_manifest_base = set(manifest_vas) & base_vas_set
    zero_ovlp_ok = (
        len(pe_entries) == 8
        and len(set(cpp_pe_vas)) == 8
        and len(manifest_vas) == 8
        and len(set(manifest_vas)) == 8
        and len(ovlp_aot) == 0
        and len(ovlp_base) == 0
        and len(ovlp_manifest_aot) == 0
        and len(ovlp_manifest_base) == 0
        and "[PASS] 0ovlp:" in unit_stdout
    )

    # 3. nofab
    exe_sha_ok = (
        str(manifest.get("binary_identity", {}).get("sha256", "")).lower()
        == locator.EXPECTED_EXE_SHA256
    )
    all_in_lifted = (
        len(cpp_pe_vas) == 8
        and all(va in lifted_map for va in cpp_pe_vas)
        and all(va in lifted_map for va in manifest_vas)
        and manifest_vas == fresh_vas
        and cpp_pe_vas == fresh_vas
        and all(h.get("pe_section") == ".text" for h in manifest_hooks)
    )
    nofab_ok = exe_sha_ok and all_in_lifted and "[PASS] nofab:" in unit_stdout

    # 4. tl05
    tl05_ok = (
        (0x01260CC0, "override_phaseE_CTimer_Update") in pe_entries
        and "0x01B035CC" in rf_cpp_txt
        and "0x01B035BC" in rf_cpp_txt
        and "0x01B035B4" in rf_cpp_txt
        and "[PASS] tl05:" in unit_stdout
    )

    # 5. hb
    hb_ok = (
        (0x014FB920, "override_phaseE_CHeli_ProcessFlyingCarStuff") in pe_entries
        and (0x0172A4B0, "override_phaseE_CBoat_ProcessPhysics") in pe_entries
        and (0x015C54D0, "override_phaseE_CAutomobile_ProcessPhysics") in pe_entries
        and "[PASS] hb:" in unit_stdout
    )

    # 6. nm
    nm_ok = (
        (0x01658830, "override_phaseE_fragInstNMGta_SwitchToNM") in pe_entries
        and (0x01659110, "override_phaseE_fragInstNMGta_PreSimUpdate") in pe_entries
        and "[PASS] nm:" in unit_stdout
    )

    # 7. dth
    dth_ok = (
        (0x0165B600, "override_phaseE_CTaskComplexDie_CreateFirstSubTask") in pe_entries
        and (0x0165BE90, "override_phaseE_CTaskComplexDie_CreateNextSubTask") in pe_entries
        and "ped_death_anim_fix_tbogt" in rf_h_txt
        and "ped_death_anim_fix_tbogt" in rf_cpp_txt
        and "0x01B66FD4" in rf_cpp_txt
        and "[PASS] dth:" in unit_stdout
    )

    # 8. qte
    qte_pred = manifest.get("eflc_qte_sco_predicate", {})
    qte_scripts = qte_pred.get("verified_qte_sco_scripts", [])
    qte_stems_in_cpp = all(
        f'"{s["stem"]}"' in rf_cpp_txt for s in qte_scripts if "stem" in s
    )
    no_dup_btn = (
        0x01528490 not in set(cpp_pe_vas)
        and 0x01528450 not in set(cpp_pe_vas)
        and 0x01528490 in base_vas_set
        and 0x01528450 in base_vas_set
    )
    qte_ok = (
        len(qte_scripts) >= 14
        and qte_stems_in_cpp
        and no_dup_btn
        and "gta4_fixes_is_qte_sco_script" in rf_h_txt
        and "gta4_fixes_is_qte_sco_script" in rf_cpp_txt
        and "[PASS] qte:" in unit_stdout
    )

    # 9. lt3
    drift_keys = (
        "max_60_90_drift_pct",
        "ctimer_ms_drift_pct",
        "cauto_stop_dist_drift_pct",
        "cauto_susp_settle_drift_pct",
        "cauto_lateral_grip_drift_pct",
        "cbike_lateral_grip_drift_pct",
        "cheli_flight_vz_drift_pct",
        "cheli_roll_stab_drift_pct",
        "cboat_speed_drag_drift_pct",
        "cboat_yaw_turn_drift_pct",
        "cboat_wake_timer_drift_pct",
        "nm_ragdoll_launch_drift_pct",
        "nm_joint_damping_drift_pct",
        "qte_duty_window_drift_pct",
        "qte_win_ratio_drift_pct",
    )
    lt3_ok = (
        isinstance(unit_metrics, dict)
        and all(
            isinstance(unit_metrics.get(k), (int, float))
            and 0.0 <= float(unit_metrics[k]) < 3.0
            for k in drift_keys
        )
        and "GTA4_PHASEE_DT_REF_30HZ" in rf_h_txt
        and "[PASS] lt3:" in unit_stdout
    )

    return {
        "0ovlp": zero_ovlp_ok,
        "nofab": nofab_ok,
        "h18": h18_ok,
        "tl05": tl05_ok,
        "lt3": lt3_ok,
        "hb": hb_ok,
        "nm": nm_ok,
        "dth": dth_ok,
        "qte": qte_ok,
    }


def generate_real_47333_lifted_stub_c(
    lifted_map: Dict[int, str], out_c_path: pathlib.Path
) -> None:
    """Generates C definition of g_gta4_lifted_funcs[] with all 47,333 real VAs from gta4_lifted_table.c."""
    special_mocks: Dict[int, str] = {
        0x01528490: "mock_orig_01528490",
        0x01528450: "mock_orig_01528450",
        0x0167CF20: "mock_orig_0167CF20",
        0x015D7660: "mock_orig_baseline_ret0",
        0x015D6560: "mock_orig_baseline_ret0",
        0x015DBF30: "mock_orig_baseline_ret0",
        0x013B6BC0: "mock_orig_baseline_ret0",
        0x014A65D0: "mock_orig_baseline_ret0",
        0x014A7000: "mock_orig_baseline_ret12",
        0x015282E0: "mock_orig_baseline_ret0",
        0x015283D0: "mock_orig_baseline_ret0",
        0x01563D20: "mock_orig_baseline_ret0",
        0x01563D80: "mock_orig_baseline_ret0",
        0x00F64B80: "mock_orig_baseline_ret0",
        0x00F390A0: "mock_orig_baseline_ret0",
        0x00F3A7D0: "mock_orig_baseline_ret0",
        0x00F3EF20: "mock_orig_baseline_ret0",
        0x00F405E0: "mock_orig_baseline_ret0",
        # 8 Phase E hooks
        0x01260CC0: "mock_orig_01260CC0",
        0x015C54D0: "mock_orig_015C54D0",
        0x014FB920: "mock_orig_014FB920",
        0x0172A4B0: "mock_orig_0172A4B0",
        0x01658830: "mock_orig_01658830",
        0x01659110: "mock_orig_01659110",
        0x0165B600: "mock_orig_0165B600",
        0x0165BE90: "mock_orig_0165BE90",
    }

    lines = [
        '#include "runtime/core/dispatch.h"',
        "void mock_generic_lifted_fn(CPU *c);",
    ]
    for fn_name in sorted(set(special_mocks.values())):
        lines.append(f"void {fn_name}(CPU *c);")
    lines.append("const gta4_func_entry_t g_gta4_lifted_funcs[] = {")
    sorted_vas = sorted(lifted_map.keys())
    for va in sorted_vas:
        fn = special_mocks.get(va, "mock_generic_lifted_fn")
        lines.append(f"    {{ 0x{va:08X}u, {fn} }},")
    lines.append("};")
    lines.append(f"const uint32_t g_gta4_lifted_count = {len(sorted_vas)}u;")
    out_c_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def build_and_run_host_unit_test(
    repo_root: pathlib.Path,
    tmp_dir: pathlib.Path,
    lifted_map: Dict[int, str],
    manifest_path: pathlib.Path,
) -> Tuple[bool, Dict[str, Any]]:
    lifted_stub_c = tmp_dir / "real_47333_lifted_table.c"
    generate_real_47333_lifted_stub_c(lifted_map, lifted_stub_c)

    disp_o = tmp_dir / "dispatch.o"
    mem_o = tmp_dir / "mem.o"
    table_o = tmp_dir / "real_47333_lifted_table.o"
    test_bin = tmp_dir / "highfps_physics_test"

    san_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    c_common = [
        "clang",
        "-std=c11",
        "-O1",
        "-g",
        *san_flags,
        f"-I{repo_root}",
        f"-I{repo_root / 'runtime'}",
    ]

    for src, obj in (
        (repo_root / "runtime/core/dispatch.c", disp_o),
        (repo_root / "runtime/core/mem.c", mem_o),
        (lifted_stub_c, table_o),
    ):
        cres = subprocess.run(
            [*c_common, "-c", str(src), "-o", str(obj)],
            capture_output=True,
            text=True,
        )
        if cres.returncode != 0:
            return False, {
                "stage": f"compile {src.name}",
                "stderr": cres.stderr[-2000:],
            }

    cxx_cmd = [
        "clang++",
        "-std=c++20",
        "-O1",
        "-g",
        *san_flags,
        f"-I{repo_root}",
        f"-I{repo_root / 'runtime'}",
        str(repo_root / "tests/highfps_physics_test.cpp"),
        str(repo_root / "runtime/rage_fixes/rage_fixes.cpp"),
        str(disp_o),
        str(mem_o),
        str(table_o),
        "-lpthread",
        "-o",
        str(test_bin),
    ]
    lres = subprocess.run(cxx_cmd, capture_output=True, text=True)
    if lres.returncode != 0:
        return False, {
            "stage": "compile & link highfps_physics_test",
            "stderr": lres.stderr[-2000:],
        }

    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    rres = subprocess.run(
        [str(test_bin), str(manifest_path)],
        cwd=str(repo_root),
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    metrics: Dict[str, Any] = {}
    for ln in rres.stdout.splitlines():
        if ln.startswith("HIGHFPS_METRICS_JSON:"):
            metrics = json.loads(ln[len("HIGHFPS_METRICS_JSON:") :])
            break

    ok = (
        rres.returncode == 0
        and "ALL 9 HIGH-FPS PHYSICS & REAL-VA GATES PASSED" in rres.stdout
        and len(metrics) > 0
    )
    return ok, {
        "ok": ok,
        "returncode": rres.returncode,
        "compiler": "clang++ -std=c++20 -fsanitize=address,undefined",
        "lifted_entries_linked": len(lifted_map),
        "stdout": rres.stdout.strip(),
        "stderr": rres.stderr[-1500:] if rres.returncode != 0 else "",
        "metrics": metrics,
    }


def run_ndk_arm64_compile_and_isa_check(
    repo_root: pathlib.Path, tmp_dir: pathlib.Path
) -> Tuple[bool, Dict[str, Any]]:
    tbin = find_ndk_toolchain_bin()
    if tbin is None:
        return False, {"error": "Android NDK 28.2 toolchain not found"}

    clangxx = str(tbin / "aarch64-linux-android35-clang++")
    llvm_nm = str(tbin / "llvm-nm")
    isa_flags = [
        "-ffixed-x28",
        "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
    ]
    obj_path = tmp_dir / "rage_fixes_arm64.o"
    cres = subprocess.run(
        [
            clangxx,
            "-std=c++20",
            "-O2",
            "-g",
            "-fPIC",
            *isa_flags,
            f"-I{repo_root}",
            f"-I{repo_root / 'runtime'}",
            f"-I{repo_root / 'android/app/src/main/cpp'}",
            "-c",
            str(repo_root / "runtime/rage_fixes/rage_fixes.cpp"),
            "-o",
            str(obj_path),
        ],
        capture_output=True,
        text=True,
    )
    if cres.returncode != 0:
        return False, {
            "stage": "ndk compile rage_fixes.cpp",
            "stderr": cres.stderr[-2000:],
        }

    isa_res = subprocess.run(
        ["/bin/bash", str(repo_root / "tools/qa/check_y700_arm64_isa.sh"), str(obj_path)],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
    )
    isa_ok = isa_res.returncode == 0 and "SVE=0 MOPS=0 CSSC=0" in isa_res.stdout

    nm_res = subprocess.run([llvm_nm, str(obj_path)], capture_output=True, text=True)
    syms = nm_res.stdout
    base18_present = all(sym in syms for _va, sym in EXPECTED_BASELINE_18)
    phaseE8_present = all(
        sym in syms
        for sym in (
            "g_rage_fixes_hook_table",
            "g_rage_fixes_phaseE_hook_table",
            "gta4_fixes_is_cutscene_active",
            "override_phaseE_CTimer_Update",
            "override_phaseE_CAutomobile_ProcessPhysics",
            "override_phaseE_CHeli_ProcessFlyingCarStuff",
            "override_phaseE_CBoat_ProcessPhysics",
            "override_phaseE_fragInstNMGta_SwitchToNM",
            "override_phaseE_fragInstNMGta_PreSimUpdate",
            "override_phaseE_CTaskComplexDie_CreateFirstSubTask",
            "override_phaseE_CTaskComplexDie_CreateNextSubTask",
        )
    )
    ok = isa_ok and base18_present and phaseE8_present
    return ok, {
        "ran": True,
        "ok": ok,
        "compiler": "aarch64-linux-android35-clang++ -ffixed-x28 +nosve",
        "isa_gate_stdout": isa_res.stdout.strip(),
        "baseline_18_symbols_in_elf": base18_present,
        "phaseE_8_symbols_in_elf": phaseE8_present,
    }


def run_builtin_fault_injection_selftests(
    manifest: Dict[str, Any],
    fresh_manifest: Dict[str, Any],
    aot_orig_vas: Set[int],
    lifted_map: Dict[int, str],
    rf_h_txt: str,
    rf_cpp_txt: str,
    unit_metrics: Dict[str, Any],
    unit_stdout: str,
) -> Tuple[bool, List[Dict[str, Any]]]:
    results: List[Dict[str, Any]] = []

    # Positive control first
    pos = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, rf_cpp_txt, unit_metrics, unit_stdout, True, True,
    )
    pos_ok = all(pos.values())
    results.append({"kind": "positive_control", "gate": "ALL", "ok": pos_ok})

    # 1. 0ovlp fault: collide hook[0] with AOT _orig VA 0x00D9BA60
    bad_cpp_ovlp = rf_cpp_txt.replace(
        "{ 0x01260CC0u, override_phaseE_CTimer_Update }",
        "{ 0x00D9BA60u, override_phaseE_CTimer_Update }",
    )
    r1 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_ovlp, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "0ovlp", "fault": "collide_with_aot_120_orig", "caught": not r1["0ovlp"]})

    # 2. nofab fault: fabricate non-existent VA 0x017FFFF0 in manifest
    bad_manifest_fab = copy.deepcopy(manifest)
    bad_manifest_fab["phaseE_hook_table"]["hooks"][0]["va"] = "0x017FFFF0"
    r2 = evaluate_static_and_manifest_contracts(
        bad_manifest_fab, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, rf_cpp_txt, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "nofab", "fault": "fabricated_unmapped_va", "caught": not r2["nofab"]})

    # 3. h18 fault: drop 18th baseline hook from g_rage_fixes_hook_table
    bad_cpp_h18 = rf_cpp_txt.replace("{ 0x00F405E0u, override_CMenuManager_DrawHelperText },", "")
    r3 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_h18, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "h18", "fault": "mutated_baseline_18_hook_count", "caught": not r3["h18"]})

    # 4. tl05 fault: remove CTimer::Update hook entry
    bad_cpp_tl05 = rf_cpp_txt.replace("override_phaseE_CTimer_Update", "override_phaseE_DISABLED")
    r4 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_tl05, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "tl05", "fault": "missing_ctimer_update_hook", "caught": not r4["tl05"]})

    # 5. lt3 fault: 60Hz vs 90Hz drift >= 3.0% (3.125%)
    bad_metrics_lt3 = dict(unit_metrics)
    bad_metrics_lt3["cheli_flight_vz_drift_pct"] = 3.125
    bad_metrics_lt3["max_60_90_drift_pct"] = 3.125
    r5 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, rf_cpp_txt, bad_metrics_lt3, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "lt3", "fault": "drift_3_125_pct_exceeds_3_0_limit", "caught": not r5["lt3"]})

    # 6. hb fault: missing CBoat::ProcessPhysics hook
    bad_cpp_hb = rf_cpp_txt.replace("override_phaseE_CBoat_ProcessPhysics", "override_phaseE_NO_BOAT")
    r6 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_hb, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "hb", "fault": "missing_cboat_physics_hook", "caught": not r6["hb"]})

    # 7. nm fault: missing fragInstNMGta::SwitchToNM hook
    bad_cpp_nm = rf_cpp_txt.replace("override_phaseE_fragInstNMGta_SwitchToNM", "override_phaseE_NO_NM")
    r7 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_nm, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "nm", "fault": "missing_fraginstnmgta_hook", "caught": not r7["nm"]})

    # 8. dth fault: missing CTaskComplexDie::CreateNextSubTask hook
    bad_cpp_dth = rf_cpp_txt.replace("override_phaseE_CTaskComplexDie_CreateNextSubTask", "override_phaseE_NO_DIE")
    r8 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_dth, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "dth", "fault": "missing_tbogt_death_anim_hook", "caught": not r8["dth"]})

    # 9. qte fault: duplicate button hook 0x01528490 in Phase E hook table
    bad_cpp_qte = rf_cpp_txt.replace(
        "{ 0x0165BE90u, override_phaseE_CTaskComplexDie_CreateNextSubTask }",
        "{ 0x01528490u, override_phaseE_CTaskComplexDie_CreateNextSubTask }",
    )
    r9 = evaluate_static_and_manifest_contracts(
        manifest, fresh_manifest, aot_orig_vas, lifted_map,
        rf_h_txt, bad_cpp_qte, unit_metrics, unit_stdout, True, True,
    )
    results.append({"kind": "fault", "gate": "qte", "fault": "duplicate_button_hook_0x01528490", "caught": not r9["qte"]})

    all_ok = pos_ok and all(item.get("caught", False) for item in results if item["kind"] == "fault")
    return all_ok, results


def run_audit(
    repo_root: pathlib.Path,
    game_dir: pathlib.Path,
    manifest_path: pathlib.Path,
) -> Dict[str, Any]:
    errors: List[str] = []

    if not manifest_path.is_file():
        errors.append(f"missing manifest: {manifest_path}")
        return {
            "schema_version": "2.1.0",
            "milestone": "ME.1.1",
            "decision": "D-E3",
            "pass": False,
            "gates": [],
            "errors": errors,
        }

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    fresh_manifest = locator.build_phaseE_manifest(repo_root, game_dir)
    aot_orig_vas, lifted_map, _sorted = locator.parse_lifted_table(
        repo_root / "generated/chunks/gta4_lifted_table.c"
    )
    rf_h_txt = (repo_root / "runtime/rage_fixes/rage_fixes.h").read_text(encoding="utf-8")
    rf_cpp_txt = (repo_root / "runtime/rage_fixes/rage_fixes.cpp").read_text(encoding="utf-8")

    c11_ok, c11_errs = check_pure_c11_header(repo_root)
    if not c11_ok:
        errors.extend(c11_errs)

    with tempfile.TemporaryDirectory(prefix="gta4_e11_audit_") as tmp_raw:
        tmp_dir = pathlib.Path(tmp_raw)
        unit_ok, unit_info = build_and_run_host_unit_test(
            repo_root, tmp_dir, lifted_map, manifest_path
        )
        if not unit_ok:
            errors.append(f"highfps_physics_test failed: {unit_info}")

        ndk_ok, ndk_info = run_ndk_arm64_compile_and_isa_check(repo_root, tmp_dir)
        if not ndk_ok:
            errors.append(f"NDK ARM64 ISA/symbol check failed: {ndk_info}")

    unit_metrics = unit_info.get("metrics", {}) if unit_ok else {}
    unit_stdout = unit_info.get("stdout", "") if unit_ok else ""

    gate_bools = evaluate_static_and_manifest_contracts(
        manifest=manifest,
        fresh_manifest=fresh_manifest,
        aot_orig_vas=aot_orig_vas,
        lifted_map=lifted_map,
        rf_h_txt=rf_h_txt,
        rf_cpp_txt=rf_cpp_txt,
        unit_metrics=unit_metrics,
        unit_stdout=unit_stdout,
        c11_ok=c11_ok,
        ndk_ok=ndk_ok,
    )

    selftest_ok = False
    selftest_items: List[Dict[str, Any]] = []
    if unit_ok and c11_ok and ndk_ok:
        selftest_ok, selftest_items = run_builtin_fault_injection_selftests(
            manifest, fresh_manifest, aot_orig_vas, lifted_map,
            rf_h_txt, rf_cpp_txt, unit_metrics, unit_stdout,
        )
        if not selftest_ok:
            errors.append(f"built-in fault-injection self-test failed: {selftest_items}")

    passed_gates: List[str] = []
    for g in REQUIRED_GATES:
        if gate_bools.get(g) is True and unit_ok and selftest_ok:
            passed_gates.append(g)
        else:
            errors.append(f"gate failed: {g}")

    overall_pass = (len(passed_gates) == len(REQUIRED_GATES)) and (len(errors) == 0)
    return {
        "schema_version": "2.1.0",
        "phase": "E",
        "milestone": "ME.1.1",
        "decision": "D-E3",
        "closes_gap": "GAP-P1-17",
        "pass": overall_pass,
        "gates": passed_gates,
        "required_gates_count": len(REQUIRED_GATES),
        "passed_gates_count": len(passed_gates),
        "dt_ref_sec": 1.0 / 30.0,
        "manifest_path": str(manifest_path.relative_to(repo_root))
        if manifest_path.is_relative_to(repo_root)
        else str(manifest_path),
        "baseline_hook_count": 18,
        "phaseE_hook_count": len(manifest.get("phaseE_hook_table", {}).get("hooks", [])),
        "aot_orig_overlap_count": manifest.get("overlap_audit", {}).get("aot_120_orig_overlap_count", -1),
        "baseline_hook_overlap_count": manifest.get("overlap_audit", {}).get("baseline_18_hooks_overlap_count", -1),
        "max_60_90_drift_pct": unit_metrics.get("max_60_90_drift_pct"),
        "c11_header_clean": c11_ok,
        "ndk_arm64_compile_isa": ndk_info,
        "host_unit_test": unit_info,
        "builtin_fault_injection_selftests_ok": selftest_ok,
        "builtin_fault_injection_selftests": selftest_items,
        "gate_results": gate_bools,
        "errors": errors,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Phase E ME.1.1 (D-E3) High-FPS Physics & Real-VA Zero-Fake-PASS Auditor"
    )
    parser.add_argument(
        "--json",
        dest="json_out",
        default=None,
        help="Path to write JSON evidence report (e.g. docs/phases/evidence/phaseE/e11.json)",
    )
    parser.add_argument(
        "--manifest",
        dest="manifest_path",
        default="docs/phases/phaseE_va_manifest.json",
        help="Path to phaseE_va_manifest.json",
    )
    parser.add_argument(
        "--repo-root",
        dest="repo_root",
        default=str(REPO_ROOT_DEFAULT),
        help="Path to gta4-recomp repository root",
    )
    parser.add_argument(
        "--game-dir",
        dest="game_dir",
        default=None,
        help="Path to Grand Theft Auto IV-TCE directory",
    )
    args = parser.parse_args(argv)

    repo_root = pathlib.Path(args.repo_root).resolve()
    game_dir = locator.resolve_game_dir(repo_root, args.game_dir)
    manifest_path = pathlib.Path(args.manifest_path)
    if not manifest_path.is_absolute():
        manifest_path = repo_root / manifest_path

    report = run_audit(repo_root, game_dir, manifest_path)
    formatted = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
    if args.json_out:
        out_path = pathlib.Path(args.json_out)
        if not out_path.is_absolute():
            out_path = repo_root / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(formatted, encoding="utf-8")

    print(
        f"[ME.1.1] pass={report['pass']} gates={report['passed_gates_count']}/{report['required_gates_count']} "
        f"max_60_90_drift={report.get('max_60_90_drift_pct')}% ({', '.join(report['gates'])})"
    )
    if report["errors"]:
        for err in report["errors"]:
            print(f"  [ERROR] {err}", file=sys.stderr)
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
