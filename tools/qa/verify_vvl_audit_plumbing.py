#!/usr/bin/env python3
"""
tools/qa/verify_vvl_audit_plumbing.py

Phase C MC.1.1 (D-C1) static & behavioral gate verifier for:
  1. VkFeedbackScratch VUID-VkImageMemoryBarrier2-oldLayout-01210 hazard elimination
     in runtime/d3d9_bridge/vulkan_adreno_ops.cpp (feedback_ro_ds_hazard_sites == 0).
  2. Khronos VVL + Synchronization Validation + DebugUtilsMessenger handshake +
     VUID-00629 shutdown teardown order + real dual VUID/SYNC-* fault injection
     plumbing in runtime/d3d9_bridge/vulkan_adreno_core.cpp.
  3. Fail-closed VVL parser verification in tools/qa/mac_y700_shard_runner.py
     (missing_sync_field_fails_closed == true, plus positive & negative controls).

Pure Python 3 stdlib only. Exit 0 iff all source audits and self-tests pass.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys
import tempfile
from typing import Any, Dict, List

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import mac_y700_shard_runner as sr  # noqa: E402


def _strip_comments(src: str) -> str:
    no_block = re.sub(r"/\*.*?\*/", "", src, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", no_block)


def audit_feedback_scratch_hazards(ops_source: str) -> Dict[str, Any]:
    """
    Count any site where VkFeedbackScratch (created without DEPTH_STENCIL_ATTACHMENT_BIT)
    is checked for, transitioned to, or bound in descriptors with
    VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL / ro_ds_mask |= (1u << i).
    """
    code = _strip_comments(ops_source)
    hazards: List[str] = []

    # 1. Verify get_or_create_feedback_scratch exists and lacks DEPTH_STENCIL_ATTACHMENT_BIT
    fb_fn_m = re.search(
        r"get_or_create_feedback_scratch\s*\([^)]*\)\s*\{(.*?)\n\}",
        code,
        flags=re.DOTALL,
    )
    if not fb_fn_m:
        hazards.append("missing_get_or_create_feedback_scratch")
        fb_has_ds_att = False
    else:
        fb_has_ds_att = "VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT" in fb_fn_m.group(1)

    if not fb_has_ds_att:
        # 2. ds_fb->layout check
        if re.search(r"\bds_fb->layout\s*==\s*VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\b", code):
            hazards.append("ds_fb_layout_checks_depth_stencil_read_only")

        # 3. fb_read_l definition
        fb_read_m = re.search(r"\bVkImageLayout\s+fb_read_l\s*=\s*([^;]+);", code)
        if not fb_read_m:
            hazards.append("missing_fb_read_l_definition")
        elif "VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL" in fb_read_m.group(1):
            hazards.append("fb_read_l_uses_depth_stencil_read_only")

        # 4. img_barrier on fb->image to DEPTH_STENCIL_READ_ONLY_OPTIMAL or fb->layout assignment
        for bm in re.finditer(r"img_barrier\s*\([^;]*?\bfb->image\b[^;]*?\);", code, flags=re.DOTALL):
            stmt = bm.group(0)
            if "VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL" in stmt:
                hazards.append("fb_image_barrier_to_depth_stencil_read_only")
        if re.search(r"\bfb->layout\s*=\s*VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\b", code):
            hazards.append("fb_layout_assigned_depth_stencil_read_only")

        # 5. Descriptor Set 1 binding block for if (fb_override[i])
        fb_ov_m = re.search(
            r"if\s*\(\s*fb_override\s*\[\s*i\s*\]\s*\)\s*\{(.*?)\}\s*else\s+if",
            code,
            flags=re.DOTALL,
        )
        if not fb_ov_m:
            hazards.append("missing_fb_override_set1_branch")
        else:
            ov_body = fb_ov_m.group(1)
            if re.search(r"ro_ds_mask\s*\|=", ov_body):
                hazards.append("fb_override_sets_ro_ds_mask")

    # 6. VUID-09555 / VUID-01181 guard: begin_render_pass_for_current must emit img_barrier ONLY AFTER
    # the active-pass reuse return (`if (same)`) and final `end_render_pass();`.
    brp_m = re.search(
        r"static\s+bool\s+begin_render_pass_for_current\s*\([^)]*\)\s*\{(.*?)\n\}",
        code,
        flags=re.DOTALL,
    )
    if not brp_m:
        hazards.append("missing_begin_render_pass_for_current")
    else:
        brp_body = brp_m.group(1)
        same_m = re.search(r"if\s*\(\s*same\s*\)", brp_body)
        if not same_m:
            hazards.append("missing_same_pass_reuse_check")
        else:
            pre_same = brp_body[: same_m.start()]
            post_same = brp_body[same_m.end() :]
            if "img_barrier(" in pre_same:
                hazards.append("img_barrier_inside_active_render_pass_before_same_check_09555_01181")
            end_pos = post_same.find("end_render_pass();")
            bar_pos = post_same.find("img_barrier(")
            if end_pos < 0 or (bar_pos >= 0 and bar_pos < end_pos):
                hazards.append("img_barrier_before_end_render_pass_09555_01181")

    # 7. VUID-01779 guard: acquire_sc_if_needed must call ensure_frame_recording() before AcquireNextImageKHR.
    acq_m = re.search(
        r"static\s+bool\s+acquire_sc_if_needed\s*\(\s*\)\s*\{(.*?)\n\}",
        code,
        flags=re.DOTALL,
    )
    if not acq_m:
        hazards.append("missing_acquire_sc_if_needed")
    else:
        acq_body = acq_m.group(1)
        ens_pos = acq_body.find("ensure_frame_recording();")
        ani_pos = acq_body.find("AcquireNextImageKHR(")
        if ens_pos < 0 or ani_pos < 0 or ens_pos >= ani_pos:
            hazards.append("acquire_next_image_before_ensure_frame_recording_01779")

    # 8. 3D SyncVal WAW discard guard: map_src(VK_IMAGE_LAYOUT_UNDEFINED) in img_barrier must include write access.
    ib_m = re.search(
        r"static\s+void\s+img_barrier\s*\([^)]*\)\s*\{(.*?)\n\}",
        code,
        flags=re.DOTALL,
    )
    if not ib_m:
        hazards.append("missing_img_barrier")
    else:
        undef_m = re.search(
            r"case\s+static_cast<int32_t>\(VK_IMAGE_LAYOUT_UNDEFINED\)\s*:(.*?)break;",
            ib_m.group(1),
            flags=re.DOTALL,
        )
        if not undef_m or "VK_ACCESS_2_MEMORY_WRITE_BIT" not in undef_m.group(1):
            hazards.append("undef_layout_transition_missing_write_access_waw_sync")

    return {
        "feedback_ro_ds_hazard_sites": len(hazards),
        "hazards": hazards,
    }


def audit_vvl_core_plumbing(core_source: str, header_source: str) -> Dict[str, Any]:
    code = _strip_comments(core_source)
    hcode = _strip_comments(header_source)
    missing: List[str] = []

    if "EnumerateInstanceLayerProperties" not in code or "VK_LAYER_KHRONOS_validation" not in code:
        missing.append("instance_layer_enumeration_for_vvl")

    # Must enumerate BOTH global (nullptr) AND layer-scoped (kVvlLayerName / "VK_LAYER_KHRONOS_validation") extensions
    ext_calls = re.findall(r"EnumerateInstanceExtensionProperties\s*\(\s*([^,]+),", code)
    has_global_enum = any(arg.strip() == "nullptr" for arg in ext_calls)
    has_layer_enum = any(arg.strip() not in ("nullptr", "NULL", "0") for arg in ext_calls)
    if not (has_global_enum and has_layer_enum):
        missing.append("dual_global_and_layer_extension_enumeration")

    if "VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT" not in code:
        missing.append("sync_validation_feature_enable")

    if "CreateDebugUtilsMessengerEXT" not in code or "SubmitDebugUtilsMessageEXT" not in code:
        missing.append("debug_utils_messenger_and_handshake_probe")

    # Shutdown order check: DestroyDebugUtilsMessengerEXT strictly BEFORE DestroyInstance
    sd_m = re.search(r"void\s+VkAdrenoContext::shutdown\s*\(\s*\)\s*\{(.*)\n\}", code, flags=re.DOTALL)
    if not sd_m:
        missing.append("shutdown_method_not_found")
    else:
        sd_body = sd_m.group(1)
        pos_dbg = sd_body.find("vk.DestroyDebugUtilsMessengerEXT")
        pos_inst = sd_body.find("vk.DestroyInstance")
        if pos_dbg < 0 or pos_inst < 0 or pos_dbg >= pos_inst:
            missing.append("destroy_messenger_before_destroy_instance_order")

    # Dual real Vulkan API fault injection check (must NOT fake via SubmitDebugUtilsMessageEXT)
    inj_m = re.search(
        r"void\s+VkAdrenoContext::run_vvl_fault_injection_if_requested\s*\(\s*\)\s*\{(.*?)\n\}",
        code,
        flags=re.DOTALL,
    )
    if not inj_m:
        missing.append("vvl_fault_injection_method_not_found")
    else:
        inj_body = inj_m.group(1)
        if "GTA4_QA_INJECT_VVL_ERROR" not in inj_body:
            missing.append("inject_env_gate_missing")
        if "SubmitDebugUtilsMessageEXT" in inj_body:
            missing.append("inject_uses_synthetic_submit_debug_message")
        if "VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL" not in inj_body or "CmdPipelineBarrier2" not in inj_body:
            missing.append("inject_missing_real_core_vuid_barrier")
        if len(re.findall(r"vk\.CmdCopyBuffer\s*\(", inj_body)) < 2:
            missing.append("inject_missing_real_waw_sync_copy")

    for counter_field in ("stat_vvl_cb_count", "stat_vvl_errors", "stat_vvl_sync_hazards", "stat_vvl_unknown_structs"):
        if counter_field not in hcode or counter_field not in code:
            missing.append(f"atomic_counter_{counter_field}")

    return {
        "core_plumbing_ok": len(missing) == 0,
        "missing": missing,
    }


def run_self_tests(repo_root: pathlib.Path, ops_source: str, core_source: str, header_source: str) -> Dict[str, Any]:
    gates = json.loads((repo_root / "docs" / "y700_gates_v2.json").read_text(encoding="utf-8"))
    shard_spec = gates["shards"][0]

    mutation_failures: List[str] = []

    # --- Source mutation negative tests (prove audit is non-tautological) ---
    mut1 = ops_source.replace(
        "ds_fb->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL",
        "ds_fb->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL",
        1,
    )
    if mut1 == ops_source or audit_feedback_scratch_hazards(mut1)["feedback_ro_ds_hazard_sites"] == 0:
        mutation_failures.append("mut1_ds_fb_layout_not_caught")

    mut2 = ops_source.replace(
        "const VkImageLayout fb_read_l = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;",
        "const VkImageLayout fb_read_l = t->fi.is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;",
        1,
    )
    if mut2 == ops_source or audit_feedback_scratch_hazards(mut2)["feedback_ro_ds_hazard_sites"] == 0:
        mutation_failures.append("mut2_fb_read_l_not_caught")

    mut3 = ops_source.replace(
        "sk.ro_ds_mask &= ~(1u << i);",
        "if (t->fi.is_depth) sk.ro_ds_mask |= (1u << i);",
        1,
    )
    if mut3 == ops_source or audit_feedback_scratch_hazards(mut3)["feedback_ro_ds_hazard_sites"] == 0:
        mutation_failures.append("mut3_fb_override_ro_ds_mask_not_caught")

    mut_core_order = core_source.replace(
        '    if (debug_messenger && instance && vk.DestroyDebugUtilsMessengerEXT) {\n'
        '        vk.DestroyDebugUtilsMessengerEXT(instance, debug_messenger, nullptr);\n'
        '        debug_messenger = VK_NULL_HANDLE;\n'
        '    }\n'
        '    if (instance) { vk.DestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }',
        '    if (instance) { vk.DestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }\n'
        '    if (debug_messenger && vk.DestroyDebugUtilsMessengerEXT) {\n'
        '        vk.DestroyDebugUtilsMessengerEXT(instance, debug_messenger, nullptr);\n'
        '    }',
        1,
    )
    if mut_core_order == core_source or audit_vvl_core_plumbing(mut_core_order, header_source)["core_plumbing_ok"]:
        mutation_failures.append("mut4_shutdown_order_00629_not_caught")

    mut_core_no_layer_enum = core_source.replace(
        "vk.EnumerateInstanceExtensionProperties(kVvlLayerName,",
        "vk.EnumerateInstanceExtensionProperties(nullptr,",
    )
    if mut_core_no_layer_enum == core_source or audit_vvl_core_plumbing(mut_core_no_layer_enum, header_source)["core_plumbing_ok"]:
        mutation_failures.append("mut5_missing_layer_ext_enum_not_caught")

    mut6 = ops_source.replace(
        "ac = VK_ACCESS_2_MEMORY_WRITE_BIT;",
        "ac = 0ull;",
        1,
    )
    if mut6 == ops_source or audit_feedback_scratch_hazards(mut6)["feedback_ro_ds_hazard_sites"] == 0:
        mutation_failures.append("mut6_undef_layout_waw_sync_not_caught")

    mut7 = ops_source.replace(
        "    if (g_sc_acquired) return true;\n    /* Wait on current frame slice fence BEFORE acquiring WSI semaphore (fixes VUID-01779). */\n    ensure_frame_recording();",
        "    if (g_sc_acquired) return true;",
        1,
    )
    if mut7 == ops_source or audit_feedback_scratch_hazards(mut7)["feedback_ro_ds_hazard_sites"] == 0:
        mutation_failures.append("mut7_acquire_sem_fence_order_01779_not_caught")

    # --- Behavioral shard runner VVL parser tests ---
    parser_cases: List[Dict[str, Any]] = []
    missing_sync_fails_closed = False

    with tempfile.TemporaryDirectory(prefix="vvl_plumb_test_") as td:
        d = pathlib.Path(td)

        def eval_log(name: str, text: str, vvl_var: bool) -> Dict[str, Any]:
            lp = d / f"{name}.log"
            lp.write_text(text, encoding="utf-8")
            return sr.evaluate_y700_shard(shard_spec=shard_spec, gates=gates, log_path=lp, vvl_variant=vvl_var)

        # Positive 1: full clean VVL + SyncVal audit log
        r_pos_vvl = eval_log(
            "pos_vvl",
            "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
            "DEBUG_UTILS_CALLBACK_COUNT=2 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=0\n",
            True,
        )
        parser_cases.append({"case": "pos_vvl_clean", "ok": r_pos_vvl["status"] == "PASS" and r_pos_vvl["vvl_status"] == "PASS"})

        # Positive 2: prod non-VVL run
        r_pos_prod = eval_log("pos_prod", "[INFO] S00 prod frame ok\n", False)
        parser_cases.append({"case": "pos_prod_clean", "ok": r_pos_prod["status"] == "PASS" and r_pos_prod["vvl_status"] == "PENDING(C)"})

        # Negative 1: missing VVL_SYNC_HAZARDS field MUST fail closed!
        r_no_sync = eval_log(
            "neg_missing_sync",
            "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
            "DEBUG_UTILS_CALLBACK_COUNT=3 VVL_ERRORS=0\n",
            True,
        )
        r_no_sync_implicit = eval_log(
            "neg_missing_sync_implicit",
            "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
            "DEBUG_UTILS_CALLBACK_COUNT=3 VVL_ERRORS=0\n",
            False,
        )
        missing_sync_fails_closed = (
            r_no_sync["status"] == "FAIL"
            and r_no_sync["vvl_status"] == "FAIL"
            and r_no_sync_implicit["status"] == "FAIL"
            and r_no_sync_implicit["vvl_status"] == "FAIL"
        )
        parser_cases.append({"case": "neg_missing_sync_field", "ok": missing_sync_fails_closed})

        # Negative 2: standalone VVL_SYNC_HAZARDS=1 without vvl_variant=True
        r_sync_only = eval_log("neg_sync_only", "[VK_VVL_SYNC] VVL_SYNC_HAZARDS=1\n", False)
        parser_cases.append({"case": "neg_sync_only_triggers_fail", "ok": r_sync_only["status"] == "FAIL" and r_sync_only["vvl_status"] == "FAIL"})

        # Negative 3: VVL_LAYER_ACTIVE=0
        r_layer_off = eval_log(
            "neg_layer_off",
            "VVL_LAYER_ACTIVE=0 VVL_SYNC_ACTIVE=1 DEBUG_UTILS_CALLBACK_COUNT=1 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0\n",
            True,
        )
        parser_cases.append({"case": "neg_layer_inactive", "ok": r_layer_off["status"] == "FAIL"})

        # Negative 4: VVL_SYNC_ACTIVE=0
        r_sync_off = eval_log(
            "neg_sync_off",
            "VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=0 DEBUG_UTILS_CALLBACK_COUNT=1 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0\n",
            True,
        )
        parser_cases.append({"case": "neg_sync_inactive", "ok": r_sync_off["status"] == "FAIL"})

        # Negative 5: DEBUG_UTILS_CALLBACK_COUNT=0
        r_zero_cb = eval_log(
            "neg_zero_cb",
            "VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 DEBUG_UTILS_CALLBACK_COUNT=0 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0\n",
            True,
        )
        parser_cases.append({"case": "neg_zero_callbacks", "ok": r_zero_cb["status"] == "FAIL"})

        # Negative 6: multi-line periodic log where early frame had 0 errors and later frame had 1 error
        r_multiline = eval_log(
            "neg_multiline_late_err",
            "[VK_VVL_AUDIT] phase=init VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 DEBUG_UTILS_CALLBACK_COUNT=1 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0\n"
            "[VK_VVL_AUDIT] phase=frame VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 DEBUG_UTILS_CALLBACK_COUNT=4 VVL_ERRORS=1 VVL_SYNC_HAZARDS=0\n",
            True,
        )
        parser_cases.append({"case": "neg_multiline_late_error_caught", "ok": r_multiline["status"] == "FAIL"})

        # Negative 7: vvl_variant=True on log with no VVL markers at all
        r_empty_vvl = eval_log("neg_empty_vvl", "[INFO] prod apk log without vvl\n", True)
        parser_cases.append({"case": "neg_vvl_variant_without_markers", "ok": r_empty_vvl["status"] == "FAIL"})

    all_parser_ok = all(c["ok"] for c in parser_cases)
    return {
        "missing_sync_field_fails_closed": missing_sync_fails_closed,
        "source_mutation_negatives_caught": len(mutation_failures) == 0,
        "source_mutation_failures": mutation_failures,
        "parser_cases_passed": sum(1 for c in parser_cases if c["ok"]),
        "parser_cases_total": len(parser_cases),
        "parser_cases": parser_cases,
        "self_test_ok": (len(mutation_failures) == 0) and all_parser_ok and missing_sync_fails_closed,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify Phase C MC.1.1 VVL + 01210 audit plumbing.")
    ap.add_argument("--repo-root", default=str(REPO_ROOT_DEFAULT), help="Repository root path")
    ap.add_argument("--self-test", action="store_true", help="Run mutation + shard-runner positive/negative self-tests")
    ap.add_argument("--json", default="", help="Output JSON report path")
    args = ap.parse_args()

    repo_root = pathlib.Path(args.repo_root).resolve()
    ops_path = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_ops.cpp"
    core_path = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_core.cpp"
    hdr_path = repo_root / "runtime" / "d3d9_bridge" / "vulkan_adreno_backend.h"

    ops_src = ops_path.read_text(encoding="utf-8")
    core_src = core_path.read_text(encoding="utf-8")
    hdr_src = hdr_path.read_text(encoding="utf-8")

    fb_audit = audit_feedback_scratch_hazards(ops_src)
    core_audit = audit_vvl_core_plumbing(core_src, hdr_src)

    report: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MC.1.1",
        "decision": "D-C1",
        "feedback_ro_ds_hazard_sites": fb_audit["feedback_ro_ds_hazard_sites"],
        "feedback_hazards": fb_audit["hazards"],
        "vvl_core_plumbing_ok": core_audit["core_plumbing_ok"],
        "vvl_core_missing": core_audit["missing"],
        "missing_sync_field_fails_closed": False,
        "self_test_ran": bool(args.self_test),
    }

    self_ok = True
    if args.self_test:
        st = run_self_tests(repo_root, ops_src, core_src, hdr_src)
        report.update(st)
        self_ok = st["self_test_ok"]

    all_ok = (
        fb_audit["feedback_ro_ds_hazard_sites"] == 0
        and core_audit["core_plumbing_ok"]
        and (not args.self_test or self_ok)
    )
    report["status"] = "PASS" if all_ok else "FAIL"

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.json:
        out_p = pathlib.Path(args.json)
        if not out_p.is_absolute():
            out_p = repo_root / out_p
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(rendered + "\n", encoding="utf-8")
    print(rendered)
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
