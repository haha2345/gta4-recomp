#!/usr/bin/env python3
"""
Tier 0 MiSans Glyph Coverage & Atlas Quality Gate for gta4-recomp.

Independently scans all 6 american.gxt files, whm_table.dat, char_table.dat,
custom_translations.json, and RP6 UI strings, then verifies:
  1. 0 missing glyphs in build/assets/rp6_font_metrics.bin
  2. Valid [PROP] & per-glyph metrics (0 < adv_px <= cell_size)
  3. Lossless 4096x4096 RGBA8 font atlases in rp6_fonts.pak (CRC-32, max_alpha >= 200,
     0 texture bleeding in 2px guard border)
  4. Valid [FW: Retro] & [FW: Xbox] button sprites and diagrams in rp6_buttons.pak
"""
from __future__ import annotations

import argparse
import json
import struct
import zlib
from pathlib import Path

import numpy as np

from bake_misans import (
    ATLAS_SIZE,
    CELL_SIZE,
    GLYPH_BOX,
    GRID_COLS,
    GUARD_PX,
    collect_required_codepoints,
)

DEFAULT_GAME_DIR = Path("/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE")


def read_rp6_pak(pak_path: Path) -> dict[str, tuple[int, int, bytes]]:
    data = pak_path.read_bytes()
    if len(data) < 16:
        raise ValueError(f"Truncated PAK header: {pak_path}")
    magic, ver, entry_count, _res = struct.unpack("<4sIII", data[:16])
    if magic != b"RP6P" or ver != 1:
        raise ValueError(f"Bad RP6P header in {pak_path}: {magic!r} v{ver}")
    if len(data) < 16 + entry_count * 64:
        raise ValueError(f"Truncated PAK TOC: {pak_path}")

    out: dict[str, tuple[int, int, bytes]] = {}
    for i in range(entry_count):
        rec = data[16 + i * 64 : 16 + (i + 1) * 64]
        raw_name, w, h, pix_fmt, comp_type, off, comp_sz, raw_sz, crc, _r = struct.unpack(
            "<32sHHIIIIIII", rec
        )
        name = raw_name.split(b"\x00", 1)[0].decode("ascii")
        if pix_fmt != 1:
            raise ValueError(f"Unexpected pixel format {pix_fmt} for {name}")
        if off + comp_sz > len(data):
            raise ValueError(f"Payload out of range for {name}")
        blob = data[off : off + comp_sz]
        raw = zlib.decompress(blob) if comp_type == 1 else blob
        if len(raw) != raw_sz or raw_sz != w * h * 4:
            raise ValueError(f"Uncompressed size mismatch for {name}: {len(raw)} vs {raw_sz}")
        if (zlib.crc32(raw) & 0xFFFFFFFF) != crc:
            raise ValueError(f"CRC-32 mismatch for {name}")
        out[name] = (w, h, raw)
    return out


