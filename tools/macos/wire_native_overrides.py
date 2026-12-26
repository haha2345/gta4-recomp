#!/usr/bin/env python3
"""
Idempotently wire ARM64 NEON / native C++ hotspot overrides and clean hooks into:
  - tools/lift/gta4_lift.py (NATIVE_DIRECT_OVERRIDES)
  - generated/chunks/gta4_lifted_decls.h
  - generated/chunks/gta4_lifted_table.c
  - affected generated/chunks/gta4_chunk_*.c (L_XXXXXXXX_orig + bridge + same/cross-TU calls)

Does NOT modify CMakeLists.txt or native_overrides.h.
Safe to run multiple times (never produces L_XXXXXXXX_orig_orig).
"""

from __future__ import annotations

import glob
import re
import sys
from pathlib import Path

# 20 Priority 4A ARM64 NEON / native C++ hotspot overrides
PRIORITY_4A_OVERRIDES: list[tuple[int, str]] = [
    (0x00DD4C50, "gta4_native_grc_portal_frustum_cull"),
    (0x00DF6BE0, "gta4_native_cr_skel_update_world_mats"),
    (0x00F95C10, "gta4_native_Matrix34_RotateAxis"),
    (0x00FC7870, "gta4_native_cr_anim_blend_dispatch"),
    (0x00FCAFD0, "gta4_native_cr_anim_eval_vec4"),
    (0x00FCB8B0, "gta4_native_cr_anim_sibling_eval_a"),
    (0x00FD5180, "gta4_native_cr_anim_eval_bone_pose"),
    (0x00FD6E50, "gta4_native_cr_anim_sibling_eval_b"),
    (0x01184450, "gta4_native_bt_sap_sweep_insert"),
    (0x01212AC0, "gta4_native_aud_biquad4_svf"),
    (0x0121FC40, "gta4_native_aud_voice_combine_params"),
    (0x01228280, "gta4_native_aud_category_tree_walk"),
    (0x01236EB0, "gta4_native_aud_dir_atten_5ch"),
    (0x012402B0, "gta4_native_aud_spatial_doppler_gain"),
    (0x01241830, "gta4_native_aud_biquad_bank_ftz"),
    (0x01241F50, "gta4_native_aud_fir8_delay_mix"),
    (0x01483640, "gta4_native_bvh_collect_aabb_leaves"),
    (0x01492D30, "gta4_native_vis_obb_hull_cull"),
    (0x014E58E0, "gta4_native_ph_bucket_weight_norm"),
    (0x01583280, "gta4_native_skel_bone_slerp_xform"),
]

# 11 overrides converted from linker -Wl,--wrap=L_XXXXXXXX to source-level clean hooks
# (so same-TU direct calls such as 059:L_012E3A90, 103:L_012E2080, 132:L_01352710 are intercepted)
UNWRAPPED_DIRECT_OVERRIDES: list[tuple[int, str]] = [
    (0x00FCAA40, "gta4_native_vec4_bitwise_select"),
    (0x01028950, "gta4_native_bitpack_read_field"),
    (0x010BFF30, "gta4_native_dequant_s16x3_vertex"),
    (0x010C2B60, "gta4_native_slot_table64_lookup_or_insert"),
    (0x012096C0, "gta4_native_ring_slot_advance_or10"),
    (0x01213BD0, "gta4_native_aud_pcm16_to_f32"),
    (0x01227440, "gta4_native_aud_ima_adpcm_decode"),
    (0x012E2080, "gta4_hook_creplay_set_enabled"),
    (0x012E3A90, "gta4_hook_creplay_init"),
    (0x01352710, "gta4_native_pool_find_by_key8"),
    (0x0147E600, "gta4_native_timecycle_calc_alpha"),
]

