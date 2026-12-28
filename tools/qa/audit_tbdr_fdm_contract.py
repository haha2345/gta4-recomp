#!/usr/bin/env python3
"""
Phase C (MC.2.1 / D-C2, D-C3) TBDR Heap[2] Bucketing, VK_QCOM_tile_shading +
VK_QCOM_tile_properties Dependency, and In-Flight-Safe Read-Only FDM Pool Auditor.

Verifies:
1. hybrid_2slot_bucket_ok:
   - Empirical Spike 2 Heap[2] (14,929,920 B) budget math: 1520x952 packs 2 A2R10G10B10
     slots (0x3, 11,796,480 B), 2128x1332 packs 1 slot (0x1, 11,870,208 B), 3040x1904
     falls back cleanly to Type[9] (0 slots), and 11.25+11.32 MiB > 14.24 MiB forbids
     3-frame deferred release of Heap[2] tile_mem.
   - select_tile_pool_bucket() in vulkan_adreno_ops.cpp implements {1520x952, 2128x1332,
     2280x1428 (Tier 1), 3040x1904} with ZERO upsize hysteresis (VUID-06070/06077 safe)
     and downsize hysteresis ONLY, cross-bucket reallocation waits on prior submitted
     frame fences (wait_fence_bounded, ZERO QueueWaitIdle) before freeing Heap[2] tile_mem,
     while Type[9] fallback slots use 3-frame retire_view/retire_image/retire_raw_mem.
   - All 6 [VK_TILE_DEMOTE] sites and CreateImage failures increment atomic counters
     reported in [VK_AUDIT_SUMMARY].
2. tile_properties_dep_ok:
   - VK_QCOM_tile_shading and VK_QCOM_tile_properties are defined in vulkan_adreno_backend.h.
   - vulkan_adreno_core.cpp gates VK_QCOM_tile_shading on VK_QCOM_tile_properties
     (tileProperties == VK_TRUE, VUID-01387), enables both extensions together, whitelists
     only basic supported bits, and zeroes Apron/AnisotropicApron/ImageProcessing/
     AtomicOps/DispatchTile.
3. fdm_inflight_safe_pool:
   - Single global g_fdm_img / g_fdm_view / g_fdm_mem / g_fdm_layout are 100% eliminated.
   - Read-only per-DRS-bucket FdmPoolSlot preserves >=95x60 density map dimensions for
     3040x1904 (VUID-06154/06155), aligns r<=0.55 1x1 center to (active_w/2, active_h/2),
     carries per-slot VkImageLayout* on PendingImgUpload (VUID-06157 / WRITE-AFTER-READ
     safe), retires evicted slots via 3-frame retire_view/retire_image/retire_raw_mem,
     lifts g_guest_w==g_alloc_w and !has_hdr_rt blockers on unfused 3D passes, and
     excludes SHADOW_CASCADE/REFLECTION/HUD/DEFERRED_LIGHTING/UI/cross-size fused passes.
4. fdm_pso_bit3_invariant_ok:
   - Every PSO flags construction site in vulkan_adreno_ops.cpp sets bit 3 strictly to
     (g_rp_has_fdm ? 8u : 0u), matching VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT
     in vulkan_adreno_core.cpp (VUID-06197 safe).
5. Non-tautological negative mutation self-tests + Android NDK ARM64 (-ffixed-x28, +nosve)
   -fsyntax-only compile check when NDK is present.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Tuple


REPO_ROOT = Path(__file__).resolve().parents[2]
BACKEND_H = REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_backend.h"
CORE_CPP = REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_core.cpp"
OPS_CPP = REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_ops.cpp"
SPIKE2_JSON = REPO_ROOT / "docs" / "phases" / "evidence" / "phase0" / "spike2_tile_matrix.json"


def _extract_function_body(src: str, signature_prefix: str) -> str:
    idx = src.find(signature_prefix)
    if idx < 0:
        return ""
    brace_open = src.find("{", idx)
    if brace_open < 0:
        return ""
    depth = 0
    for pos in range(brace_open, len(src)):
        ch = src[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return src[idx : pos + 1]
    return ""


def _align_up(val: int, align: int) -> int:
    if align <= 1:
        return val
    rem = val % align
    return val if rem == 0 else val + (align - rem)


def audit_spike2_math(spike_data: Dict[str, Any]) -> Tuple[bool, Dict[str, Any]]:
    heap_bytes = int(spike_data.get("tile_memory_heap_size_bytes", 0))
    matrix = spike_data.get("matrix", [])
    by_res: Dict[Tuple[int, int], Dict[str, Any]] = {}
    for row in matrix:
        if (
            row.get("format") == "VK_FORMAT_A2R10G10B10_UNORM_PACK32"
            and row.get("usage") == "COLOR|INPUT"
        ):
            by_res[(int(row["width"]), int(row["height"]))] = row

    r50 = by_res.get((1520, 952), {})
    r70 = by_res.get((2128, 1332), {})
    r100 = by_res.get((3040, 1904), {})
    if not r50 or not r70 or not r100 or heap_bytes <= 0:
        return False, {"reason": "missing_spike2_rows"}

    sz50 = int(r50.get("tile_req_size", 0))
    al50 = max(1, int(r50.get("tile_req_alignment", 1)))
    two_slot_50 = _align_up(sz50, al50) + sz50
    three_slot_50 = _align_up(two_slot_50, al50) + sz50
    sz70 = int(r70.get("tile_req_size", 0))
    al70 = max(1, int(r70.get("tile_req_alignment", 1)))
    two_slot_70 = _align_up(sz70, al70) + sz70
    sz100 = int(r100.get("tile_req_size", -1))

    ok = (
        heap_bytes == 14929920
        and sz50 > 0
        and int(r50.get("slots_fit_heap2", 0)) == 2
        and int(r50.get("bind_rc_2", -1)) == 0
        and two_slot_50 <= heap_bytes < three_slot_50
        and 0 < sz70 <= heap_bytes < two_slot_70
        and int(r70.get("slots_fit_heap2", 0)) == 1
        and int(r70.get("bind_rc_1", -1)) == 0
        and sz100 == 0
        and int(r100.get("slots_fit_heap2", -1)) == 0
        and (two_slot_50 + sz70) > heap_bytes
    )
    return ok, {
        "tile_heap_bytes": heap_bytes,
        "1520x952_2slot_bytes": two_slot_50,
        "1520x952_3slot_bytes": three_slot_50,
        "2128x1332_1slot_bytes": sz70,
        "2128x1332_2slot_bytes": two_slot_70,
        "3040x1904_1slot_bytes": sz100,
        "cross_bucket_sum_exceeds_heap2": (two_slot_50 + sz70) > heap_bytes,
    }


def audit_hybrid_bucket_contract(ops_src: str) -> Tuple[bool, Dict[str, Any]]:
    sel_fn = _extract_function_body(ops_src, "static void select_tile_pool_bucket(")
    cross_fn = _extract_function_body(ops_src, "static void retire_or_release_tile_pool_cross_bucket(")
    ensure_fn = _extract_function_body(ops_src, "static bool ensure_tile_pool(")
    fused_fn = _extract_function_body(ops_src, "static bool begin_fused_gbuf_pass(")
    copy_fn = _extract_function_body(ops_src, "static void emit_gbr1_to_copy_draw(")

    has_buckets = (
        "1520u" in sel_fn
        and "952u" in sel_fn
        and "2128u" in sel_fn
        and "1332u" in sel_fn
        and "2280u" in sel_fn
        and "1428u" in sel_fn
        and "3040u" in sel_fn
        and "1904u" in sel_fn
    )
    # Upsize branch must immediately reset downsize_hold_frames = 0u and NOT gate on kTilePoolDownsizeHysteresisFrames
    upsize_m = re.search(
        r"if\s*\(\s*target_bw\s*>\s*g_tile_pool\.w\s*\|\|\s*target_bh\s*>\s*g_tile_pool\.h(.*?)\n\s*\}",
        sel_fn,
        re.DOTALL,
    )
    zero_upsize_hysteresis = bool(
        upsize_m
        and "kTilePoolDownsizeHysteresisFrames" not in upsize_m.group(1)
        and "std::max(target_bw, ra_w)" in upsize_m.group(1)
        and "std::max(target_bh, ra_h)" in upsize_m.group(1)
    )
    downsize_m = re.search(
        r"if\s*\(\s*target_bw\s*<\s*g_tile_pool\.w\s*&&\s*target_bh\s*<\s*g_tile_pool\.h\s*\)(.*?)\n\s*g_tile_pool\.downsize_cand_w\s*=\s*0u;",
        sel_fn,
        re.DOTALL,
    )
    downsize_only_hysteresis = bool(
        downsize_m and "kTilePoolDownsizeHysteresisFrames" in downsize_m.group(1)
    )

    no_queue_wait_idle = (
        re.search(r"\bQueueWaitIdle\s*\(", ensure_fn) is None
        and re.search(r"\bQueueWaitIdle\s*\(", cross_fn) is None
    )
    cross_bucket_safe = (
        "retire_view(" in cross_fn
        and "retire_image(" in cross_fn
        and "retire_raw_mem(" in cross_fn
        and "wait_fence_bounded(" in cross_fn
        and "FreeMemory(g_ctx.device, g_tile_pool.tile_mem" in cross_fn
        and "retire_or_release_tile_pool_cross_bucket()" in ensure_fn
    )
    fused_uses_bucket = (
        "select_tile_pool_bucket(ra_w, ra_h, g_enc_drs_tier, &tile_bw, &tile_bh);" in fused_fn
        and "ensure_tile_pool(tile_bw, tile_bh)" in fused_fn
    )
    copy_uses_ra = "g_rp_ra_w ? g_rp_ra_w : g_rp_w" in copy_fn and "g_rp_ra_h ? g_rp_ra_h : g_rp_h" in copy_fn
    scale_override_wired = "GTA4_3D_SCALE" in ops_src and "get_env_3d_scale_pct_override" in ops_src

    demote_log_sites = len(re.findall(r'\[VK_TILE_DEMOTE\]', ops_src))
    demote_counter_sites = len(re.findall(r'g_stat_vk_tile_demote\.fetch_add\(1ull', ops_src))
    create_img_fail_sites = len(re.findall(r'g_stat_create_image_fail\.fetch_add\(1ull', ops_src))
    audit_summary_wired = "[VK_AUDIT_SUMMARY]" in ops_src

    ok = (
        has_buckets
        and zero_upsize_hysteresis
        and downsize_only_hysteresis
        and no_queue_wait_idle
        and cross_bucket_safe
        and fused_uses_bucket
        and copy_uses_ra
        and scale_override_wired
        and demote_log_sites == 6
        and demote_counter_sites == 6
        and create_img_fail_sites >= 7
        and audit_summary_wired
    )
    return ok, {
        "has_buckets": has_buckets,
        "zero_upsize_hysteresis": zero_upsize_hysteresis,
        "downsize_only_hysteresis": downsize_only_hysteresis,
        "no_queue_wait_idle": no_queue_wait_idle,
        "cross_bucket_safe": cross_bucket_safe,
        "fused_uses_bucket": fused_uses_bucket,
        "copy_uses_ra": copy_uses_ra,
        "scale_override_wired": scale_override_wired,
        "demote_log_sites": demote_log_sites,
        "demote_counter_sites": demote_counter_sites,
        "create_img_fail_sites": create_img_fail_sites,
        "audit_summary_wired": audit_summary_wired,
    }


def audit_tile_properties_dep(hdr_src: str, core_src: str) -> Tuple[bool, Dict[str, Any]]:
    hdr_defs = (
        "VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME" in hdr_src
        and "VkPhysicalDeviceTilePropertiesFeaturesQCOM" in hdr_src
        and "VK_QCOM_TILE_SHADING_EXTENSION_NAME" in hdr_src
        and "VkPhysicalDeviceTileShadingFeaturesQCOM" in hdr_src
        and "has_tile_properties" in hdr_src
        and "has_tile_shading" in hdr_src
    )
    pick_fn = _extract_function_body(core_src, "bool VkAdrenoContext::pick_physical_device_and_create_device()")
    gates_on_tp = bool(
        re.search(r"avail_ts\s*=\s*avail_tp\s*&&", pick_fn)
        and re.search(r"caps\.has_tile_shading\s*=\s*caps\.has_tile_properties\s*&&\s*avail_ts", pick_fn)
        and "en_exts.push_back(VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME);" in pick_fn
        and "en_exts.push_back(VK_QCOM_TILE_SHADING_EXTENSION_NAME);" in pick_fn
    )
    zeroed_forbidden = [
        "fts_clean.tileShadingDispatchTile",
        "fts_clean.tileShadingApron",
        "fts_clean.tileShadingAnisotropicApron",
        "fts_clean.tileShadingAtomicOps",
        "fts_clean.tileShadingImageProcessing",
    ]
    all_forbidden_zeroed = all(
        re.search(rf"{re.escape(field)}\s*=\s*VK_FALSE\s*;", pick_fn) is not None
        for field in zeroed_forbidden
    )
    ok = hdr_defs and gates_on_tp and all_forbidden_zeroed
    return ok, {
        "header_definitions_present": hdr_defs,
        "gates_tile_shading_on_tile_properties": gates_on_tp,
        "forbidden_advanced_bits_zeroed": all_forbidden_zeroed,
    }


def audit_fdm_pool(ops_src: str) -> Tuple[bool, Dict[str, Any]]:
    legacy_globals = re.findall(r"\bg_fdm_(?:img|mem|view|layout|target_w|target_h)\b", ops_src)
    ensure_slot_fn = _extract_function_body(ops_src, "static FdmPoolSlot *ensure_fdm_bucket_slot(")
    retire_slot_fn = _extract_function_body(ops_src, "static void retire_fdm_pool_slot(")
    destroy_pool_fn = _extract_function_body(ops_src, "static void destroy_fdm_pool_after_idle()")
    flush_fn = _extract_function_body(ops_src, "static void flush_pending_uploads() {")
    rp_fn = _extract_function_body(ops_src, "static bool begin_render_pass_for_current(")
    fused_fn = _extract_function_body(ops_src, "static bool begin_fused_gbuf_pass(")

    no_legacy_globals = len(legacy_globals) == 0
    preserves_95x60_grid = (
        "(alloc_w + tw - 1u) / tw" in ensure_slot_fn
        and "(alloc_h + th - 1u) / th" in ensure_slot_fn
    )
    center_aligned_active = (
        "0.5f * static_cast<float>(active_w)" in ensure_slot_fn
        and "0.5f * static_cast<float>(active_h)" in ensure_slot_fn
        and "r <= 0.55f" in ensure_slot_fn
    )
    independent_layout_ptr = (
        "fup.fdm_layout_ptr = &slot.layout;" in ensure_slot_fn
        and "lp = up.fdm_layout_ptr;" in flush_fn
    )
    reset_upload_prune_and_live_guard = (
        "u.is_fdm" in destroy_pool_fn
        and "g_pending_img_uploads.erase(" in destroy_pool_fn
        and "fs.img != up.image" in flush_fn
    )
    # Eviction inside ensure_fdm_bucket_slot must retire via retire_fdm_pool_slot (3-frame deferred), never DestroyImageView
    deferred_eviction_only = (
        "retire_fdm_pool_slot(" in ensure_slot_fn
        and "DestroyImageView" not in ensure_slot_fn
        and "retire_view(" in retire_slot_fn
        and "retire_image(" in retire_slot_fn
        and "retire_raw_mem(" in retire_slot_fn
    )
    unfused_blockers_lifted = (
        "g_guest_w == g_alloc_w" not in rp_fn
        and "!has_hdr_rt" not in rp_fn
        and "GTA4_RP_SHADOW_CASCADE" in rp_fn
        and "GTA4_RP_REFLECTION" in rp_fn
        and "GTA4_RP_HUD" in rp_fn
        and "GTA4_RP_DEFERRED_LIGHTING" in rp_fn
        and "!g_in_fused_tile_pass" in rp_fn
        and "g_stat_fdm_passes.fetch_add(1ull" in rp_fn
    )
    cross_size_fused_excluded = "g_tile_pool.w == w && g_tile_pool.h == h" in fused_fn

    ok = (
        no_legacy_globals
        and preserves_95x60_grid
        and center_aligned_active
        and independent_layout_ptr
        and reset_upload_prune_and_live_guard
        and deferred_eviction_only
        and unfused_blockers_lifted
        and cross_size_fused_excluded
    )
    return ok, {
        "legacy_global_refs": len(legacy_globals),
        "preserves_95x60_grid": preserves_95x60_grid,
        "center_aligned_active": center_aligned_active,
        "independent_layout_ptr": independent_layout_ptr,
        "reset_upload_prune_and_live_guard": reset_upload_prune_and_live_guard,
        "deferred_eviction_only": deferred_eviction_only,
        "unfused_blockers_lifted": unfused_blockers_lifted,
        "cross_size_fused_excluded": cross_size_fused_excluded,
    }


def audit_fdm_pso_bit3(ops_src: str, core_src: str) -> Tuple[bool, Dict[str, Any]]:
    # Find every job.key.flags assignment in vulkan_adreno_ops.cpp that references g_rp_has_fdm or bit 3 (8u)
    flag_stmts = re.findall(r"job\.key\.flags\s*=\s*[^;]+;", ops_src, re.DOTALL)
    fdm_flag_stmts = [s for s in flag_stmts if "g_rp_has_fdm" in s or "8u" in s]
    exact_bit3 = len(fdm_flag_stmts) >= 2 and all(
        "(g_rp_has_fdm ? 8u : 0u)" in s and "draw_fused_phase != 5u" not in s
        for s in fdm_flag_stmts
    )
    core_consumes_bit3 = (
        "if ((job.key.flags & 8u) != 0u)" in core_src
        and "VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT" in core_src
    )
    ok = exact_bit3 and core_consumes_bit3
    return ok, {
        "fdm_flag_statement_count": len(fdm_flag_stmts),
        "exact_bit3_in_all_sites": exact_bit3,
        "core_consumes_bit3": core_consumes_bit3,
    }


def run_negative_self_tests(hdr_src: str, core_src: str, ops_src: str) -> Tuple[bool, List[Dict[str, Any]]]:
    cases: List[Dict[str, Any]] = []

    # Neg 1: Reintroducing QueueWaitIdle in ensure_tile_pool must fail hybrid_2slot_bucket_ok
    mut_ops_1 = ops_src.replace(
        "retire_or_release_tile_pool_cross_bucket();",
        "g_ctx.vk.QueueWaitIdle(g_ctx.gfx_queue); retire_or_release_tile_pool_cross_bucket();",
        1,
    )
    ok1, _ = audit_hybrid_bucket_contract(mut_ops_1)
    cases.append({"case": "reintroduce_queue_wait_idle", "caught": (not ok1) and (mut_ops_1 != ops_src)})

    # Neg 2: Dropping VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME push must fail tile_properties_dep_ok
    mut_core_2 = core_src.replace(
        "en_exts.push_back(VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME);",
        "/* dropped tile_properties */",
        1,
    )
    ok2, _ = audit_tile_properties_dep(hdr_src, mut_core_2)
    cases.append({"case": "drop_tile_properties_ext", "caught": (not ok2) and (mut_core_2 != core_src)})

    # Neg 3: Enabling tileShadingApron = VK_TRUE must fail tile_properties_dep_ok
    mut_core_3 = core_src.replace(
        "fts_clean.tileShadingApron                 = VK_FALSE;",
        "fts_clean.tileShadingApron                 = VK_TRUE;",
        1,
    )
    ok3, _ = audit_tile_properties_dep(hdr_src, mut_core_3)
    cases.append({"case": "unzeroed_tile_shading_apron", "caught": (not ok3) and (mut_core_3 != core_src)})

    # Neg 4: Reintroducing single global g_fdm_layout must fail fdm_inflight_safe_pool
    mut_ops_4 = ops_src.replace(
        "lp = up.fdm_layout_ptr;",
        "lp = &g_fdm_layout;",
        1,
    )
    ok4, _ = audit_fdm_pool(mut_ops_4)
    cases.append({"case": "reintroduce_global_g_fdm_layout", "caught": (not ok4) and (mut_ops_4 != ops_src)})

    # Neg 5: Reintroducing conditional PSO bit 3 override must fail fdm_pso_bit3_invariant_ok
    mut_ops_5 = ops_src.replace(
        "(g_rp_has_fdm ? 8u : 0u) |",
        "((g_rp_has_fdm && draw_fused_phase != 5u) ? 8u : 0u) |",
        1,
    )
    ok5, _ = audit_fdm_pso_bit3(mut_ops_5, core_src)
    cases.append({"case": "conditional_pso_bit3_mismatch", "caught": (not ok5) and (mut_ops_5 != ops_src)})

    return all(c["caught"] for c in cases), cases


def run_ndk_syntax_check() -> Tuple[bool, str]:
    cmd = (
        "source tools/android/_env.sh && "
        "for f in runtime/d3d9_bridge/vulkan_adreno_core.cpp runtime/d3d9_bridge/vulkan_adreno_ops.cpp; do "
        "\"$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang++\" -std=c++20 -fsyntax-only -Wall -Wextra "
        "-DGTA4_ENABLE_VULKAN_BACKEND=1 -ffixed-x28 "
        "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 "
        "-Iruntime/d3d9_bridge -Iruntime/common -Iruntime/kernel -Iruntime/GuestHeap -Iruntime/flight_recorder "
        "\"$f\" || exit 1; done"
    )
    proc = subprocess.run(
        ["/bin/bash", "-c", cmd],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return False, (proc.stderr or proc.stdout).strip()[:1000]
    return True, "PASS"


def main() -> int:
    ap = argparse.ArgumentParser(description="Audit Phase C MC.2.1 TBDR Heap[2], tile_shading & FDM contracts.")
    ap.add_argument("--self-test", action="store_true", help="Run negative mutation self-tests and NDK syntax check")
    ap.add_argument("--json", dest="json_out", default="", help="Output JSON evidence path")
    args = ap.parse_args()

    if not BACKEND_H.is_file() or not CORE_CPP.is_file() or not OPS_CPP.is_file() or not SPIKE2_JSON.is_file():
        print("ERROR: missing required source or spike2 evidence files", file=sys.stderr)
        return 2

    hdr_src = BACKEND_H.read_text(encoding="utf-8")
    core_src = CORE_CPP.read_text(encoding="utf-8")
    ops_src = OPS_CPP.read_text(encoding="utf-8")
    spike_data = json.loads(SPIKE2_JSON.read_text(encoding="utf-8"))

    spike_ok, spike_details = audit_spike2_math(spike_data)
    bucket_code_ok, bucket_details = audit_hybrid_bucket_contract(ops_src)
    hybrid_2slot_bucket_ok = spike_ok and bucket_code_ok

    tile_properties_dep_ok, tp_details = audit_tile_properties_dep(hdr_src, core_src)
    fdm_inflight_safe_pool, fdm_details = audit_fdm_pool(ops_src)
    fdm_pso_bit3_invariant_ok, bit3_details = audit_fdm_pso_bit3(ops_src, core_src)

    neg_ok = True
    neg_cases: List[Dict[str, Any]] = []
    ndk_ok = True
    ndk_msg = "SKIPPED"
    if args.self_test:
        neg_ok, neg_cases = run_negative_self_tests(hdr_src, core_src, ops_src)
        ndk_ok, ndk_msg = run_ndk_syntax_check()

    all_ok = (
        hybrid_2slot_bucket_ok
        and tile_properties_dep_ok
        and fdm_inflight_safe_pool
        and fdm_pso_bit3_invariant_ok
        and neg_ok
        and ndk_ok
    )

    payload: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MC.2.1",
        "decisions": ["D-C2", "D-C3"],
        "hybrid_2slot_bucket_ok": hybrid_2slot_bucket_ok,
        "tile_properties_dep_ok": tile_properties_dep_ok,
        "fdm_inflight_safe_pool": fdm_inflight_safe_pool,
        "fdm_pso_bit3_invariant_ok": fdm_pso_bit3_invariant_ok,
        "self_test_negative_mutations_caught": neg_ok,
        "ndk_arm64_syntax_ok": ndk_ok,
        "ndk_arm64_syntax_detail": ndk_msg,
        "spike2_budget": spike_details,
        "bucket_contract": bucket_details,
        "tile_properties_contract": tp_details,
        "fdm_pool_contract": fdm_details,
        "fdm_pso_bit3_contract": bit3_details,
        "negative_self_tests": neg_cases,
        "status": "PASS" if all_ok else "FAIL",
    }

    if args.json_out:
        out_p = Path(args.json_out)
        if not out_p.is_absolute():
            out_p = REPO_ROOT / out_p
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(payload, indent=2))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