def verify_metrics_and_atlases(game_dir: Path, assets_dir: Path) -> dict:
    req_cps = set(collect_required_codepoints(game_dir))
    metrics_path = assets_dir / "rp6_font_metrics.bin"
    fonts_pak_path = assets_dir / "rp6_fonts.pak"
    buttons_pak_path = assets_dir / "rp6_buttons.pak"

    mbytes = metrics_path.read_bytes()
    magic, ver, glyph_count, atlas_sz, grid_cols, cell_sz, baseline_px, prop_cnt = struct.unpack(
        "<4sIIIIIII", mbytes[:32]
    )
    assert magic == b"RP6M" and ver == 1
    assert atlas_sz == ATLAS_SIZE and grid_cols == GRID_COLS and cell_sz == CELL_SIZE
    assert prop_cnt == 256
    assert len(mbytes) == 32 + glyph_count * 12 + prop_cnt

    baked_map: dict[int, tuple[int, int, int, int, int, int, int]] = {}
    for i in range(glyph_count):
        off = 32 + i * 12
        cp, cell_idx, adv_px, bx, by, gw, gh, flags = struct.unpack("<IHBbbBBB", mbytes[off : off + 12])
        assert 0 <= cell_idx < GRID_COLS * GRID_COLS
        assert 0 < adv_px <= cell_sz
        baked_map[cp] = (cell_idx, adv_px, bx, by, gw, gh, flags)

    prop_table = mbytes[32 + glyph_count * 12 :]
    bad_prop = [i for i, w in enumerate(prop_table) if not (0 < w <= cell_sz)]

    missing = sorted(req_cps - set(baked_map.keys()))

    font_entries = read_rp6_pak(fonts_pak_path)
    assert "font_atlas_medium" in font_entries and "font_atlas_bold" in font_entries

    atlas_stats = {}
    for name in ("font_atlas_medium", "font_atlas_bold"):
        w, h, raw = font_entries[name]
        assert w == ATLAS_SIZE and h == ATLAS_SIZE
        arr = np.frombuffer(raw, dtype=np.uint8).reshape((h, w, 4))
        alpha = arr[:, :, 3]

        low_alpha_glyphs = 0
        bleed_cells = 0
        for cp, (cell_idx, _adv, _bx, _by, _gw, _gh, flags) in baked_map.items():
            col = cell_idx % GRID_COLS
            row = cell_idx // GRID_COLS
            cx0 = col * CELL_SIZE
            cy0 = row * CELL_SIZE
            cell_a = alpha[cy0 : cy0 + CELL_SIZE, cx0 : cx0 + CELL_SIZE]

            # Check 2px transparent guard border around 60x60 box
            top_g = cell_a[:GUARD_PX, :].max()
            bot_g = cell_a[CELL_SIZE - GUARD_PX :, :].max()
            left_g = cell_a[:, :GUARD_PX].max()
            right_g = cell_a[:, CELL_SIZE - GUARD_PX :].max()
            if max(int(top_g), int(bot_g), int(left_g), int(right_g)) != 0:
                bleed_cells += 1

            is_ws = bool(flags & 0x02)
            if not is_ws:
                inner = cell_a[GUARD_PX : GUARD_PX + GLYPH_BOX, GUARD_PX : GUARD_PX + GLYPH_BOX]
                if int(inner.max()) < 200:
                    low_alpha_glyphs += 1

        atlas_stats[name] = {
            "width": w,
            "height": h,
            "low_alpha_glyphs": low_alpha_glyphs,
            "bleed_cells": bleed_cells,
        }

    btn_entries = read_rp6_pak(buttons_pak_path)
    required_btn_keys = [
        f"{m}/{k}"
        for m in ("retro", "xbox")
        for k in (
            "a_butt", "b_butt", "x_butt", "y_butt",
            "lb_butt", "rb_butt", "lt_butt", "rt_butt",
            "back_butt", "start_butt", "atlas",
            "controller", "controller_clean", "controller_512",
        )
    ]
    missing_btns = [k for k in required_btn_keys if k not in btn_entries]
    empty_btns = []
    for k in required_btn_keys:
        if k in btn_entries:
            w, h, raw = btn_entries[k]
            arr = np.frombuffer(raw, dtype=np.uint8).reshape((h, w, 4))
            if int(arr[:, :, 3].max()) < 240:
                empty_btns.append(k)

    passed = (
        len(missing) == 0
        and len(bad_prop) == 0
        and all(s["low_alpha_glyphs"] == 0 and s["bleed_cells"] == 0 for s in atlas_stats.values())
        and len(missing_btns) == 0
        and len(empty_btns) == 0
    )

    return {
        "required_codepoints": len(req_cps),
        "baked_glyphs": glyph_count,
        "missing_codepoints": len(missing),
        "missing_samples": [f"U+{cp:04X}" for cp in missing[:10]],
        "bad_prop_count": len(bad_prop),
        "baseline_px": baseline_px,
        "atlases": atlas_stats,
        "button_entries": len(btn_entries),
        "missing_button_entries": missing_btns,
        "empty_button_entries": empty_btns,
        "passed": passed,
    }


def main() -> int:
    default_repo = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Tier 0 MiSans Coverage & Atlas Gate")
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR, help="Read-only GTA IV TCE directory")
    parser.add_argument("--assets-dir", type=Path, default=default_repo / "build" / "assets", help="Baked assets dir")
    parser.add_argument("--json", action="store_true", help="Print JSON report")
    args = parser.parse_args()

    report = verify_metrics_and_atlases(args.game_dir, args.assets_dir)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== Tier 0 MiSans Coverage & Atlas Verification ===")
        print(f"Required codepoints : {report['required_codepoints']}")
        print(f"Baked glyphs        : {report['baked_glyphs']} / 4096")
        print(f"Missing codepoints  : {report['missing_codepoints']}")
        print(f"Bad [PROP] entries  : {report['bad_prop_count']}")
        for name, st in report["atlases"].items():
            print(
                f"Atlas {name:18s}: {st['width']}x{st['height']} "
                f"low_alpha={st['low_alpha_glyphs']} bleed={st['bleed_cells']}"
            )
        print(
            f"RP6 buttons pak     : {report['button_entries']} entries "
            f"(missing={len(report['missing_button_entries'])}, empty={len(report['empty_button_entries'])})"
        )
        print(f"Tier 0 MiSans Gate  : {'PASS' if report['passed'] else 'FAIL'}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