# Milestone 1: CRenderPhase, grcViewport, Shadow, Reflection & UI-phase hooks (15 functions)
M1_HOOK_OVERRIDES: list[tuple[int, str]] = [
    (0x00DC0BF0, "gta4_hook_grc_viewport_set_current"),
    (0x01268F70, "gta4_ui_phase_CRenderPhaseHudOverlay"),
    (0x012B5290, "gta4_hook_shadow_night_gate"),
    (0x012B8AC0, "gta4_hook_rp_cascade_build"),
    (0x012BBB50, "gta4_hook_shadow_cascade_bounds"),
    (0x012BD2D0, "gta4_hook_shadow_cascade_res"),
    (0x012BE2A0, "gta4_hook_rp_cascade_render"),
    (0x01491AB0, "gta4_ui_phase_PreRenderViewport"),
    (0x014E9420, "gta4_hook_refl_rt_dim_b"),
    (0x014E9690, "gta4_hook_refl_rt_dim_a"),
    (0x016E18D0, "gta4_hook_rp_reflection"),
    (0x016F8730, "gta4_hook_rp_deferred_lights"),
    (0x016F8BC0, "gta4_hook_rp_deferred_tail"),
    (0x01706C10, "gta4_hook_rp_water_refl"),
    (0x01707130, "gta4_hook_rp_water_surf"),
]
M2_HOOK_OVERRIDES: list[tuple[int, str]] = [
    (0x00F3DB20, "gta4_hook_suppress_pc_cursor"),
]
# Milestone 3: Cluster A (Visibility/LOD) + Cluster B (Physics/x87) + Cluster C (Audio) (25 functions)
M3_NEON_OVERRIDES: list[tuple[int, str]] = [
    # Cluster A: World Scene Visibility / Sector-Portal / Entity LOD Culling (13)
    (0x013C2530, "gta4_native_vis_entity_flags_check"),
    (0x0146BA40, "gta4_native_vis_lod_hierarchy_select"),
    (0x014743A0, "gta4_native_vis_aabb_dist_lod"),
    (0x01475CB0, "gta4_native_vis_frustum_test_a"),
    (0x01475D70, "gta4_native_vis_frustum_test_b"),
    (0x014767A0, "gta4_native_vis_interior_room_scan"),
    (0x014777F0, "gta4_native_vis_portal_clip_poly"),
    (0x01477990, "gta4_native_vis_sector_portal_traverse"),
    (0x01478680, "gta4_native_vis_entity_batch_cull"),
    (0x01479260, "gta4_native_vis_render_list_emit_a"),
    (0x01479400, "gta4_native_vis_render_list_emit_b"),
    (0x014934E0, "gta4_native_vis_occluder_hull_build"),
    (0x01493D30, "gta4_native_vis_occluder_quad_test"),
    # Cluster B: Physics Narrowphase, Support Reduction & x87 Soft-Stack Elimination (6)
    (0x00D9E020, "gta4_native_rage_sqrt_fpu"),
    (0x00D9E1A0, "gta4_native_rage_vec3_dot_fpu"),
    (0x0101FE90, "gta4_native_ph_narrowphase_a"),
    (0x01153270, "gta4_native_ph_support_point_reduce"),
    (0x01199040, "gta4_native_ph_contact_manifold_gen"),
    (0x01617B00, "gta4_native_ph_convex_clip_step"),
    # Cluster C: RAGE audEngine 3D Audio Spatial Attenuation & Mixer State Machine (6)
    (0x011FD0A0, "gta4_native_aud_controller_tick"),
    (0x0121B280, "gta4_native_aud_buffer_resample_mix"),
    (0x01225A00, "gta4_native_aud_env_reverb_eval"),
    (0x0123DB80, "gta4_native_aud_voice_update_3d"),
    (0x0123F600, "gta4_native_aud_spatial_attenuate_mix"),
    (0x01242A50, "gta4_native_aud_mixer_frame_step"),
]

OVERRIDES: list[tuple[int, str]] = (
    PRIORITY_4A_OVERRIDES
    + UNWRAPPED_DIRECT_OVERRIDES
    + M1_HOOK_OVERRIDES
    + M2_HOOK_OVERRIDES
    + M3_NEON_OVERRIDES
)


def detect_newline(data: bytes) -> str:
    return "\r\n" if b"\r\n" in data else "\n"


def read_text_preserve_nl(path: Path) -> tuple[str, str]:
    raw = path.read_bytes()
    nl = detect_newline(raw)
    text = raw.decode("utf-8").replace("\r\n", "\n")
    return text, nl


def write_if_changed(path: Path, new_text: str, nl: str) -> bool:
    out_text = new_text.replace("\n", nl) if nl != "\n" else new_text
    out_bytes = out_text.encode("utf-8")
    if path.exists() and path.read_bytes() == out_bytes:
        return False
    path.write_bytes(out_bytes)
    return True


