#!/usr/bin/env python3
"""
tools/qa/img_compare.py

Pure Python 3 stdlib PNG decoder (8-bit RGB/RGBA, non-interlaced, filters 0-4),
box downsampler (max width <= 760), BT.601 luma, Wang 2004 8x8 stride-4 SSIM,
RGB PSNR (capped at 99.0 dB), and subrect clip detector with exemptions for:
  - symmetric 16:9 letterbox/pillarbox on 16:10 (e.g. 3040x1904)
  - dark night-sky low-variance top rows
  - optional golden_path active bounding-box comparison

Zero third-party pip dependencies.
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import struct
import sys
import zlib
from typing import Any, Dict, List, Optional, Tuple

PNG_SIG = b"\x89PNG\r\n\x1a\n"
PSNR_CAP = 99.0


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgb(path_or_bytes: pathlib.Path | bytes) -> Tuple[int, int, bytes]:
    raw = path_or_bytes.read_bytes() if isinstance(path_or_bytes, pathlib.Path) else path_or_bytes
    if not raw.startswith(PNG_SIG):
        raise ValueError("Not a valid PNG signature")

    pos = len(PNG_SIG)
    width = height = bit_depth = color_type = comp = filt = interlace = -1
    idat_parts: List[bytes] = []
    saw_ihdr = False
    saw_iend = False

    while pos + 8 <= len(raw):
        length = struct.unpack(">I", raw[pos : pos + 4])[0]
        ctype = raw[pos + 4 : pos + 8]
        cdata = raw[pos + 8 : pos + 8 + length]
        if len(cdata) != length or pos + 12 + length > len(raw):
            raise ValueError("Truncated PNG chunk")
        pos += 12 + length

        if ctype == b"IHDR":
            if length != 13:
                raise ValueError(f"Invalid IHDR length {length}")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", cdata)
            saw_ihdr = True
        elif ctype == b"IDAT":
            idat_parts.append(cdata)
        elif ctype == b"IEND":
            saw_iend = True
            break

    if not saw_ihdr:
        raise ValueError("Missing PNG IHDR chunk")
    if not saw_iend:
        raise ValueError("Missing PNG IEND chunk")
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid PNG dimensions {width}x{height}")
    if bit_depth != 8:
        raise ValueError(f"Unsupported PNG bit_depth={bit_depth} (only 8-bit RGB/RGBA supported)")
    if color_type not in (2, 6):
        raise ValueError(f"Unsupported PNG color_type={color_type} (only RGB=2 and RGBA=6 supported)")
    if comp != 0 or filt != 0:
        raise ValueError(f"Unsupported PNG compression={comp}/filter={filt}")
    if interlace != 0:
        raise ValueError(f"Unsupported interlaced PNG (interlace={interlace})")

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    decompressed = zlib.decompress(b"".join(idat_parts))
    expected_len = height * (stride + 1)
    if len(decompressed) != expected_len:
        raise ValueError(f"Unexpected decompressed PNG size {len(decompressed)} != {expected_len}")

    src_mv = memoryview(decompressed)
    prev_row = bytearray(stride)
    cur_row = bytearray(stride)
    rgb_out = bytearray(width * height * 3)
    out_pos = 0

    for y in range(height):
        row_start = y * (stride + 1)
        ftype = src_mv[row_start]
        raw_row = src_mv[row_start + 1 : row_start + 1 + stride]

        if ftype == 0:
            cur_row[:] = raw_row
        elif ftype == 1:
            for i in range(stride):
                left = cur_row[i - bpp] if i >= bpp else 0
                cur_row[i] = (raw_row[i] + left) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                cur_row[i] = (raw_row[i] + prev_row[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = cur_row[i - bpp] if i >= bpp else 0
                up = prev_row[i]
                cur_row[i] = (raw_row[i] + ((left + up) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = cur_row[i - bpp] if i >= bpp else 0
                up = prev_row[i]
                up_left = prev_row[i - bpp] if i >= bpp else 0
                cur_row[i] = (raw_row[i] + _paeth(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"Unsupported PNG row filter {ftype} at row {y}")

        if bpp == 3:
            rgb_out[out_pos : out_pos + width * 3] = cur_row
            out_pos += width * 3
        else:
            for x in range(0, stride, 4):
                rgb_out[out_pos] = cur_row[x]
                rgb_out[out_pos + 1] = cur_row[x + 1]
                rgb_out[out_pos + 2] = cur_row[x + 2]
                out_pos += 3

        prev_row, cur_row = cur_row, prev_row

    return width, height, bytes(rgb_out)


def encode_png_rgb(width: int, height: int, rgb: bytes, color_type: int = 2, filter_type: int = 0) -> bytes:
    """Minimal pure stdlib PNG encoder (useful for unit tests and diagnostics)."""
    if color_type == 2:
        bpp = 3
        src = rgb
    elif color_type == 6:
        bpp = 4
        rgba = bytearray(width * height * 4)
        for i in range(width * height):
            rgba[i * 4] = rgb[i * 3]
            rgba[i * 4 + 1] = rgb[i * 3 + 1]
            rgba[i * 4 + 2] = rgb[i * 3 + 2]
            rgba[i * 4 + 3] = 255
        src = bytes(rgba)
    else:
        raise ValueError(f"Unsupported color_type {color_type}")

    stride = width * bpp
    scanlines = bytearray()
    prev = bytearray(stride)
    for y in range(height):
        row = src[y * stride : (y + 1) * stride]
        scanlines.append(filter_type)
        if filter_type == 0:
            scanlines.extend(row)
        elif filter_type == 1:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                scanlines.append((row[i] - left) & 0xFF)
        elif filter_type == 2:
            for i in range(stride):
                scanlines.append((row[i] - prev[i]) & 0xFF)
        elif filter_type == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                scanlines.append((row[i] - ((left + prev[i]) >> 1)) & 0xFF)
        elif filter_type == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                scanlines.append((row[i] - _paeth(left, up, up_left)) & 0xFF)
        else:
            raise ValueError(f"Unsupported filter_type {filter_type}")
        prev = bytearray(row)

    def _chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    idat = zlib.compress(bytes(scanlines), level=6)
    return PNG_SIG + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", idat) + _chunk(b"IEND", b"")


def downsample_rgb(width: int, height: int, rgb: bytes, max_width: int = 760) -> Tuple[int, int, bytes]:
    if width <= max_width:
        return width, height, rgb
    new_w = max_width
    new_h = max(1, int(round(height * (max_width / float(width)))))
    out = bytearray(new_w * new_h * 3)
    src = memoryview(rgb)
    row_stride = width * 3

    for dy in range(new_h):
        y0 = (dy * height) // new_h
        y1 = max(y0 + 1, ((dy + 1) * height) // new_h)
        for dx in range(new_w):
            x0 = (dx * width) // new_w
            x1 = max(x0 + 1, ((dx + 1) * width) // new_w)
            sr = sg = sb = cnt = 0
            for y in range(y0, y1):
                base = y * row_stride
                for x in range(x0, x1):
                    idx = base + x * 3
                    sr += src[idx]
                    sg += src[idx + 1]
                    sb += src[idx + 2]
                    cnt += 1
            oidx = (dy * new_w + dx) * 3
            out[oidx] = sr // cnt
            out[oidx + 1] = sg // cnt
            out[oidx + 2] = sb // cnt

    return new_w, new_h, bytes(out)


def rgb_to_luma_bt601(width: int, height: int, rgb: bytes) -> List[float]:
    n = width * height
    mv = memoryview(rgb)
    luma = [0.0] * n
    for i in range(n):
        idx = i * 3
        luma[i] = 0.299 * mv[idx] + 0.587 * mv[idx + 1] + 0.114 * mv[idx + 2]
    return luma


def compute_psnr_rgb(rgb1: bytes, rgb2: bytes) -> float:
    if len(rgb1) != len(rgb2):
        raise ValueError(f"RGB buffer size mismatch: {len(rgb1)} != {len(rgb2)}")
    if not rgb1:
        return PSNR_CAP
    sq_sum = 0
    mv1 = memoryview(rgb1)
    mv2 = memoryview(rgb2)
    for i in range(len(mv1)):
        d = mv1[i] - mv2[i]
        sq_sum += d * d
    if sq_sum == 0:
        return PSNR_CAP
    mse = sq_sum / float(len(mv1))
    return min(PSNR_CAP, 10.0 * math.log10((255.0 * 255.0) / mse))


def compute_ssim_wang(width: int, height: int, luma1: List[float], luma2: List[float]) -> float:
    """Wang et al. (2004) 8x8 window, stride 4 SSIM on BT.601 luma."""
    if len(luma1) != len(luma2):
        raise ValueError("Luma buffer size mismatch")
    c1 = (0.01 * 255.0) ** 2
    c2 = (0.03 * 255.0) ** 2

    def _window_ssim(xs: List[int], ys: List[int]) -> float:
        n = len(xs) * len(ys)
        sx = sy = sxx = syy = sxy = 0.0
        for y in ys:
            row = y * width
            for x in xs:
                i = row + x
                vx = luma1[i]
                vy = luma2[i]
                sx += vx
                sy += vy
                sxx += vx * vx
                syy += vy * vy
                sxy += vx * vy
        mx = sx / n
        my = sy / n
        var_x = max(0.0, sxx / n - mx * mx)
        var_y = max(0.0, syy / n - my * my)
        cov_xy = sxy / n - mx * my
        num = (2.0 * mx * my + c1) * (2.0 * cov_xy + c2)
        den = (mx * mx + my * my + c1) * (var_x + var_y + c2)
        return 1.0 if den == 0.0 else (num / den)

    if width < 8 or height < 8:
        return _window_ssim(list(range(width)), list(range(height)))

    scores: List[float] = []
    for y0 in range(0, height - 7, 4):
        ys = list(range(y0, y0 + 8))
        for x0 in range(0, width - 7, 4):
            xs = list(range(x0, x0 + 8))
            scores.append(_window_ssim(xs, ys))
    return sum(scores) / len(scores)


def compute_active_bbox(
    width: int,
    height: int,
    luma: List[float],
    black_thresh: float = 8.0,
) -> Tuple[int, int, int, int]:
    """Return inclusive-exclusive (x0, y0, x1, y1) of non-black rows/columns."""
    row_active: List[bool] = []
    for y in range(height):
        base = y * width
        row = luma[base : base + width]
        mean_y = sum(row) / width
        max_y = max(row)
        row_active.append(mean_y > black_thresh or max_y > black_thresh * 2.0)

    col_active: List[bool] = []
    for x in range(width):
        total = 0.0
        max_c = 0.0
        for y in range(height):
            v = luma[y * width + x]
            total += v
            if v > max_c:
                max_c = v
        mean_c = total / height
        col_active.append(mean_c > black_thresh or max_c > black_thresh * 2.0)

    active_ys = [y for y, ok in enumerate(row_active) if ok]
    active_xs = [x for x, ok in enumerate(col_active) if ok]
    if not active_ys or not active_xs:
        return (0, 0, 0, 0)
    return (active_xs[0], active_ys[0], active_xs[-1] + 1, active_ys[-1] + 1)


def _strip_stats(width: int, luma: List[float], y0: int, y1: int) -> Tuple[float, float]:
    if y1 <= y0:
        return 0.0, 0.0
    total = 0.0
    sq = 0.0
    cnt = (y1 - y0) * width
    for y in range(y0, y1):
        base = y * width
        for x in range(width):
            v = luma[base + x]
            total += v
            sq += v * v
    mean = total / cnt
    var = max(0.0, sq / cnt - mean * mean)
    return mean, var


def detect_subrect_clip(
    width: int,
    height: int,
    rgb: bytes,
    golden_bbox: Optional[Tuple[int, int, int, int]] = None,
    black_thresh: float = 8.0,
) -> Tuple[bool, str, Tuple[int, int, int, int]]:
    luma = rgb_to_luma_bt601(width, height, rgb)
    x0, y0, x1, y1 = compute_active_bbox(width, height, luma, black_thresh=black_thresh)
    bbox = (x0, y0, x1, y1)

    if x1 <= x0 or y1 <= y0:
        return True, "entire frame is black", bbox

    left = x0
    top = y0
    right = width - x1
    bottom = height - y1
    active_w = x1 - x0
    active_h = y1 - y0
    total_area = float(width * height)
    active_area = float(active_w * active_h)

    # Compare against golden active bounding box if provided
    if golden_bbox is not None:
        gx0, gy0, gx1, gy1 = golden_bbox
        g_area = float(max(1, (gx1 - gx0) * (gy1 - gy0)))
        edge_tol_x = max(6, int(0.05 * width))
        edge_tol_y = max(6, int(0.05 * height))
        shrunk = (
            x0 - gx0 > edge_tol_x
            or y0 - gy0 > edge_tol_y
            or gx1 - x1 > edge_tol_x
            or gy1 - y1 > edge_tol_y
        )
        if shrunk and active_area < 0.85 * g_area:
            return True, f"active bbox {bbox} shrunk vs golden {golden_bbox}", bbox
        return False, "active bbox matches golden", bbox

    # No clipping if margins are tiny
    margin_tol_x = max(4, int(0.03 * width))
    margin_tol_y = max(4, int(0.03 * height))
    if left <= margin_tol_x and right <= margin_tol_x and top <= margin_tol_y and bottom <= margin_tol_y:
        return False, "full frame active", bbox

    # Exemption 1: symmetric 16:9 letterbox/pillarbox on 16:10 (e.g. 3040x1904)
    frame_ar = width / float(height)
    active_ar = active_w / float(active_h)
    sym_tb = abs(top - bottom) <= max(4, int(0.03 * height)) and left <= margin_tol_x and right <= margin_tol_x
    sym_lr = abs(left - right) <= max(4, int(0.03 * width)) and top <= margin_tol_y and bottom <= margin_tol_y
    if sym_tb and (1.50 <= frame_ar <= 1.70) and (1.68 <= active_ar <= 1.88):
        return False, f"exempt symmetric 16:9 letterbox (active_ar={active_ar:.3f})", bbox
    if sym_lr and (1.28 <= active_ar <= 1.88):
        return False, f"exempt symmetric pillarbox (active_ar={active_ar:.3f})", bbox

    # Exemption 2: dark night-sky low-variance top rows (full width content below, not pure-zero clip)
    if (
        top > margin_tol_y
        and bottom <= margin_tol_y
        and left <= margin_tol_x
        and right <= margin_tol_x
    ):
        top_mean, top_var = _strip_stats(width, luma, 0, top)
        if top_mean > 0.5 and top_var <= 25.0:
            return False, f"exempt dark night-sky top rows (mean={top_mean:.2f}, var={top_var:.2f})", bbox

    # Otherwise flag asymmetric / small-subrect clipping
    if active_area < 0.85 * total_area or right > max(8, int(0.08 * width)) or bottom > max(8, int(0.08 * height)):
        return True, f"subrect clip detected bbox={bbox} frame={width}x{height} ratio={active_area/total_area:.3f}", bbox

    return False, "minor border margin within tolerance", bbox


def compare_images(
    actual_path: pathlib.Path,
    golden_path: Optional[pathlib.Path] = None,
    max_width: int = 760,
    ssim_min: float = 0.92,
    psnr_min: float = 28.0,
) -> Dict[str, Any]:
    aw, ah, argb = decode_png_rgb(actual_path)
    aw_s, ah_s, argb_s = downsample_rgb(aw, ah, argb, max_width=max_width)

    golden_bbox: Optional[Tuple[int, int, int, int]] = None
    ssim_val: Optional[float] = None
    psnr_val: Optional[float] = None
    visual_ok: Optional[bool] = None

    if golden_path is not None:
        gw, gh, grgb = decode_png_rgb(golden_path)
        gw_s, gh_s, grgb_s = downsample_rgb(gw, gh, grgb, max_width=max_width)
        if (aw_s, ah_s) != (gw_s, gh_s):
            raise ValueError(f"Dimension mismatch after downsample: {(aw_s, ah_s)} vs {(gw_s, gh_s)}")
        gluma_s = rgb_to_luma_bt601(gw_s, gh_s, grgb_s)
        aluma_s = rgb_to_luma_bt601(aw_s, ah_s, argb_s)
        golden_bbox = compute_active_bbox(gw_s, gh_s, gluma_s)
        ssim_val = round(compute_ssim_wang(aw_s, ah_s, aluma_s, gluma_s), 6)
        psnr_val = round(compute_psnr_rgb(argb_s, grgb_s), 4)
        visual_ok = (ssim_val >= ssim_min) and (psnr_val >= psnr_min)

    clipped, clip_reason, actual_bbox = detect_subrect_clip(
        aw_s, ah_s, argb_s, golden_bbox=golden_bbox
    )

    return {
        "actual_size": [aw, ah],
        "compared_size": [aw_s, ah_s],
        "active_bbox": list(actual_bbox),
        "golden_bbox": list(golden_bbox) if golden_bbox is not None else None,
        "subrect_clip": clipped,
        "clip_reason": clip_reason,
        "ssim": ssim_val,
        "psnr_db": psnr_val,
        "ssim_min": ssim_min,
        "psnr_min": psnr_min,
        "visual_pass": visual_ok,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Pure stdlib PNG/SSIM/PSNR/subrect comparator")
    parser.add_argument("actual", type=pathlib.Path)
    parser.add_argument("--golden", type=pathlib.Path)
    parser.add_argument("--max-width", type=int, default=760)
    parser.add_argument("--ssim-min", type=float, default=0.92)
    parser.add_argument("--psnr-min", type=float, default=28.0)
    args = parser.parse_args(argv)

    try:
        res = compare_images(
            args.actual,
            golden_path=args.golden,
            max_width=args.max_width,
            ssim_min=args.ssim_min,
            psnr_min=args.psnr_min,
        )
    except Exception as exc:
        print(json.dumps({"error": str(exc)}), file=sys.stderr)
        return 3

    print(json.dumps(res, indent=2))
    if res["subrect_clip"]:
        return 1
    if res["visual_pass"] is False:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
