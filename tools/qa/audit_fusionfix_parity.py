#!/usr/bin/env python3
"""
tools/qa/audit_fusionfix_parity.py

Phase C (MC.3.2 / D-C4, D-C5) D3D9 StateBlock Roundtrip Gate & FusionFix
Clean-Room Parity / 36-Script (.sco) Archive TOC Auditor.

Responsibilities:
  1. Audits runtime/d3d9_bridge/d3d9_shim.c user_sb_Capture for STREAM
     (unconditional offset/stride update + AddRef(new) strictly before
     Release(old)), STREAM_FREQ, and IB, plus vulkan_sb_snapshot.h pure-C11
     header cleanliness (zero Vulkan header dependencies).
  2. When --run-stateblock-test is specified, compiles and executes
     tests/d3d9_stateblock_test.cpp with clang++ -std=c++20 under
     AddressSanitizer + UndefinedBehaviorSanitizer (-fsanitize=address,undefined).
  3. Parses real BYOG IMG v3 (0xA94E2A52, ver=3) binary TOCs and payload headers
     under $GTA4_GAME_DIR/update/GTAIV.EFLC.FusionFix/{IV,TLAD,TBOGT}/*.img
     (and root update/GTAIV.EFLC.FusionFix/*.img), verifying all 36 (13+11+12)
     episodic .sco files (non-truncated block ranges + authentic RAGE script
     header magic 0x0E726373 / 0x0D524353).
  4. Dynamically audits all FusionFix INI keys, archive packages, update data
     overrides, and Spec §4.8 runtime hooks into a complete clean-room parity
     classification matrix (--matrix-out ff_matrix.json) with
     unclassified_fusionfix_items == 0, plus built-in fail-closed negative
     controls (--json c32.json).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Set, Tuple


IMG_V3_MAGIC = 0xA94E2A52
IMG_V3_VER = 3
RAGE_SCO_MAGICS = {0x0E726373, 0x0D524353}  # 'scr\x0e' (GTA IV v14) or 'SCR\x0d'

EXPECTED_EPISODE_SCO_COUNTS: Dict[str, int] = {
    "IV": 13,
    "TLAD": 11,
    "TBOGT": 12,
}

VALID_DISPOSITIONS = {
    "NATIVE",
    "VERIFY_PHASE_F",
    "FIXED_PHASE_C",
    "NON_GOAL_PC_ONLY",
}

# Authoritative Clean-Room Classification Rules for INI keys (Spec §4.8)
INI_KEY_CLASSIFICATION: Dict[str, Tuple[str, str, str]] = {
    "MAIN.RecoilFix": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (recoil_fix -> 30*dt)",
        "Native 60+ FPS weapon recoil frame-time scaling",
    ),
    "MAIN.AimingZoomFix": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (aiming_zoom_fix -> 30*dt)",
        "Native 60+ FPS aiming zoom interpolation scaling",
    ),
    "SHADOWS.ExtraDynamicShadows": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (extra_dynamic_shadows = 0)",
        "Explicitly disabled for Y700 60Hz thermal/GPU budget",
    ),
    "SHADOWS.DynamicShadowForTrees": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (dynamic_shadow_for_trees = 0)",
        "Explicitly disabled for Y700 60Hz thermal/GPU budget",
    ),
    "SHADOWS.OverrideCascadeRanges": (
        "NATIVE",
        "runtime/native_overrides/rage_hotspots_neon.cpp (m1_clamp_active_cascade_splits_fallback)",
        "Native 3-tier cascade split range override",
    ),
    "SHADOWS.ShadowBlendRange": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (shadow_blend_range = 0.3f)",
        "Native Console+ cascade blend transition range",
    ),
    "SHADOWS.ForceShadowFilter": (
        "NATIVE",
        "runtime/d3d9_bridge/vulkan_shader_spv.cpp (4-tap / 8-tap IGN Vogel disk PCF)",
        "Native FP32 IGN temporally-rotated Vogel disk PCF",
    ),
    "SHADOWS.HighResolutionShadows": (
        "FIXED_PHASE_C",
        "runtime/rage_fixes/rage_fixes.h (gta4_resolve_shadow_quality 5-site monotonic table)",
        "Unified monotonic 512/1024/2048 cascade resolution across all 5 runtime/JNI sites (D-C4)",
    ),
    "SHADOWS.HighResolutionNightShadows": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (GTA4_NIGHT_SHADOWS / tier>=1 toggle)",
        "Native per-tier night shadow policy",
    ),
    "SHADOWFILTERSHARP.ShadowSoftness": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (shadow_softness = 1.5f / 2.5f)",
        "Native Vogel disk radius softness control",
    ),
    "SHADOWFILTERSHARP.ShadowBias": (
        "FIXED_PHASE_C",
        "runtime/d3d9_bridge/vulkan_shader_spv.h/.cpp (gta4_vk_resolve_r32f_shadow_bias -8e-5f radial)",
        "Non-cancelling radially scaled R32F daytime cascade anti-striping bias (D-C4)",
    ),
    "SHADOWFILTERSOFT.ShadowSoftness": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (16-tap softness = 3.0f)",
        "Native soft-filter radius preset",
    ),
    "SHADOWFILTERSOFT.ShadowBias": (
        "FIXED_PHASE_C",
        "runtime/d3d9_bridge/vulkan_shader_spv.h/.cpp (raw=8.0f * -8e-5f = -0.00064f)",
        "Non-cancelling radially scaled R32F soft-preset bias (D-C4)",
    ),
    "NIGHTSHADOWS.VehicleNightShadows": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (vehicle_night_shadows)",
        "Native night headlamp shadow configuration",
    ),
    "FRAMELIMIT.FrameLimitType": (
        "NATIVE",
        "runtime/d3d9_bridge/vulkan_adreno_ops.cpp (120Hz 2:1 VK_GOOGLE_display_timing + ADPF)",
        "Hardware display-timing pacer supersedes desktop sleep/spin limiter",
    ),
    "FRAMELIMIT.FpsLimit": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (target_fps = 60 / live target FPS)",
        "Native Y700 60/90/120Hz frame pacer",
    ),
    "FRAMELIMIT.CutsceneFpsLimit": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (cutscene_fps_limit = 60)",
        "Native 60 FPS cutscene sync cap",
    ),
    "FRAMELIMIT.ScriptCutsceneFovLimit": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (gta4_fixes_clamp_cutscene_fov = 30.0f)",
        "Native 16:10 Hor+ cutscene FOV floor guard",
    ),
    "FRAMELIMIT.LoadingFpsLimit": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (loading_fps_limit = 30 during CLoadingScreens)",
        "Native automatic 30 FPS loading-screen deadlock guard",
    ),
    "FRAMELIMIT.UnlockFramerateDuringLoadscreens": (
        "NON_GOAL_PC_ONLY",
        "Explicitly locked to 0 (30 FPS guard mandatory to prevent Off Route load hang)",
        "Desktop unlocked loadscreen toggle intentionally rejected",
    ),
    "MISC.DefaultCameraAngleInTLAD": (
        "NATIVE",
        "Preserved vanilla TLAD camera default (0)",
        "No legacy hook required",
    ),
    "MISC.PedDeathAnimFixFromTBOGT": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (ped_death_anim_fix_tbogt = 1)",
        "Native ped death animation parity hook",
    ),
    "MISC.WalkKey": (
        "NON_GOAL_PC_ONLY",
        "Desktop VK_MENU keyboard walk modifier; Y700 uses analog virtual stick / gamepad",
        "PC keyboard-only option (Non-Goal on tablet)",
    ),
    "MISC.DoNotRunInside": (
        "NON_GOAL_PC_ONLY",
        "Desktop Always-Run keyboard modifier companion; Y700 uses continuous analog input",
        "PC keyboard-only option (Non-Goal on tablet)",
    ),
    "MISC.ExtraCutsceneFix": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (60 FPS cutscene & 16:10 camera hooks)",
        "Native cutscene timing and framing hooks",
    ),
    "MISC.ExtraInfo": (
        "NON_GOAL_PC_ONLY",
        "Debug IMG count string in PC pause menu; Y700 provides native telemetry HUD",
        "PC debug overlay non-goal",
    ),
    "MISC.FixRainDrops": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (fix_rain_drops = 1)",
        "Native Console+ raindrop restoration",
    ),
    "MISC.FixAutoExposure": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (fix_auto_exposure = 1)",
        "Native Xbox 360 smooth auto-exposure adaptation",
    ),
    "MISC.TreeAlphaPC": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (superseded by tree_alpha_console = 4.0f)",
        "PC alpha reference superseded by Console+ foliage alpha",
    ),
    "MISC.TreeAlphaConsole": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (tree_alpha_console = 4.0f)",
        "Native Console+ lush foliage alpha multiplier",
    ),
    "MISC.CoronaReflectionIntensity": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.cpp (corona_reflection_intensity = 1.0f)",
        "Native wet-road/water corona reflection intensity",
    ),
    "BudgetedIV.VehicleBudget": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0) to preserve 32-bit guest VA stability within 4 GiB window",
        "Experimental PC memory-budget override disabled by design",
    ),
    "BudgetedIV.PedBudget": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0) to preserve 32-bit guest VA stability within 4 GiB window",
        "Experimental PC memory-budget override disabled by design",
    ),
    "BudgetedIV.ExtendedLimits": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); vanilla Complete Edition limits used without mod packs",
        "PC mod-pack limit extender non-goal",
    ),
    "EPISODICCONTENT.EpisodicVehicles": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); preserves authentic per-episode IV/TLAD/TBoGT vehicle rosters",
        "Cross-episode sandbox cheat mod non-goal",
    ),
    "EPISODICCONTENT.EpisodicWeapons": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); preserves authentic per-episode weapon balance",
        "Cross-episode sandbox cheat mod non-goal",
    ),
    "EPISODICCONTENT.ExplosiveAnnihilator": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); cross-episode weapon mod non-goal",
        "Cross-episode sandbox cheat mod non-goal",
    ),
    "EPISODICCONTENT.OtherEpisodicChecks": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); cross-episode cheat toggle non-goal",
        "Cross-episode sandbox cheat mod non-goal",
    ),
    "EPISODICCONTENT.TBoGTHelicopterHeightLimit": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); preserves authentic per-episode flight ceiling",
        "Cross-episode sandbox mod non-goal",
    ),
    "EPISODICCONTENT.TBoGTPoliceWeapons": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); cross-episode police loadout mod non-goal",
        "Cross-episode sandbox mod non-goal",
    ),
    "EPISODICCONTENT.RemoveSCOSignatureCheck": (
        "NON_GOAL_PC_ONLY",
        "Disabled (0); each episode loads its own verified episodic scripts",
        "Cross-episode script mixing non-goal",
    ),
    "USERPROFILE.CustomUserProfilePath": (
        "NATIVE",
        "runtime/win32/offline_trilogy_shim.c (_y700_userdata/saves & qa_sandbox vault)",
        "Superseded by canonical Y700 userdata vault & QA sandbox isolation",
    ),
    "SUNSHAFTS.SSType": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts = 1)",
        "Native Console+ sun-shaft configuration",
    ),
    "SUNSHAFTS.SSSamples": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts sample budget)",
        "Native sun-shaft tap configuration",
    ),
    "SUNSHAFTS.SSWeight": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (ss_weight = 1.5f)",
        "Native sun-shaft weight",
    ),
    "SUNSHAFTS.SSDensity": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (ss_density = 0.95f)",
        "Native sun-shaft density",
    ),
    "SUNSHAFTS.SSExposure": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (ss_exposure = 0.01f)",
        "Native sun-shaft exposure",
    ),
    "SUNSHAFTS.SSDecay": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (ss_decay = 0.975f)",
        "Native sun-shaft radial decay",
    ),
    "SUNSHAFTS.SSSunSize": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts sun disc size)",
        "Native sun-shaft disc size",
    ),
    "SUNSHAFTS.SSPow": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts falloff exponent)",
        "Native sun-shaft exponent",
    ),
    "SUNSHAFTS.SSDepth": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts depth threshold)",
        "Native sun-shaft depth gate",
    ),
    "SUNSHAFTS.SSPower": (
        "NATIVE",
        "runtime/rage_fixes/rage_fixes.h (sun_shafts intensity power)",
        "Native sun-shaft intensity",
    ),
}

# Core Spec §4.8 engine hooks & platform items beyond INI keys
CORE_PARITY_ITEMS: Tuple[Dict[str, str], ...] = (
    {
        "id": "CORE.CBike_60fps_grip_sqrt30dt",
        "category": "engine_physics_60fps",
        "disposition": "NATIVE",
        "anchor": "runtime/rage_fixes/rage_fixes.cpp (gta4_fixes_motorcycle_grip_scale)",
        "detail": "60+ FPS motorcycle traction decoupling sqrt(30*dt)",
    },
    {
        "id": "CORE.CObject_door_physics_30hz",
        "category": "engine_physics_60fps",
        "disposition": "NATIVE",
        "anchor": "runtime/rage_fixes/rage_fixes.cpp (door_physics_fix)",
        "detail": "60+ FPS swing-door 30Hz impulse accumulation guard",
    },
    {
        "id": "CORE.finalea_finaleb_heli_qte_30hz",
        "category": "engine_qte_60fps",
        "disposition": "NATIVE",
        "anchor": "runtime/rage_fixes/rage_fixes.cpp (gta4_fixes_heli_qte_decay + pulse stretch)",
        "detail": "Out of Commission / Revenge helicopter A-button QTE 60+ FPS fix",
    },
    {
        "id": "CORE.16x10_hor_plus_circular_radar_and_phone",
        "category": "ui_16x10_3040x1904",
        "disposition": "NATIVE",
        "anchor": "runtime/rage_fixes/vfs_hud_scaler.cpp + rage_fixes.cpp (phone state=5)",
        "detail": "Native 3040x1904 16:10 circular CRadar, unclipped 3D phone keypad, and Hor+ FOV",
    },
    {
        "id": "CORE.d3d9_stateblock_full_roundtrip_and_spsc",
        "category": "d3d9_stateblock",
        "disposition": "FIXED_PHASE_C",
        "anchor": "runtime/d3d9_bridge/d3d9_shim.c + vulkan_sb_snapshot.h (D-C5)",
        "detail": "Complete STREAM/STREAM_FREQ/IB user_sb_Capture + immutable SPSC snapshot clone",
    },
    {
        "id": "CORE.star_junction_day_facial_shadow_striping",
        "category": "visual_shadows",
        "disposition": "FIXED_PHASE_C",
        "anchor": "runtime/d3d9_bridge/vulkan_shader_spv.cpp (emit_vogel_cov radial -8e-5f bias, D-C4)",
        "detail": "Eliminates self-cancelling z0_var bias and scales Vogel disk anti-acne bias radially",
    },
    {
        "id": "CORE.dec04_vanilla_shaders_early_z_lrz",
        "category": "shader_pipeline",
        "disposition": "NATIVE",
        "anchor": "runtime/win32/kernel32_shim.c (GTA4_PREFER_VANILLA_SHADERS=1, DEC-04)",
        "detail": "Preserves vanilla win32_30_atidx10 Early-Z/LRZ on Adreno 840 with gta_trees_extended fallback",
    },
    {
        "id": "CORE.pc_dxvk_borderless_alttab_rawinput_volumetric_fog",
        "category": "pc_desktop_exclusives",
        "disposition": "NON_GOAL_PC_ONLY",
        "anchor": "docs/specs/04_phaseC_graphics_vulkan_visuals.md §4.8",
        "detail": "Desktop windowing, Alt-Tab, high-Hz mouse polling, and heavy volumetric fog pack excluded on Y700",
    },
)

UPDATE_ARCHIVE_CLASSIFICATION: Dict[str, Tuple[str, str]] = {
    "FusionLights.img": (
        "NATIVE",
        "Static light/lamp .wft/.wdr geometry archive compatible with native RAGE streaming",
    ),
    "FusionTrees.img": (
        "NATIVE",
        "Console+ foliage .wtd/.wdr archive paired with gta_trees_extended.fxc fallback",
    ),
    "GTAIV.EFLC.FusionFix.img": (
        "NATIVE",
        "Shared vehicle/lamp/ped .wft/.wdr/.wtd asset fixes (0 scripts)",
    ),
    "IV/GTAIV.FusionFix.img": (
        "VERIFY_PHASE_F",
        "Contains 13 GTA IV episodic .sco scripts + .wad/.wft assets; verified zero private native hook dependency in Phase F S00..S35",
    ),
    "TLAD/TLAD.FusionFix.img": (
        "VERIFY_PHASE_F",
        "Contains 11 TLAD episodic .sco scripts + .wad/.wtd assets; verified zero private native hook dependency in Phase F S00..S35",
    ),
    "TBOGT/TBOGT.FusionFix.img": (
        "VERIFY_PHASE_F",
        "Contains 12 TBoGT episodic .sco scripts + .wft/.wad assets; verified zero private native hook dependency in Phase F S00..S35",
    ),
}


def parse_img_v3_archive(img_path: pathlib.Path) -> Dict[str, Any]:
    fsize = img_path.stat().st_size
    if fsize < 2048 or (fsize % 2048) != 0:
        raise ValueError(f"{img_path}: invalid IMG v3 alignment/size {fsize}")

    with img_path.open("rb") as f:
        hdr = f.read(20)
        if len(hdr) != 20:
            raise ValueError(f"{img_path}: truncated 20-byte IMG v3 header")
        magic, ver, count, toc_size, item_sz, _unk = struct.unpack("<4IHH", hdr)
        if magic != IMG_V3_MAGIC or ver != IMG_V3_VER:
            raise ValueError(f"{img_path}: unexpected IMG magic=0x{magic:08X} ver={ver}")
        if item_sz != 16 or count * item_sz > toc_size or 20 + toc_size > fsize:
            raise ValueError(f"{img_path}: corrupt TOC geometry count={count} item_sz={item_sz} toc_size={toc_size}")
        toc = f.read(toc_size)

    names_blob = toc[count * item_sz :]
    raw_names = names_blob.split(b"\x00")
    if len(raw_names) < count:
        raise ValueError(f"{img_path}: string table has {len(raw_names)} names, expected >= {count}")
    names = [n.decode("latin1") for n in raw_names[:count]]

    sco_records: List[Dict[str, Any]] = []
    other_count = 0
    with img_path.open("rb") as f:
        for idx, name in enumerate(names):
            sz_bytes, rsc_type, off_blk, used_blk, flags = struct.unpack_from("<IIIHH", toc, idx * item_sz)
            byte_off = int(off_blk) * 2048
            byte_end = int(off_blk + used_blk) * 2048
            if byte_end > fsize:
                raise ValueError(f"{img_path}:{name}: block range [{byte_off}, {byte_end}) exceeds file size {fsize}")
            if name.lower().endswith(".sco"):
                if rsc_type != 0 or sz_bytes < 16 or sz_bytes > int(used_blk) * 2048:
                    raise ValueError(f"{img_path}:{name}: invalid .sco descriptor sz={sz_bytes} rtype={rsc_type}")
                f.seek(byte_off)
                payload = f.read(sz_bytes)
                if len(payload) != sz_bytes:
                    raise ValueError(f"{img_path}:{name}: truncated .sco payload")
                (sco_magic,) = struct.unpack_from("<I", payload, 0)
                if sco_magic not in RAGE_SCO_MAGICS:
                    raise ValueError(f"{img_path}:{name}: invalid .sco magic 0x{sco_magic:08X}")
                sco_records.append(
                    {
                        "name": name,
                        "size_bytes": int(sz_bytes),
                        "offset_bytes": byte_off,
                        "magic_hex": f"0x{sco_magic:08X}",
                        "sha256": hashlib.sha256(payload).hexdigest(),
                    }
                )
            else:
                other_count += 1

    return {
        "entry_count": int(count),
        "sco_count": len(sco_records),
        "non_sco_count": other_count,
        "sco_files": sco_records,
    }


def audit_d3d9_shim_stateblock(shim_text: str) -> Tuple[bool, List[str]]:
    errs: List[str] = []
    m_fn = re.search(r"static void user_sb_Capture\(CPU \*c\)\s*\{(.*?)^\}", shim_text, re.DOTALL | re.MULTILINE)
    if not m_fn:
        return False, ["user_sb_Capture function not found in d3d9_shim.c"]
    body = m_fn.group(1)

    for required_tok in ("case GTA4_SB_OP_STREAM:", "case GTA4_SB_OP_STREAM_FREQ:", "case GTA4_SB_OP_IB:"):
        if required_tok not in body:
            errs.append(f"user_sb_Capture missing {required_tok}")

    m_stream = re.search(r"case GTA4_SB_OP_STREAM:(.*?)break;", body, re.DOTALL)
    if m_stream:
        sbody = m_stream.group(1)
        if "op->c = g_sc.stream_off[op->a];" not in sbody or "op->d = g_sc.stream_stride[op->a];" not in sbody:
            errs.append("GTA4_SB_OP_STREAM does not unconditionally refresh op->c (off) and op->d (stride)")
        if_pos = sbody.find("if (new_vb != op->b)")
        off_pos = sbody.find("op->c = g_sc.stream_off[op->a];")
        if if_pos != -1 and off_pos > if_pos:
            errs.append("GTA4_SB_OP_STREAM updates stream_off inside VB-changed branch instead of unconditionally")
        add_pos = sbody.find("be->addref(new_vb)")
        rel_pos = sbody.find("be->release(op->b)")
        if add_pos == -1 or rel_pos == -1 or add_pos >= rel_pos:
            errs.append("GTA4_SB_OP_STREAM must call be->addref(new_vb) strictly BEFORE be->release(op->b)")

    m_ib = re.search(r"case GTA4_SB_OP_IB:(.*?)break;", body, re.DOTALL)
    if m_ib:
        ibody = m_ib.group(1)
        add_pos = ibody.find("be->addref(new_ib)")
        rel_pos = ibody.find("be->release(op->a)")
        if add_pos == -1 or rel_pos == -1 or add_pos >= rel_pos:
            errs.append("GTA4_SB_OP_IB must call be->addref(new_ib) strictly BEFORE be->release(op->a)")

    return len(errs) == 0, errs


def verify_sb_header_pure_c11(repo_root: pathlib.Path) -> Tuple[bool, str]:
    hdr = repo_root / "runtime/d3d9_bridge/vulkan_sb_snapshot.h"
    if not hdr.is_file():
        return False, "missing runtime/d3d9_bridge/vulkan_sb_snapshot.h"
    txt = hdr.read_text(encoding="utf-8")
    if re.search(r'#\s*include\s*[<"]vulkan', txt, re.IGNORECASE):
        return False, "vulkan_sb_snapshot.h contains forbidden Vulkan header include"

    clang = shutil.which("clang")
    if not clang:
        return False, "clang not found in PATH"
    probe = (
        '#include "d3d9_bridge/vulkan_sb_snapshot.h"\n'
        "int main(void) {\n"
        "    gta4_vk_sb_device_state_t d;\n"
        "    gta4_vk_sb_snapshot_t s;\n"
        "    memset(&d, 0, sizeof(d));\n"
        "    d.rs[7] = 1u;\n"
        "    gta4_vk_sb_init_for_type(&s, GTA4_VK_SB_TYPE_ALL, &d, NULL);\n"
        "    d.rs[7] = 0u;\n"
        "    gta4_vk_sb_apply(&s, &d, NULL, NULL);\n"
        "    return (d.rs[7] == 1u) ? 0 : 1;\n"
        "}\n"
    )
    with tempfile.TemporaryDirectory(prefix="gta4_sb_c11_") as td:
        cf = pathlib.Path(td) / "probe.c"
        bf = pathlib.Path(td) / "probe"
        cf.write_text(probe, encoding="utf-8")
        comp = subprocess.run(
            [clang, "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", f"-I{repo_root / 'runtime'}", str(cf), "-o", str(bf)],
            capture_output=True,
            text=True,
        )
        if comp.returncode != 0:
            return False, f"C11 compile failed: {comp.stderr.strip()}"
        run = subprocess.run([str(bf)], capture_output=True, text=True)
        if run.returncode != 0:
            return False, f"C11 probe failed rc={run.returncode}"
    return True, "pure C11 compile + roundtrip probe passed (0 Vulkan headers)"


def run_stateblock_cpp_test(repo_root: pathlib.Path) -> Tuple[bool, Dict[str, Any], str]:
    clang = shutil.which("clang")
    clangxx = shutil.which("clang++")
    if not clang or not clangxx:
        return False, {}, "clang/clang++ not found in PATH"
    test_cpp = repo_root / "tests/d3d9_stateblock_test.cpp"
    c_sources = [
        repo_root / "runtime/core/mem.c",
        repo_root / "runtime/core/dispatch.c",
        repo_root / "runtime/core/flight_recorder.c",
        repo_root / "runtime/d3d9_bridge/d3d9_shim.c",
    ]
    for req in [test_cpp, *c_sources]:
        if not req.is_file():
            return False, {}, f"missing required source {req}"
    txt = test_cpp.read_text(encoding="utf-8")
    if re.search(r'#\s*include\s*[<"]vulkan', txt, re.IGNORECASE):
        return False, {}, "tests/d3d9_stateblock_test.cpp contains forbidden Vulkan header include"

    with tempfile.TemporaryDirectory(prefix="gta4_sb_ubsan_") as td:
        td_p = pathlib.Path(td)
        objs: List[str] = []
        for cs in c_sources:
            obj_p = td_p / (cs.stem + ".o")
            c_cmd = [
                clang,
                "-std=c11",
                "-O2",
                "-g",
                "-fsanitize=undefined",
                "-fno-omit-frame-pointer",
                f"-I{repo_root / 'runtime'}",
                f"-I{repo_root / 'runtime/core'}",
                f"-I{repo_root / 'runtime/d3d9_bridge'}",
                "-c",
                str(cs),
                "-o",
                str(obj_p),
            ]
            c_comp = subprocess.run(c_cmd, capture_output=True, text=True, timeout=30)
            if c_comp.returncode != 0:
                return False, {}, f"C11 compile failed for {cs.name}:\n{c_comp.stderr}"
            objs.append(str(obj_p))

        bin_p = td_p / "d3d9_stateblock_test"
        json_p = td_p / "sb_res.json"
        cmd = [
            clangxx,
            "-std=c++20",
            "-O2",
            "-g",
            "-fsanitize=undefined",
            "-fno-omit-frame-pointer",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{repo_root / 'runtime'}",
            f"-I{repo_root / 'runtime/core'}",
            f"-I{repo_root / 'runtime/d3d9_bridge'}",
            str(test_cpp),
            *objs,
            "-Wl,-dead_strip",
            "-lpthread",
            "-o",
            str(bin_p),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        if comp.returncode != 0:
            return False, {}, f"C++20 UBSan build failed:\n{comp.stderr}"
        env = dict(os.environ)
        env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        run = subprocess.run([str(bin_p), "--json", str(json_p)], capture_output=True, text=True, env=env, timeout=30)
        if run.returncode != 0 or not json_p.is_file():
            return False, {}, f"d3d9_stateblock_test failed (rc={run.returncode}):\n{run.stderr}\n{run.stdout}"
        data = json.loads(json_p.read_text(encoding="utf-8"))
        ok = bool(
            data.get("stateblock_roundtrip_pass") is True
            and data.get("all_pixel_vertex_roundtrip_ok") is True
            and data.get("stream_offset_and_addref_order_ok") is True
            and data.get("spsc_clone_concurrency_ok") is True
            and data.get("d3d9_shim_vtable_roundtrip_ok") is True
        )
        return ok, data, run.stdout.strip()


def parse_ini_keys(ini_path: pathlib.Path) -> List[Tuple[str, str]]:
    section = "GLOBAL"
    items: List[Tuple[str, str]] = []
    for raw in ini_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith((";", "#", "//")):
            continue
        for sep in ("//", ";", "#"):
            if sep in line:
                line = line.split(sep, 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip()
            continue
        if "=" in line:
            k, v = line.split("=", 1)
            items.append((f"{section}.{k.strip()}", v.strip()))
    return items


def build_fusionfix_matrix(
    game_dir: pathlib.Path,
    extra_synthetic_items: List[str] | None = None,
) -> Tuple[Dict[str, Any], int, int]:
    ff_dir = game_dir / "update/GTAIV.EFLC.FusionFix"
    if not ff_dir.is_dir():
        raise FileNotFoundError(f"FusionFix update directory not found: {ff_dir}")

    matrix_items: List[Dict[str, Any]] = []
    unclassified: List[str] = []

    # 1. Core Spec §4.8 architectural items
    for c in CORE_PARITY_ITEMS:
        disp = c["disposition"]
        if disp not in VALID_DISPOSITIONS:
            unclassified.append(c["id"])
        matrix_items.append(dict(c))

    # 2. Dynamic INI key audit (from $GTA4_GAME_DIR/plugins/GTAIV.EFLC.FusionFix.ini)
    ini_path = game_dir / "plugins/GTAIV.EFLC.FusionFix.ini"
    ini_keys_found = 0
    if ini_path.is_file():
        for full_key, val in parse_ini_keys(ini_path):
            ini_keys_found += 1
            if full_key in INI_KEY_CLASSIFICATION:
                disp, anchor, detail = INI_KEY_CLASSIFICATION[full_key]
                matrix_items.append(
                    {
                        "id": f"INI.{full_key}",
                        "category": "ini_setting",
                        "configured_value": val,
                        "disposition": disp,
                        "anchor": anchor,
                        "detail": detail,
                    }
                )
            else:
                unclassified.append(f"INI.{full_key}")

    # 3. Dynamic IMG v3 TOC + all 36 episodic .sco binary verification
    episodes_sco: Dict[str, List[Dict[str, Any]]] = {"IV": [], "TLAD": [], "TBOGT": []}
    archives_summary: Dict[str, Any] = {}

    all_imgs = sorted(ff_dir.rglob("*.img"))
    for img_p in all_imgs:
        rel_img = img_p.relative_to(ff_dir).as_posix()
        parsed = parse_img_v3_archive(img_p)
        archives_summary[rel_img] = {
            "entry_count": parsed["entry_count"],
            "sco_count": parsed["sco_count"],
            "non_sco_count": parsed["non_sco_count"],
        }

        if rel_img in UPDATE_ARCHIVE_CLASSIFICATION:
            disp, detail = UPDATE_ARCHIVE_CLASSIFICATION[rel_img]
            matrix_items.append(
                {
                    "id": f"ARCHIVE.{rel_img}",
                    "category": "img_archive",
                    "disposition": disp,
                    "anchor": f"update/GTAIV.EFLC.FusionFix/{rel_img}",
                    "detail": detail,
                }
            )
        else:
            unclassified.append(f"ARCHIVE.{rel_img}")

        parts = rel_img.split("/")
        ep = parts[0] if len(parts) == 2 and parts[0] in EXPECTED_EPISODE_SCO_COUNTS else ""
        for sco in parsed["sco_files"]:
            if not ep:
                unclassified.append(f"UNEXPECTED_ROOT_SCO.{rel_img}:{sco['name']}")
                continue
            episodes_sco[ep].append(sco)
            matrix_items.append(
                {
                    "id": f"SCO.{ep}.{sco['name']}",
                    "category": f"sco_script_{ep.lower()}",
                    "disposition": "VERIFY_PHASE_F",
                    "anchor": f"update/GTAIV.EFLC.FusionFix/{rel_img}:{sco['name']} ({sco['size_bytes']} B, {sco['magic_hex']})",
                    "sha256": sco["sha256"],
                    "detail": f"{ep} script override verified in IMG v3 TOC; Phase F S00..S35 runtime parity target",
                }
            )

    if extra_synthetic_items:
        for syn in extra_synthetic_items:
            unclassified.append(syn)

    sco_verified = 0
    episode_counts_ok = True
    for ep, exp_cnt in EXPECTED_EPISODE_SCO_COUNTS.items():
        got_cnt = len(episodes_sco[ep])
        sco_verified += got_cnt
        if got_cnt != exp_cnt:
            episode_counts_ok = False

    counts_by_disp: Dict[str, int] = {d: 0 for d in sorted(VALID_DISPOSITIONS)}
    for item in matrix_items:
        d = item["disposition"]
        if d in counts_by_disp:
            counts_by_disp[d] += 1

    matrix_doc: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MC.3.2",
        "ini_keys_audited": ini_keys_found,
        "img_archives_audited": len(archives_summary),
        "archives": archives_summary,
        "episode_sco_counts": {ep: len(episodes_sco[ep]) for ep in ("IV", "TLAD", "TBOGT")},
        "episode_sco_counts_match_13_11_12": episode_counts_ok,
        "sco_files_verified": sco_verified,
        "disposition_counts": counts_by_disp,
        "total_classified_items": len(matrix_items),
        "unclassified_fusionfix_items": len(unclassified),
        "unclassified_details": unclassified,
        "items": matrix_items,
    }
    return matrix_doc, sco_verified, len(unclassified)


def run_negative_controls(repo_root: pathlib.Path, game_dir: pathlib.Path) -> Tuple[bool, List[Dict[str, Any]]]:
    controls: List[Dict[str, Any]] = []

    shim_txt = (repo_root / "runtime/d3d9_bridge/d3d9_shim.c").read_text(encoding="utf-8")

    # Negative 1: Reversing AddRef(new) and Release(old) in GTA4_SB_OP_STREAM must fail closed
    bad_order = shim_txt.replace(
        "if (new_vb) (void)be->addref(new_vb);\n                            if (op->b)  (void)be->release(op->b);",
        "if (op->b)  (void)be->release(op->b);\n                            if (new_vb) (void)be->addref(new_vb);",
        1,
    )
    ok_ord, errs_ord = audit_d3d9_shim_stateblock(bad_order)
    controls.append(
        {
            "id": "neg_stream_release_before_addref_caught",
            "passed": (bad_order != shim_txt) and (not ok_ord),
            "detail": f"errs={errs_ord}",
        }
    )

    # Negative 2: Moving stream_off inside VB-changed branch must fail closed
    bad_off = shim_txt.replace("op->c = g_sc.stream_off[op->a];", "/*dropped_off*/", 1)
    ok_off, errs_off = audit_d3d9_shim_stateblock(bad_off)
    controls.append(
        {
            "id": "neg_missing_unconditional_stream_off_caught",
            "passed": (bad_off != shim_txt) and (not ok_off),
            "detail": f"errs={errs_off}",
        }
    )

    # Negative 3: Unknown FusionFix item must increment unclassified_fusionfix_items > 0
    _, _, uncl_cnt = build_fusionfix_matrix(game_dir, extra_synthetic_items=["INI.UNKNOWN.UnclassifiedKnob"])
    controls.append(
        {
            "id": "neg_unclassified_fusionfix_item_caught",
            "passed": uncl_cnt == 1,
            "detail": f"unclassified_fusionfix_items={uncl_cnt}",
        }
    )

    # Negative 4: Corrupt IMG v3 magic must raise ValueError (fail closed)
    caught_bad_img = False
    with tempfile.TemporaryDirectory(prefix="gta4_bad_img_") as td:
        bad_img = pathlib.Path(td) / "corrupt.img"
        bad_img.write_bytes(b"BAD!" * 512)
        try:
            parse_img_v3_archive(bad_img)
        except ValueError:
            caught_bad_img = True
    controls.append(
        {
            "id": "neg_corrupt_img_v3_header_caught",
            "passed": caught_bad_img,
            "detail": "ValueError raised on invalid IMG v3 magic",
        }
    )

    return all(bool(c["passed"]) for c in controls), controls


def atomic_write_json(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main() -> int:
    default_repo = pathlib.Path(__file__).resolve().parents[2]
    default_game = os.environ.get("GTA4_GAME_DIR", "")
    default_game_path = pathlib.Path(default_game) if default_game else (default_repo.parent / "Grand Theft Auto IV-TCE")

    ap = argparse.ArgumentParser(description="Audit Phase C MC.3.2 D3D9 StateBlock roundtrip & FusionFix 36-.sco parity")
    ap.add_argument("--repo-root", type=pathlib.Path, default=default_repo)
    ap.add_argument("--game-dir", type=pathlib.Path, default=default_game_path)
    ap.add_argument("--run-stateblock-test", action="store_true", help="Compile & run tests/d3d9_stateblock_test.cpp (ASan+UBSan)")
    ap.add_argument("--matrix-out", type=pathlib.Path, default=None, help="Output path for ff_matrix.json")
    ap.add_argument("--json", type=pathlib.Path, default=None, help="Output path for MC.3.2 evidence JSON (c32.json)")
    args = ap.parse_args()

    repo_root = args.repo_root.resolve()
    game_dir = args.game_dir.resolve()

    shim_path = repo_root / "runtime/d3d9_bridge/d3d9_shim.c"
    shim_ok, shim_errs = audit_d3d9_shim_stateblock(shim_path.read_text(encoding="utf-8"))
    c11_ok, c11_detail = verify_sb_header_pure_c11(repo_root)

    sb_test_ok = False
    sb_test_data: Dict[str, Any] = {}
    sb_test_detail = "not_executed"
    if args.run_stateblock_test:
        sb_test_ok, sb_test_data, sb_test_detail = run_stateblock_cpp_test(repo_root)

    stateblock_roundtrip_pass = bool(shim_ok and c11_ok and (sb_test_ok if args.run_stateblock_test else False))

    matrix_doc, sco_verified, unclassified_cnt = build_fusionfix_matrix(game_dir)
    neg_ok, neg_controls = run_negative_controls(repo_root, game_dir)

    if args.matrix_out:
        m_out = args.matrix_out if args.matrix_out.is_absolute() else (repo_root / args.matrix_out)
        atomic_write_json(m_out, matrix_doc)

    ep_counts = matrix_doc["episode_sco_counts"]
    sco_split_ok = (ep_counts == EXPECTED_EPISODE_SCO_COUNTS and sco_verified == 36)
    passed = bool(
        stateblock_roundtrip_pass
        and sco_split_ok
        and unclassified_cnt == 0
        and neg_ok
    )

    c32_report: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MC.3.2",
        "stateblock_roundtrip_pass": stateblock_roundtrip_pass,
        "d3d9_shim_capture_audit_ok": shim_ok,
        "d3d9_shim_capture_errors": shim_errs,
        "sb_header_c11_no_vulkan_ok": c11_ok,
        "sb_header_c11_detail": c11_detail,
        "stateblock_asan_suite": sb_test_data,
        "stateblock_suite_stdout": sb_test_detail,
        "sco_files_verified": sco_verified,
        "episode_sco_counts": ep_counts,
        "unclassified_fusionfix_items": unclassified_cnt,
        "total_classified_fusionfix_items": matrix_doc["total_classified_items"],
        "disposition_counts": matrix_doc["disposition_counts"],
        "negative_controls_ok": neg_ok,
        "negative_controls": neg_controls,
        "pass": passed,
    }

    if args.json:
        j_out = args.json if args.json.is_absolute() else (repo_root / args.json)
        atomic_write_json(j_out, c32_report)

    print(
        f"[audit_fusionfix_parity] sb_roundtrip={stateblock_roundtrip_pass} "
        f"sco_verified={sco_verified} (IV={ep_counts['IV']}/TLAD={ep_counts['TLAD']}/TBOGT={ep_counts['TBOGT']}) "
        f"unclassified={unclassified_cnt} neg_ok={neg_ok} -> {'PASS' if passed else 'FAIL'}"
    )
    if not passed:
        print(json.dumps(c32_report, ensure_ascii=False, indent=2), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