def update_gta4_lift(path: Path) -> bool:
    text, nl = read_text_preserve_nl(path)
    m = re.search(
        r"(NATIVE_DIRECT_OVERRIDES\s*=\s*\{\n)(.*?)(\n\})",
        text,
        flags=re.DOTALL,
    )
    if not m:
        raise RuntimeError(f"Could not find NATIVE_DIRECT_OVERRIDES dict in {path}")

    body = m.group(2)
    existing_vas: set[int] = set()
    for va_hex in re.findall(r"0x([0-9A-Fa-f]+)\s*:", body):
        existing_vas.add(int(va_hex, 16))

    missing = [(va, fn) for va, fn in OVERRIDES if va not in existing_vas]
    if not missing:
        return False

    addition_lines = [f'    0x{va:08X}: "{fn}",' for va, fn in missing]
    new_body = body.rstrip() + "\n" + "\n".join(addition_lines)
    new_text = text[: m.start(2)] + new_body + text[m.end(2) :]
    return write_if_changed(path, new_text, nl)


def update_lifted_decls(path: Path) -> bool:
    text, nl = read_text_preserve_nl(path)
    lines = text.split("\n")

    # Find the boundary right before the first `extern void L_<8hex>(CPU *c);`
    insert_idx = None
    for idx, line in enumerate(lines):
        if re.match(r"^extern void L_[0-9A-Fa-f]{8}\(CPU \*c\);$", line):
            insert_idx = idx
            break
    if insert_idx is None:
        raise RuntimeError(f"Could not find lifted function declarations in {path}")

    existing = set(lines)
    to_add: list[str] = []
    for va, fn in OVERRIDES:
        decl_fn = f"extern void {fn}(CPU *c);"
        decl_orig = f"extern void L_{va:08X}_orig(CPU *c);"
        if decl_fn not in existing:
            to_add.append(decl_fn)
            existing.add(decl_fn)
        if decl_orig not in existing:
            to_add.append(decl_orig)
            existing.add(decl_orig)

    if not to_add:
        return False

    # Insert before the blank line preceding `extern void L_00D91000(CPU *c);`
    pos = insert_idx
    while pos > 0 and lines[pos - 1] == "":
        pos -= 1
    new_lines = lines[:pos] + to_add + lines[pos:]
    return write_if_changed(path, "\n".join(new_lines), nl)


def update_lifted_table(path: Path) -> bool:
    text, nl = read_text_preserve_nl(path)
    lines = text.split("\n")

    typedef_idx = None
    for idx, line in enumerate(lines):
        if line.startswith("typedef struct {"):
            typedef_idx = idx
            break
    if typedef_idx is None:
        raise RuntimeError(f"Could not find typedef struct in {path}")

    existing = set(lines)
    to_add: list[str] = []
    for va, fn in OVERRIDES:
        weak_line = f"__attribute__((weak)) void {fn}(CPU *c) {{ L_{va:08X}_orig(c); }}"
        if weak_line not in existing:
            to_add.append(weak_line)
            existing.add(weak_line)

    if not to_add:
        return False

    pos = typedef_idx
    while pos > 0 and lines[pos - 1] == "":
        pos -= 1
    new_lines = lines[:pos] + to_add + lines[pos:]
    return write_if_changed(path, "\n".join(new_lines), nl)


def find_matching_brace(text: str, brace_start: int) -> int:
    """Find the matching '}' for '{' at brace_start, skipping C comments and string/char literals."""
    depth = 0
    i = brace_start
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n:
            nxt = text[i + 1]
            if nxt == "*":
                end = text.find("*/", i + 2)
                if end < 0:
                    break
                i = end + 2
                continue
            if nxt == "/":
                end = text.find("\n", i + 2)
                if end < 0:
                    break
                i = end + 1
                continue
        elif ch == '"' or ch == "'":
            quote = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def wrap_function_definitions(text: str, existing_orig_vas: set[int]) -> str:
    """Wrap each target L_XXXXXXXX into L_XXXXXXXX_orig + bridge L_XXXXXXXX if not already wrapped."""
    for va, fn in OVERRIDES:
        orig_name = f"L_{va:08X}_orig"
        # Skip if L_XXXXXXXX_orig is already defined in this file or any other chunk.
        if va in existing_orig_vas or re.search(rf"\bvoid\s+{orig_name}\s*\(", text):
            continue

        sig_pat = re.compile(rf"^(void\s+L_{va:08X})(\(CPU\s*\*\s*(?:__restrict\s+)?c\)\s*\n\{{)", re.MULTILINE)
        m = sig_pat.search(text)
        if not m:
            continue

        brace_start = m.end(2) - 1
        brace_end = find_matching_brace(text, brace_start)
        if brace_end < 0:
            raise RuntimeError(f"Unbalanced braces while wrapping L_{va:08X}")

        # Never wrap an existing 1-line bridge stub (e.g. generated in gta4_chunk_255.c).
        body = text[brace_start + 1 : brace_end].strip()
        if body == f"{fn}(c);":
            continue

        bridge = f"\nvoid L_{va:08X}(CPU * __restrict c)\n{{\n    {fn}(c);\n}}"
        text = (
            text[: m.start(1)]
            + f"void {orig_name}"
            + text[m.end(1) : brace_end + 1]
            + bridge
            + text[brace_end + 1 :]
        )
        existing_orig_vas.add(va)
    return text


