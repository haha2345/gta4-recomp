#!/usr/bin/env python3
"""
Idempotently wire the 20 Priority 4A ARM64 NEON / native C++ hotspot overrides
into:
  - tools/lift/gta4_lift.py (NATIVE_DIRECT_OVERRIDES)
  - generated/chunks/gta4_lifted_decls.h
  - generated/chunks/gta4_lifted_table.c
  - affected generated/chunks/gta4_chunk_*.c (L_XXXXXXXX_orig + bridge + calls)

Does NOT modify CMakeLists.txt or native_overrides.h.
Safe to run multiple times (never produces L_XXXXXXXX_orig_orig).
"""

from __future__ import annotations

import glob
import os
import re
import sys
from pathlib import Path

OVERRIDES: list[tuple[int, str]] = [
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

    existing = set(lines[:insert_idx])
    to_add: list[str] = []
    for va, fn in OVERRIDES:
        decl_fn = f"extern void {fn}(CPU *c);"
        decl_orig = f"extern void L_{va:08X}_orig(CPU *c);"
        if decl_fn not in existing:
            to_add.append(decl_fn)
        if decl_orig not in existing:
            to_add.append(decl_orig)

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

    existing = set(lines[:typedef_idx])
    to_add: list[str] = []
    for va, fn in OVERRIDES:
        weak_line = f"__attribute__((weak)) void {fn}(CPU *c) {{ L_{va:08X}_orig(c); }}"
        if weak_line not in existing:
            to_add.append(weak_line)

    if not to_add:
        return False

    pos = typedef_idx
    while pos > 0 and lines[pos - 1] == "":
        pos -= 1
    new_lines = lines[:pos] + to_add + lines[pos:]
    return write_if_changed(path, "\n".join(new_lines), nl)


def wrap_function_definitions(text: str) -> str:
    """Wrap each target L_XXXXXXXX into L_XXXXXXXX_orig + bridge L_XXXXXXXX if not already wrapped."""
    for va, fn in OVERRIDES:
        orig_name = f"L_{va:08X}_orig"
        # Skip if already wrapped in this file.
        if re.search(rf"\bvoid\s+{orig_name}\s*\(", text):
            continue

        sig_pat = re.compile(rf"^(void\s+L_{va:08X})(\(CPU\s*\*\s*(?:__restrict\s+)?c\)\s*\n\{{)", re.MULTILINE)
        m = sig_pat.search(text)
        if not m:
            continue

        # Find matching closing brace for the function body starting at the '{' in group(2).
        brace_start = m.end(2) - 1
        depth = 0
        i = brace_start
        n = len(text)
        while i < n:
            ch = text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    brace_end = i
                    break
            i += 1
        else:
            raise RuntimeError(f"Unbalanced braces while wrapping L_{va:08X}")

        bridge = f"\nvoid L_{va:08X}(CPU * __restrict c)\n{{\n    {fn}(c);\n}}"
        text = (
            text[: m.start(1)]
            + f"void {orig_name}"
            + text[m.end(1) : brace_end + 1]
            + bridge
            + text[brace_end + 1 :]
        )
    return text


def rewrite_direct_calls(text: str) -> str:
    """Rewrite direct calls L_XXXXXXXX(c) and dispatch*(c, 0xXXXXXXXX) to gta4_native_*(c)."""
    for va, fn in OVERRIDES:
        # Match standalone calls L_XXXXXXXX(c) (never L_XXXXXXXX_orig(c) or declarations).
        call_pat = re.compile(rf"(?<![A-Za-z0-9_])L_{va:08X}\(c\)")
        text = call_pat.sub(f"{fn}(c)", text)

        # Match dispatch(c, 0xXXXXXXXXu?) or dispatch_jmp(c, 0xXXXXXXXXu?).
        disp_pat = re.compile(
            rf"\bdispatch(?:_jmp)?\(\s*c\s*,\s*0x0*{va:08X}u?\s*\)",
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
            + [f"{va:08X}" for va, _ in OVERRIDES]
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

    changed_chunks: list[str] = []
    for cpath in chunk_paths:
        text, nl = read_text_preserve_nl(cpath)
        if not quick_va_re.search(text):
            continue
        new_text = wrap_function_definitions(text)
        new_text = rewrite_direct_calls(new_text)
        if new_text != text:
            if write_if_changed(cpath, new_text, nl):
                changed_chunks.append(cpath.name)

    print(f"wire_native_overrides: meta_updated={len(changed_meta)} {changed_meta}")
    print(f"wire_native_overrides: chunks_updated={len(changed_chunks)} {changed_chunks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
