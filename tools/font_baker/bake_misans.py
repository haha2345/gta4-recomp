#!/usr/bin/env python3
"""
Tier 0 MiSans + MiSans_Latin Font & RP6 Button Baker for gta4-recomp.

Extracts ONLY the 4 required MiSans TTF fonts into /tmp/gta4_misans_work,
scans all 6 trilogy american.gxt files + whm_table.dat + char_table.dat +
custom_translations.json + RP6 handheld UI strings, normalizes CP1252 legacy
bytes, and bakes:
  1. build/assets/rp6_fonts.pak        (4096x4096 RGBA8 Medium & Bold atlases)
  2. build/assets/rp6_font_metrics.bin (per-codepoint cell/advance/bearing + [PROP])
  3. build/assets/rp6_buttons.pak      ([FW: Retro] & [FW: Xbox] MiSansLatin-Bold buttons)

================================================================================
BINARY FORMAT SPECIFICATION (for Wave-2 runtime/native_overrides & d3d9_bridge)
================================================================================

1. Container Format: rp6_fonts.pak & rp6_buttons.pak ("RP6P" v1, Little-Endian)
   Header (16 bytes, struct "<4sIII"):
     +0x00  char[4]   magic        = "RP6P"
     +0x04  uint32_t  version      = 1
     +0x08  uint32_t  entry_count
     +0x0C  uint32_t  reserved     = 0

   TOC Entry (entry_count * 64 bytes at offset 16, struct "<32sHHIIIIIII"):
     +0x00  char[32]  name         Null-terminated ASCII key
     +0x20  uint16_t  width        Texture width in pixels (e.g. 4096, 512, 64, 1024)
     +0x22  uint16_t  height       Texture height in pixels
     +0x24  uint32_t  pixel_format 1 = RGBA8 ([R, G, B, A] byte order)
                                   Note: for font atlases, R=G=B=255 so RGBA8 == BGRA8.
                                   For colored buttons, swap R<->B for D3DFMT_A8R8G8B8 (0x15).
     +0x28  uint32_t  compression  1 = zlib deflate stream (compatible with zlib-ng), 0 = raw
     +0x2C  uint32_t  data_offset  Absolute byte offset in .pak file
     +0x30  uint32_t  comp_size    Compressed payload byte size
     +0x34  uint32_t  raw_size     Uncompressed byte size (width * height * 4)
     +0x38  uint32_t  crc32        CRC-32 (IEEE 802.3) of uncompressed RGBA8 bytes
     +0x3C  uint32_t  reserved     = 0

   Entries in rp6_fonts.pak:
     - "font_atlas_medium"  (4096x4096 RGBA8, MiSans-Medium + MiSansLatin-Medium)
     - "font_atlas_bold"    (4096x4096 RGBA8, MiSans-Demibold + MiSansLatin-Bold)

   Entries in rp6_buttons.pak:
     - "retro/atlas"            (512x128 RGBA8, 8x2 grid of 64x64 Retro buttons)
     - "xbox/atlas"             (512x128 RGBA8, 8x2 grid of 64x64 Xbox buttons)
     - "retro/a_butt" .. "retro/start_butt" (64x64 RGBA8 individual sprites)
     - "xbox/a_butt"  .. "xbox/start_butt"  (64x64 RGBA8 individual sprites)
     - "retro/controller"       (1024x1024 RGBA8 RP6 Retro diagram with callouts)
     - "retro/controller_clean" (1024x1024 RGBA8 RP6 Retro diagram without callouts)
     - "retro/controller_512"   (512x512 RGBA8 RP6 Retro frontend diagram)
     - "xbox/controller"        (1024x1024 RGBA8 RP6 Xbox diagram with callouts)
     - "xbox/controller_clean"  (1024x1024 RGBA8 RP6 Xbox diagram without callouts)
     - "xbox/controller_512"    (512x512 RGBA8 RP6 Xbox frontend diagram)

2. Metrics Format: rp6_font_metrics.bin ("RP6M" v1, Little-Endian)
   Header (32 bytes, struct "<4sIIIIIII"):
     +0x00  char[4]   magic           = "RP6M"
     +0x04  uint32_t  version         = 1
     +0x08  uint32_t  glyph_count     Number of 12-byte glyph records (<= 4096)
     +0x0C  uint32_t  atlas_size      = 4096
     +0x10  uint32_t  grid_cols       = 64
     +0x14  uint32_t  cell_size       = 64 (60x60 active glyph + 2px transparent guard)
     +0x18  uint32_t  baseline_px     = 47 (baseline Y inside 60x60 active box)
     +0x1C  uint32_t  prop_count      = 256 (legacy fonts.dat [PROP] table length)

   Glyph Records (glyph_count * 12 bytes at offset 32, struct "<IHBbbBBB"):
     +0x00  uint32_t  codepoint       UTF-32 Unicode scalar value
     +0x04  uint16_t  cell_idx        Slot 0..4095 (col = cell_idx % 64, row = cell_idx / 64)
                                      Pixel rect: x0 = col*64 + 2, y0 = row*64 + 2, w=60, h=60
     +0x06  uint8_t   adv_px          Horizontal advance in 1x atlas pixels (em=44px)
     +0x07  int8_t    bearing_x       Offset from pen X to glyph active-box left
     +0x08  int8_t    bearing_y       Baseline-to-top offset (positive = above baseline)
     +0x09  uint8_t   glyph_w         Tight ink width in 1x pixels (0..60)
     +0x0A  uint8_t   glyph_h         Tight ink height in 1x pixels (0..60)
     +0x0B  uint8_t   flags           bit0=MiSansLatin, bit1=whitespace, bit2=CJK

   Legacy [PROP] Table (256 bytes immediately following glyph records):
     uint8_t prop_widths[256]         Proportional widths scaled to fonts.dat 32-unit em.
================================================================================
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import zipfile
import zlib
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

DEFAULT_GAME_DIR = Path("/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE")
DEFAULT_WORK_DIR = Path("/tmp/gta4_misans_work")

GXTS = [
    "common/text/american.gxt",
    "update/common/text/american.gxt",
    "TLAD/common/text/american.gxt",
    "update/TLAD/common/text/american.gxt",
    "TBoGT/common/text/american.gxt",
    "update/TBoGT/common/text/american.gxt",
]

CP1252_NORM = {
    0x0080: "\u20AC",
    0x0082: "\u201A",
    0x0083: "\u0192",
    0x0084: "\u201E",
    0x0085: "\u2026",
    0x0086: "\u2020",
    0x0087: "\u2021",
    0x0088: "\u02C6",
    0x0089: "\u2030",
    0x008A: "\u0160",
    0x008B: "\u2039",
    0x008C: "\u0152",
    0x008E: "\u017D",
    0x0091: "\u2018",
    0x0092: "\u2019",
    0x0093: "\u201C",
    0x0094: "\u201D",
    0x0095: "\u2022",
    0x0096: "\u2013",
    0x0097: "\u2014",
    0x0098: "\u02DC",
    0x0099: "\u2122",
    0x009A: "\u0161",
    0x009B: "\u203A",
    0x009C: "\u0153",
    0x009E: "\u017E",
    0x009F: "\u0178",
}

RP6_UI_STRINGS = [
    "Retroid Pocket 6 [FW: Retro] [FW: Xbox]",
    "GTA IV: The Complete Edition (TLAD / TBoGT)",
    "自由城电台轮盘 · 关闭电台 · 正在播放 · 未知曲目",
    "性能监控：帧率 帧时间 功耗 温度 大核 内存",
    "1080p60 RP6 增强 [默认] · 900p60 长续航模式 · 高级自定义",
    "按键图标：自动(FW) / Retro / Xbox · 存档互通 (PC <-> RP6)",
    "校验游戏资源完整性 (BYOG 检查) · 低电量紧急原子存档中…",
    "启动游戏 · 继续游玩 · 已验证 · 异常 · 缩放 1.0x 1.25x 1.40x",
    "SELECT START L1 R1 L2 R2 A B X Y °C ± × · — … ™ •",
]

ATLAS_SIZE = 4096
GRID_COLS = 64
CELL_SIZE = 64
GUARD_PX = 2
GLYPH_BOX = 60  # 64 - 2 * 2
SUPERSAMPLE = 4
FONT_PX_1X = 44
FONT_PX_4X = FONT_PX_1X * SUPERSAMPLE  # 176
BASELINE_1X = 47
BASELINE_4X = BASELINE_1X * SUPERSAMPLE  # 188


def extract_fonts_to_tmp(game_dir: Path, work_dir: Path) -> dict[str, Path]:
    """Extract ONLY the 4 required TTFs into /tmp/gta4_misans_work."""
    work_dir.mkdir(parents=True, exist_ok=True)
    targets = [
        (game_dir / "MiSans.zip", "MiSans/ttf/MiSans-Medium.ttf"),
        (game_dir / "MiSans.zip", "MiSans/ttf/MiSans-Demibold.ttf"),
        (game_dir / "MiSans_Latin.zip", "MiSans Latin/ttf/MiSansLatin-Medium.ttf"),
        (game_dir / "MiSans_Latin.zip", "MiSans Latin/ttf/MiSansLatin-Bold.ttf"),
    ]
    out_map: dict[str, Path] = {}
    for zip_path, member in targets:
        if not zip_path.is_file():
            raise FileNotFoundError(f"Missing font archive: {zip_path}")
        dst = work_dir / Path(member).name
        with zipfile.ZipFile(zip_path, "r") as zf:
            data = zf.read(member)
        dst.write_bytes(data)
        out_map[dst.name] = dst
    return out_map


def read_gxt_chars(path: Path) -> set[str]:
    data = path.read_bytes()
    ver, bpc, tag, tabl_sz = struct.unpack("<HH4sI", data[:12])
    if ver != 4 or bpc != 16 or tag != b"TABL":
        raise ValueError(f"Invalid GXT v4 header in {path}")
    chars: set[str] = set()
    for i in range(tabl_sz // 12):
        _name, sub_off = struct.unpack("<8sI", data[12 + i * 12 : 24 + i * 12])
        pos = sub_off if data[sub_off : sub_off + 4] == b"TKEY" else sub_off + 8
        _tk, tkey_sz = struct.unpack("<4sI", data[pos : pos + 8])
        tdat_hdr = pos + 8 + tkey_sz
        _td, tdat_sz = struct.unpack("<4sI", data[tdat_hdr : tdat_hdr + 8])
        tdat = data[tdat_hdr + 8 : tdat_hdr + 8 + tdat_sz]
        text = tdat.decode("utf-16-le", errors="replace")
        for ch in text:
            if ch != "\x00":
                chars.add(ch)
    return chars


def read_ttf_cmap(ttf_path: Path) -> set[int]:
    data = ttf_path.read_bytes()
    num_tables = struct.unpack(">H", data[4:6])[0]
    cmap_off = None
    for i in range(num_tables):
        rec = data[12 + i * 16 : 12 + (i + 1) * 16]
        tag, _chk, off, _length = struct.unpack(">4sIII", rec)
        if tag == b"cmap":
            cmap_off = off
            break
    if cmap_off is None:
        raise ValueError(f"No cmap table in {ttf_path}")
    _ver, nsub = struct.unpack(">HH", data[cmap_off : cmap_off + 4])
    cps: set[int] = set()
    for i in range(nsub):
        _pid, _eid, soff = struct.unpack(">HHI", data[cmap_off + 4 + i * 8 : cmap_off + 12 + i * 8])
        sub = cmap_off + soff
        fmt = struct.unpack(">H", data[sub : sub + 2])[0]
        if fmt == 4:
            seg_cnt2 = struct.unpack(">H", data[sub + 6 : sub + 8])[0]
            seg_cnt = seg_cnt2 // 2
            end_codes = struct.unpack(f">{seg_cnt}H", data[sub + 14 : sub + 14 + seg_cnt * 2])
            start_codes = struct.unpack(
                f">{seg_cnt}H", data[sub + 16 + seg_cnt * 2 : sub + 16 + seg_cnt * 4]
            )
            id_deltas = struct.unpack(
                f">{seg_cnt}h", data[sub + 16 + seg_cnt * 4 : sub + 16 + seg_cnt * 6]
            )
            id_range_offs = struct.unpack(
                f">{seg_cnt}H", data[sub + 16 + seg_cnt * 6 : sub + 16 + seg_cnt * 8]
            )
            for s_idx in range(seg_cnt):
                sc, ec = start_codes[s_idx], end_codes[s_idx]
                if sc == 0xFFFF and ec == 0xFFFF:
                    continue
                delta = id_deltas[s_idx]
                roff = id_range_offs[s_idx]
                for cp in range(sc, ec + 1):
                    if roff == 0:
                        gid = (cp + delta) & 0xFFFF
                    else:
                        addr = sub + 16 + seg_cnt * 6 + s_idx * 2 + roff + (cp - sc) * 2
                        gid = struct.unpack(">H", data[addr : addr + 2])[0]
                        if gid != 0:
                            gid = (gid + delta) & 0xFFFF
                    if gid != 0:
                        cps.add(cp)
        elif fmt == 12:
            ngrp = struct.unpack(">I", data[sub + 12 : sub + 16])[0]
            for g in range(ngrp):
                sc, ec, _sg = struct.unpack(">III", data[sub + 16 + g * 12 : sub + 28 + g * 12])
                cps.update(range(sc, ec + 1))
    return cps


def collect_required_codepoints(game_dir: Path) -> list[int]:
    raw_chars: set[str] = set()
    for rel in GXTS:
        raw_chars |= read_gxt_chars(game_dir / rel)

    whm_bytes = (game_dir / "plugins" / "GTA4.CHS" / "whm_table.dat").read_bytes()
    n_whm = struct.unpack("<I", whm_bytes[:4])[0]
    pool_off = 4 + n_whm * 8
    pool_sz = struct.unpack("<I", whm_bytes[pool_off : pool_off + 4])[0]
    whm_text = whm_bytes[pool_off + 4 : pool_off + 4 + pool_sz].decode("utf-8", errors="replace")
    raw_chars |= set(whm_text) - {"\x00"}

    ct_bytes = (game_dir / "plugins" / "GTA4.CHS" / "char_table.dat").read_bytes()
    u32 = struct.unpack(f"<{len(ct_bytes) // 4}I", ct_bytes)
    raw_chars |= {chr(cp) for cp in u32[1:] if 0 < cp < 0x110000}

    cj_path = game_dir / "plugins" / "GTA4.CHS" / "custom_translations.json"
    cj = json.loads(cj_path.read_text(encoding="utf-8-sig"))
    for k, v in cj.items():
        raw_chars.update(k)
        raw_chars.update(v)

    for s in RP6_UI_STRINGS:
        raw_chars.update(s)

    for o in range(0x20, 0x7F):
        raw_chars.add(chr(o))

    normalized: set[int] = set()
    for ch in raw_chars:
        o = ord(ch)
        if o in CP1252_NORM:
            normalized.add(ord(CP1252_NORM[o]))
        elif o >= 0x20:
            normalized.add(o)

    return sorted(normalized)


def _is_whitespace_cp(cp: int) -> bool:
    return cp in {0x0020, 0x00A0, 0x3000} or chr(cp).isspace()


def _is_cjk_cp(cp: int) -> bool:
    return (0x4E00 <= cp <= 0x9FFF) or (0x3000 <= cp <= 0x303F) or (0xFF00 <= cp <= 0xFFEF)


def render_glyph_cell(
    ch: str,
    font: ImageFont.FreeTypeFont,
) -> tuple[np.ndarray, int, int, int, int, int]:
    """
    Render one glyph at 4x supersampling (240x240) and Lanczos-downsample to 60x60.
    Returns (rgba60, adv_px, bearing_x, bearing_y, glyph_w, glyph_h).
    """
    adv_4x = float(font.getlength(ch))
    adv_px = max(1, min(GLYPH_BOX, int(round(adv_4x / SUPERSAMPLE))))

    if _is_whitespace_cp(ord(ch)):
        blank = np.zeros((GLYPH_BOX, GLYPH_BOX, 4), dtype=np.uint8)
        return blank, adv_px, 0, 0, 0, 0

    canvas_sz = GLYPH_BOX * SUPERSAMPLE  # 240
    bb = font.getbbox(ch, anchor="ls")  # (x0, y0, x1, y1) relative to baseline
    x0, y0, x1, y1 = bb
    ink_w_4x = x1 - x0
    ink_h_4x = y1 - y0

    # Place horizontally centered around pen or shifted cleanly inside [0..240]
    pen_x = max(0, (canvas_sz - max(1, ink_w_4x)) // 2 - x0)
    if x0 < 0 and pen_x + x0 < 0:
        pen_x = -x0
    if pen_x + x1 > canvas_sz:
        pen_x = max(-x0, canvas_sz - x1)

    pen_y = BASELINE_4X
    if pen_y + y0 < 0:
        pen_y = -y0
    elif pen_y + y1 > canvas_sz:
        pen_y = canvas_sz - y1

    img_4x = Image.new("L", (canvas_sz, canvas_sz), 0)
    draw = ImageDraw.Draw(img_4x)

    # If glyph still exceeds 240x240, draw onto oversized scratch and fit into 240x240
    if ink_w_4x > canvas_sz or ink_h_4x > canvas_sz:
        pad = 64
        big_w = max(canvas_sz, ink_w_4x + pad * 2)
        big_h = max(canvas_sz, ink_h_4x + pad * 2)
        big = Image.new("L", (big_w, big_h), 0)
        ImageDraw.Draw(big).text((pad - x0, pad - y0), ch, font=font, fill=255)
        crop = big.crop((pad, pad, pad + ink_w_4x, pad + ink_h_4x))
        scale = min(canvas_sz / ink_w_4x, canvas_sz / ink_h_4x)
        nw = max(1, int(round(ink_w_4x * scale)))
        nh = max(1, int(round(ink_h_4x * scale)))
        fitted = crop.resize((nw, nh), Image.Resampling.LANCZOS)
        img_4x.paste(fitted, ((canvas_sz - nw) // 2, (canvas_sz - nh) // 2))
    else:
        draw.text((pen_x, pen_y), ch, font=font, fill=255, anchor="ls")

    alpha_1x = np.array(img_4x.resize((GLYPH_BOX, GLYPH_BOX), Image.Resampling.LANCZOS), dtype=np.uint8)

    # Boost peak alpha slightly if sub-pixel thin strokes landed slightly < 210 while keeping AA curve
    peak = int(alpha_1x.max())
    if 0 < peak < 210:
        scale_up = min(255.0 / peak, 1.35)
        alpha_1x = np.clip(np.round(alpha_1x.astype(np.float32) * scale_up), 0, 255).astype(np.uint8)

    # Pure white RGB (255,255,255) + antialiased Alpha
    rgba60 = np.empty((GLYPH_BOX, GLYPH_BOX, 4), dtype=np.uint8)
    rgba60[:, :, 0] = 255
    rgba60[:, :, 1] = 255
    rgba60[:, :, 2] = 255
    rgba60[:, :, 3] = alpha_1x

    nz_y, nz_x = np.nonzero(alpha_1x > 0)
    if len(nz_x) == 0:
        return rgba60, adv_px, 0, 0, 0, 0

    gx0, gx1 = int(nz_x.min()), int(nz_x.max()) + 1
    gy0, gy1 = int(nz_y.min()), int(nz_y.max()) + 1
    glyph_w = gx1 - gx0
    glyph_h = gy1 - gy0

    # Metrics relative to glyph baseline & pen
    bearing_x = max(-127, min(127, int(round(x0 / SUPERSAMPLE))))
    bearing_y = max(-127, min(127, int(round(-y0 / SUPERSAMPLE))))
    return rgba60, adv_px, bearing_x, bearing_y, glyph_w, glyph_h


def bake_font_atlases(
    codepoints: list[int],
    fonts_map: dict[str, Path],
) -> tuple[bytes, bytes, bytes]:
    if len(codepoints) > GRID_COLS * GRID_COLS:
        raise ValueError(f"Codepoints ({len(codepoints)}) exceed 4096 atlas slots")

    cjk_med_cps = read_ttf_cmap(fonts_map["MiSans-Medium.ttf"])
    cjk_bold_cps = read_ttf_cmap(fonts_map["MiSans-Demibold.ttf"])
    lat_med_cps = read_ttf_cmap(fonts_map["MiSansLatin-Medium.ttf"])
    lat_bold_cps = read_ttf_cmap(fonts_map["MiSansLatin-Bold.ttf"])

    f_cjk_med = ImageFont.truetype(str(fonts_map["MiSans-Medium.ttf"]), FONT_PX_4X)
    f_cjk_bold = ImageFont.truetype(str(fonts_map["MiSans-Demibold.ttf"]), FONT_PX_4X)
    f_lat_med = ImageFont.truetype(str(fonts_map["MiSansLatin-Medium.ttf"]), FONT_PX_4X)
    f_lat_bold = ImageFont.truetype(str(fonts_map["MiSansLatin-Bold.ttf"]), FONT_PX_4X)

    atlas_med = np.zeros((ATLAS_SIZE, ATLAS_SIZE, 4), dtype=np.uint8)
    atlas_bold = np.zeros((ATLAS_SIZE, ATLAS_SIZE, 4), dtype=np.uint8)

    records = bytearray()
    prop_widths = bytearray(256)
    # Default width for unmapped 0..255 bytes
    for i in range(256):
        prop_widths[i] = 16

    for slot_idx, cp in enumerate(codepoints):
        col = slot_idx % GRID_COLS
        row = slot_idx // GRID_COLS
        x_dst = col * CELL_SIZE + GUARD_PX
        y_dst = row * CELL_SIZE + GUARD_PX

        ch = chr(cp)
        use_lat_med = (cp in lat_med_cps) and (cp < 0x3000)
        use_lat_bold = (cp in lat_bold_cps) and (cp < 0x3000)

        if not use_lat_med and cp not in cjk_med_cps:
            raise ValueError(f"Missing codepoint U+{cp:04X} ({ch!r}) in Medium fonts")
        if not use_lat_bold and cp not in cjk_bold_cps:
            raise ValueError(f"Missing codepoint U+{cp:04X} ({ch!r}) in Demibold/Bold fonts")

        font_m = f_lat_med if use_lat_med else f_cjk_med
        font_b = f_lat_bold if use_lat_bold else f_cjk_bold

        rgba_m, adv_px, bx, by, gw, gh = render_glyph_cell(ch, font_m)
        rgba_b, _adv_b, _bx_b, _by_b, _gw_b, _gh_b = render_glyph_cell(ch, font_b)

        atlas_med[y_dst : y_dst + GLYPH_BOX, x_dst : x_dst + GLYPH_BOX] = rgba_m
        atlas_bold[y_dst : y_dst + GLYPH_BOX, x_dst : x_dst + GLYPH_BOX] = rgba_b

        flags = 0
        if use_lat_med:
            flags |= 0x01
        if _is_whitespace_cp(cp):
            flags |= 0x02
        if _is_cjk_cp(cp):
            flags |= 0x04

        records += struct.pack("<IHBbbBBB", cp, slot_idx, adv_px, bx, by, gw, gh, flags)

        if cp < 256:
            # Map 44px em advance into fonts.dat 32-unit [PROP] width
            scaled_prop = max(1, min(32, int(round(adv_px * 32.0 / FONT_PX_1X))))
            prop_widths[cp] = scaled_prop

    metrics_hdr = struct.pack(
        "<4sIIIIIII",
        b"RP6M",
        1,
        len(codepoints),
        ATLAS_SIZE,
        GRID_COLS,
        CELL_SIZE,
        BASELINE_1X,
        256,
    )
    metrics_bin = metrics_hdr + bytes(records) + bytes(prop_widths)
    return atlas_med.tobytes(), atlas_bold.tobytes(), metrics_bin


def _draw_centered_text(
    draw: ImageDraw.ImageDraw,
    cx: float,
    cy: float,
    text: str,
    font: ImageFont.FreeTypeFont,
    fill,
    stroke_fill=None,
    stroke_w: int = 0,
) -> None:
    bbox = draw.textbbox((0, 0), text, font=font, stroke_width=stroke_w)
    tw = bbox[2] - bbox[0]
    th = bbox[3] - bbox[1]
    x = cx - tw / 2.0 - bbox[0]
    y = cy - th / 2.0 - bbox[1]
    draw.text((x, y), text, font=font, fill=fill, stroke_width=stroke_w, stroke_fill=stroke_fill)


def _render_face_button(letter: str, accent_rgb: tuple[int, int, int], pip_pos: str, font_path: Path) -> Image.Image:
    s = 256
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse([12, 16, s - 12, s - 8], fill=(0, 0, 0, 200))
    d.ellipse([16, 16, s - 16, s - 16], fill=(32, 36, 44, 255), outline=accent_rgb + (255,), width=10)
    d.ellipse([26, 26, s - 26, s - 26], fill=(22, 24, 30, 255), outline=(72, 78, 92, 220), width=4)
    pr = 10
    if pip_pos == "bottom":
        px, py = s // 2, s - 40
    elif pip_pos == "right":
        px, py = s - 40, s // 2
    elif pip_pos == "left":
        px, py = 40, s // 2
    else:
        px, py = s // 2, 40
    d.ellipse([px - pr, py - pr, px + pr, py + pr], fill=accent_rgb + (235,))

    font = ImageFont.truetype(str(font_path), 124)
    _draw_centered_text(d, s / 2, s / 2 - 2, letter, font, (248, 250, 252, 255), (0, 0, 0, 220), 6)
    return img.resize((64, 64), Image.Resampling.LANCZOS)


def _render_shoulder_button(label: str, is_trigger: bool, side: str, font_path: Path) -> Image.Image:
    s = 256
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    if is_trigger:
        d.rounded_rectangle([24, 24, s - 24, s - 24], radius=56, fill=(28, 32, 40, 255), outline=(230, 175, 55, 255), width=10)
        d.rounded_rectangle([38, 38, s - 38, s - 38], radius=44, fill=(40, 46, 58, 255))
        accent = (255, 210, 90, 255)
    else:
        d.rounded_rectangle([14, 52, s - 14, s - 52], radius=48, fill=(28, 32, 40, 255), outline=(95, 195, 255, 255), width=10)
        d.rounded_rectangle([28, 66, s - 28, s - 66], radius=36, fill=(40, 46, 58, 255))
        accent = (135, 220, 255, 255)

    font = ImageFont.truetype(str(font_path), 96)
    _draw_centered_text(d, s / 2, s / 2, label, font, (250, 252, 255, 255), (0, 0, 0, 210), 5)
    if side == "L":
        d.rounded_rectangle([42, 34, 96, 44], radius=5, fill=accent)
    else:
        d.rounded_rectangle([s - 96, 34, s - 42, 44], radius=5, fill=accent)
    return img.resize((64, 64), Image.Resampling.LANCZOS)


def _render_system_button(label: str, font_path: Path) -> Image.Image:
    s = 256
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([10, 68, s - 10, s - 68], radius=56, fill=(24, 28, 36, 255), outline=(190, 200, 215, 255), width=9)
    d.rounded_rectangle([22, 80, s - 22, s - 80], radius=44, fill=(38, 44, 54, 255))
    font = ImageFont.truetype(str(font_path), 56 if len(label) >= 6 else 62)
    _draw_centered_text(d, s / 2, s / 2, label, font, (245, 248, 252, 255), (0, 0, 0, 200), 4)
    return img.resize((64, 64), Image.Resampling.LANCZOS)


def _render_rp6_diagram(size: int, with_callouts: bool, retro_mode: bool, font_path: Path) -> Image.Image:
    s = 1024
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    bx0, by0, bx1, by1 = 106, 175, 918, 535

    d.rounded_rectangle([156, 128, 256, 190], radius=18, fill=(46, 52, 62, 255), outline=(185, 195, 210, 255), width=3)
    d.rounded_rectangle([768, 128, 868, 190], radius=18, fill=(46, 52, 62, 255), outline=(185, 195, 210, 255), width=3)
    d.rounded_rectangle([142, 152, 280, 195], radius=16, fill=(36, 40, 48, 255), outline=(210, 220, 232, 255), width=3)
    d.rounded_rectangle([744, 152, 882, 195], radius=16, fill=(36, 40, 48, 255), outline=(210, 220, 232, 255), width=3)

    f_sh = ImageFont.truetype(str(font_path), 18)
    l2_lbl, l1_lbl = ("L2", "L1") if retro_mode else ("LT", "LB")
    r2_lbl, r1_lbl = ("R2", "R1") if retro_mode else ("RT", "RB")
    _draw_centered_text(d, 206, 142, l2_lbl, f_sh, (235, 240, 245, 255))
    _draw_centered_text(d, 211, 169, l1_lbl, f_sh, (235, 240, 245, 255))
    _draw_centered_text(d, 818, 142, r2_lbl, f_sh, (235, 240, 245, 255))
    _draw_centered_text(d, 813, 169, r1_lbl, f_sh, (235, 240, 245, 255))

    d.rounded_rectangle([bx0, by0, bx1, by1], radius=92, fill=(28, 31, 37, 255), outline=(185, 192, 205, 255), width=4)
    d.rounded_rectangle([bx0 + 10, by0 + 10, bx1 - 10, by1 - 10], radius=84, outline=(70, 76, 88, 220), width=2)

    sx0, sy0, sx1, sy1 = 318, 208, 706, 440
    d.rounded_rectangle([sx0, sy0, sx1, sy1], radius=16, fill=(14, 16, 20, 255), outline=(110, 118, 132, 255), width=3)
    d.rectangle([sx0 + 14, sy0 + 14, sx1 - 14, sy1 - 14], fill=(22, 26, 34, 255), outline=(55, 62, 74, 255), width=2)
    _draw_centered_text(d, 512, 318, "RETROID POCKET 6", ImageFont.truetype(str(font_path), 22), (125, 138, 158, 255))
    mode_tag = "FW: Retro" if retro_mode else "FW: Xbox"
    _draw_centered_text(d, 512, 348, f"SD8 Gen 2  |  {mode_tag}", ImageFont.truetype(str(font_path), 15), (90, 102, 120, 255))

    lsx, lsy = 212, 272
    d.ellipse([lsx - 52, lsy - 52, lsx + 52, lsy + 52], fill=(20, 22, 28, 255), outline=(120, 128, 140, 255), width=2)
    d.ellipse([lsx - 38, lsy - 38, lsx + 38, lsy + 38], fill=(42, 46, 56, 255), outline=(170, 178, 190, 255), width=2)

    dpx, dpy = 212, 412
    d.ellipse([dpx - 54, dpy - 54, dpx + 54, dpy + 54], fill=(20, 22, 28, 255), outline=(90, 96, 108, 255), width=2)
    d.rounded_rectangle([dpx - 15, dpy - 44, dpx + 15, dpy + 44], radius=6, fill=(44, 48, 58, 255), outline=(175, 182, 195, 255), width=2)
    d.rounded_rectangle([dpx - 44, dpy - 15, dpx + 44, dpy + 15], radius=6, fill=(44, 48, 58, 255), outline=(175, 182, 195, 255), width=2)

    selx, sely = 286, 224
    d.rounded_rectangle([selx - 18, sely - 10, selx + 18, sely + 10], radius=8, fill=(44, 48, 58, 255), outline=(185, 192, 205, 255), width=2)
    _draw_centered_text(d, selx, sely, "SEL" if retro_mode else "BCK", ImageFont.truetype(str(font_path), 11), (235, 240, 245, 255))

    homex, homey = 286, 474
    d.ellipse([homex - 14, homey - 14, homex + 14, homey + 14], fill=(44, 48, 58, 255), outline=(185, 192, 205, 255), width=2)

    fcx, fcy, fr, fd = 812, 286, 22, 44
    if retro_mode:
        face_defs = [
            (fcx, fcy - fd, "X", (95, 175, 255)),
            (fcx + fd, fcy, "A", (235, 90, 85)),
            (fcx, fcy + fd, "B", (85, 205, 115)),
            (fcx - fd, fcy, "Y", (245, 195, 65)),
        ]
    else:
        face_defs = [
            (fcx, fcy - fd, "Y", (245, 195, 65)),
            (fcx + fd, fcy, "B", (235, 90, 85)),
            (fcx, fcy + fd, "A", (85, 205, 115)),
            (fcx - fd, fcy, "X", (95, 175, 255)),
        ]

    f_face = ImageFont.truetype(str(font_path), 24)
    for fx, fy, lbl, col in face_defs:
        d.ellipse([fx - fr, fy - fr, fx + fr, fy + fr], fill=(24, 27, 34, 255), outline=col + (255,), width=3)
        _draw_centered_text(d, fx, fy - 1, lbl, f_face, (248, 250, 252, 255))

    rsx, rsy = 812, 424
    d.ellipse([rsx - 50, rsy - 50, rsx + 50, rsy + 50], fill=(20, 22, 28, 255), outline=(120, 128, 140, 255), width=2)
    d.ellipse([rsx - 36, rsy - 36, rsx + 36, rsy + 36], fill=(42, 46, 56, 255), outline=(170, 178, 190, 255), width=2)

    stx, sty = 738, 474
    d.rounded_rectangle([stx - 18, sty - 10, stx + 18, sty + 10], radius=8, fill=(44, 48, 58, 255), outline=(185, 192, 205, 255), width=2)
    _draw_centered_text(d, stx, sty, "STR", ImageFont.truetype(str(font_path), 11), (235, 240, 245, 255))

    if with_callouts:
        def draw_callout(pts):
            d.line(pts, fill=(0, 0, 0, 210), width=9, joint="curve")
            d.line(pts, fill=(195, 205, 220, 255), width=3, joint="curve")

        draw_callout([(26, 107), (185, 107), (185, 138)])
        draw_callout([(26, 161), (165, 161), (165, 168)])
        draw_callout([(26, 220), (112, 220), (112, 474), (272, 474)])
        draw_callout([(26, 272), (140, 272), (140, 224), (268, 224)])
        draw_callout([(26, 324), (176, 324), (176, 272), (195, 272)])
        draw_callout([(26, 380), (132, 380), (132, 294), (212, 294)])
        draw_callout([(26, 432), (156, 432), (156, 380), (212, 380)])
        draw_callout([(26, 488), (156, 488), (156, 412), (176, 412)])
        draw_callout([(26, 542), (212, 542), (212, 444)])
        draw_callout([(26, 596), (246, 596), (246, 412)])

        draw_callout([(998, 107), (838, 107), (838, 138)])
        draw_callout([(998, 161), (860, 161), (860, 168)])
        draw_callout([(998, 270), (885, 270), (885, 242), (834, 242)])
        draw_callout([(998, 326), (900, 326), (900, 286), (878, 286)])
        draw_callout([(998, 380), (876, 380), (876, 330), (834, 330)])
        draw_callout([(998, 434), (754, 434), (754, 286), (746, 286)])
        draw_callout([(998, 487), (848, 487), (848, 424)])
        draw_callout([(998, 542), (812, 542), (812, 444)])
        draw_callout([(998, 597), (738, 597), (738, 486)])

    if size != s:
        return img.resize((size, size), Image.Resampling.LANCZOS)
    return img


def bake_buttons(font_path: Path) -> list[tuple[str, int, int, bytes]]:
    entries: list[tuple[str, int, int, bytes]] = []
    modes = [
        (
            "retro",
            True,
            {
                "a_butt": _render_face_button("B", (85, 205, 115), "bottom", font_path),
                "b_butt": _render_face_button("A", (235, 90, 85), "right", font_path),
                "x_butt": _render_face_button("Y", (245, 195, 65), "left", font_path),
                "y_butt": _render_face_button("X", (95, 175, 255), "top", font_path),
                "lb_butt": _render_shoulder_button("L1", False, "L", font_path),
                "rb_butt": _render_shoulder_button("R1", False, "R", font_path),
                "lt_butt": _render_shoulder_button("L2", True, "L", font_path),
                "rt_butt": _render_shoulder_button("R2", True, "R", font_path),
                "back_butt": _render_system_button("SELECT", font_path),
                "start_butt": _render_system_button("START", font_path),
            },
        ),
        (
            "xbox",
            False,
            {
                "a_butt": _render_face_button("A", (85, 205, 115), "bottom", font_path),
                "b_butt": _render_face_button("B", (235, 90, 85), "right", font_path),
                "x_butt": _render_face_button("X", (95, 175, 255), "left", font_path),
                "y_butt": _render_face_button("Y", (245, 195, 65), "top", font_path),
                "lb_butt": _render_shoulder_button("LB", False, "L", font_path),
                "rb_butt": _render_shoulder_button("RB", False, "R", font_path),
                "lt_butt": _render_shoulder_button("LT", True, "L", font_path),
                "rt_butt": _render_shoulder_button("RT", True, "R", font_path),
                "back_butt": _render_system_button("BACK", font_path),
                "start_butt": _render_system_button("START", font_path),
            },
        ),
    ]

    ordered_keys = [
        "a_butt", "b_butt", "x_butt", "y_butt",
        "lb_butt", "rb_butt", "lt_butt", "rt_butt",
        "back_butt", "start_butt",
    ]

    for prefix, is_retro, sprites in modes:
        sheet = Image.new("RGBA", (512, 128), (0, 0, 0, 0))
        for idx, k in enumerate(ordered_keys):
            spr = sprites[k]
            col, row = idx % 8, idx // 8
            sheet.paste(spr, (col * 64, row * 64))
            entries.append((f"{prefix}/{k}", 64, 64, spr.tobytes()))
        entries.append((f"{prefix}/atlas", 512, 128, sheet.tobytes()))

        diag_1024 = _render_rp6_diagram(1024, True, is_retro, font_path)
        diag_clean = _render_rp6_diagram(1024, False, is_retro, font_path)
        diag_512 = _render_rp6_diagram(512, True, is_retro, font_path)
        entries.append((f"{prefix}/controller", 1024, 1024, diag_1024.tobytes()))
        entries.append((f"{prefix}/controller_clean", 1024, 1024, diag_clean.tobytes()))
        entries.append((f"{prefix}/controller_512", 512, 512, diag_512.tobytes()))

    return entries


def write_rp6_pak(out_path: Path, items: list[tuple[str, int, int, bytes]], level: int = 6) -> None:
    entry_count = len(items)
    toc_offset = 16
    payload_offset = toc_offset + entry_count * 64

    toc_buf = bytearray()
    payload_buf = bytearray()
    cur_off = payload_offset

    for name, w, h, raw in items:
        name_bytes = name.encode("ascii")
        if len(name_bytes) > 31:
            raise ValueError(f"PAK entry name too long: {name}")
        raw_sz = len(raw)
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        comp = zlib.compress(raw, level)
        comp_sz = len(comp)

        toc_buf += struct.pack(
            "<32sHHIIIIIII",
            name_bytes,
            w,
            h,
            1,  # RGBA8
            1,  # zlib
            cur_off,
            comp_sz,
            raw_sz,
            crc,
            0,
        )
        payload_buf += comp
        cur_off += comp_sz

    hdr = struct.pack("<4sIII", b"RP6P", 1, entry_count, 0)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(hdr + bytes(toc_buf) + bytes(payload_buf))


def main() -> int:
    default_repo = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Bake MiSans font atlases, metrics, and RP6 button atlases")
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR, help="Read-only GTA IV TCE directory")
    parser.add_argument("--out-dir", type=Path, default=default_repo / "build" / "assets", help="Output assets dir")
    parser.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR, help="Temp dir for TTF extraction")
    args = parser.parse_args()

    # Enforce clean-room rule: never extract TTFs inside the repository directory
    repo_resolved = default_repo.resolve()
    work_resolved = args.work_dir.resolve()
    if work_resolved == repo_resolved or repo_resolved in work_resolved.parents:
        raise RuntimeError(f"Clean-room violation: work-dir {work_resolved} must be outside repo {repo_resolved}")

    fonts_map = extract_fonts_to_tmp(args.game_dir, args.work_dir)
    codepoints = collect_required_codepoints(args.game_dir)

    atlas_med_raw, atlas_bold_raw, metrics_bin = bake_font_atlases(codepoints, fonts_map)

    args.out_dir.mkdir(parents=True, exist_ok=True)
    fonts_pak = args.out_dir / "rp6_fonts.pak"
    metrics_path = args.out_dir / "rp6_font_metrics.bin"
    buttons_pak = args.out_dir / "rp6_buttons.pak"

    write_rp6_pak(
        fonts_pak,
        [
            ("font_atlas_medium", ATLAS_SIZE, ATLAS_SIZE, atlas_med_raw),
            ("font_atlas_bold", ATLAS_SIZE, ATLAS_SIZE, atlas_bold_raw),
        ],
    )
    metrics_path.write_bytes(metrics_bin)

    btn_entries = bake_buttons(fonts_map["MiSansLatin-Bold.ttf"])
    write_rp6_pak(buttons_pak, btn_entries)

    print(f"=== MiSans Font & Button Bake Complete ===")
    print(f"Work TTF dir         : {args.work_dir}")
    print(f"Unique glyphs baked  : {len(codepoints)} / {GRID_COLS * GRID_COLS} slots")
    print(f"rp6_fonts.pak        : {fonts_pak} ({fonts_pak.stat().st_size:,} bytes)")
    print(f"rp6_font_metrics.bin : {metrics_path} ({metrics_path.stat().st_size:,} bytes)")
    print(f"rp6_buttons.pak      : {buttons_pak} ({buttons_pak.stat().st_size:,} bytes, {len(btn_entries)} entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