def rewrite_direct_calls(text: str) -> str:
    """Rewrite direct calls L_XXXXXXXX(c) and dispatch*(c, 0xXXXXXXXX) to wrapper(c)."""
    for va, fn in OVERRIDES:
        # Match standalone calls L_XXXXXXXX(c) (never L_XXXXXXXX_orig(c) or declarations).
        call_pat = re.compile(rf"(?<![A-Za-z0-9_])L_{va:08X}\(\s*c\s*\)")
        text = call_pat.sub(f"{fn}(c)", text)

        # Match dispatch(c, 0xXXXXXXXXu?) or dispatch_jmp(c, 0xXXXXXXXXu?).
        disp_pat = re.compile(
            rf"\bdispatch(?:_jmp)?\(\s*c\s*,\s*0x0*{va:X}u?\s*\)",
            re.IGNORECASE,
        )
        text = disp_pat.sub(f"{fn}(c)", text)
    return text


def main() -> int:
    repo_root = Path(__file__).resolve().parents[2]
    lift_py = repo_root / "tools" / "lift" / "gta4_lift.py"
    decls_h = repo_root / "generated" / "chunks" / "gta4_lifted_decls.h"
    table_c = repo_root / "generated" / "chunks" / "gta4_lifted_table.c"
    chunk_paths = sorted(Path(p) for p in glob.glob(str(repo_root / "generated" / "chunks" / "gta4_chunk_*.c")))

    if not lift_py.exists() or not decls_h.exists() or not table_c.exists():
        print("ERROR: Missing expected lift/generated files under", repo_root, file=sys.stderr)
        return 1

    # Quick prefilter regex so we skip unrelated chunks without rewriting or touching mtimes.
    quick_va_re = re.compile(
        "|".join(
            [f"L_{va:08X}" for va, _ in OVERRIDES]
            + [f"{va:X}" for va, _ in OVERRIDES]
        ),
        re.IGNORECASE,
    )

    changed_meta: list[str] = []
    if update_gta4_lift(lift_py):
        changed_meta.append(str(lift_py.relative_to(repo_root)))
    if update_lifted_decls(decls_h):
        changed_meta.append(str(decls_h.relative_to(repo_root)))
    if update_lifted_table(table_c):
        changed_meta.append(str(table_c.relative_to(repo_root)))

    # Pre-scan existing L_XXXXXXXX_orig definitions across all chunks so we never
    # duplicate an _orig symbol when a bridge-only chunk (e.g. gta4_chunk_255.c)
    # defines L_XXXXXXXX { fn(c); }.
    orig_def_re = re.compile(r"^void\s+L_([0-9A-Fa-f]{8})_orig\s*\(", re.MULTILINE)
    existing_orig_vas: set[int] = set()
    chunk_cache: list[tuple[Path, str, str]] = []
    for cpath in chunk_paths:
        text, nl = read_text_preserve_nl(cpath)
        for m in orig_def_re.finditer(text):
            existing_orig_vas.add(int(m.group(1), 16))
        if quick_va_re.search(text):
            chunk_cache.append((cpath, text, nl))

    changed_chunks: list[str] = []
    for cpath, text, nl in chunk_cache:
        new_text = wrap_function_definitions(text, existing_orig_vas)
        new_text = rewrite_direct_calls(new_text)
        if new_text != text:
            if write_if_changed(cpath, new_text, nl):
                changed_chunks.append(cpath.name)

    print(f"wire_native_overrides: meta_updated={len(changed_meta)} {changed_meta}")
    print(f"wire_native_overrides: chunks_updated={len(changed_chunks)} {changed_chunks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
