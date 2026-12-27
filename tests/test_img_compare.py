#!/usr/bin/env python3
"""
tests/test_img_compare.py

Unit tests for tools/qa/img_compare.py covering:
  1. identical RGB & RGBA PNGs (all filters 0..4)
  2. light noise (passes SSIM >= 0.92, PSNR >= 28.0)
  3. heavy distortion (fails SSIM/PSNR)
  4. subrect clip detection (top-left clipped frame)
  5. symmetric 16:9 letterbox exemption on 16:10 frame
  6. dark night-sky low-variance top rows exemption
  7. unsupported PNG format rejection (grayscale / interlaced)
"""

from __future__ import annotations

import pathlib
import struct
import sys
import tempfile
import unittest
import zlib

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools" / "qa"))

import img_compare as ic  # noqa: E402


def _make_textured_rgb(w: int, h: int) -> bytearray:
    buf = bytearray(w * h * 3)
    for y in range(h):
        for x in range(w):
            i = (y * w + x) * 3
            buf[i] = (x * 7 + y * 3 + 40) & 0xFF
            buf[i + 1] = (x * 5 + y * 11 + 60) & 0xFF
            buf[i + 2] = (x * 3 + y * 13 + 80) & 0xFF
    return buf


def _make_grayscale_png(w: int, h: int) -> bytes:
    def _chunk(ct: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ct + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ct + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)  # color_type=0 (grayscale)
    raw = b"".join(b"\x00" + b"\x80" * w for _ in range(h))
    return ic.PNG_SIG + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(raw)) + _chunk(b"IEND", b"")


def _make_interlaced_png(w: int, h: int) -> bytes:
    def _chunk(ct: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ct + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ct + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 1)  # interlace=1 (Adam7)
    return ic.PNG_SIG + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(b"")) + _chunk(b"IEND", b"")


class TestImgCompare(unittest.TestCase):
    def test_1_identical_all_filters_and_rgba(self) -> None:
        w, h = 64, 40
        base = bytes(_make_textured_rgb(w, h))
        for ftype in range(5):
            png = ic.encode_png_rgb(w, h, base, color_type=2, filter_type=ftype)
            dw, dh, drgb = ic.decode_png_rgb(png)
            self.assertEqual((dw, dh), (w, h))
            self.assertEqual(drgb, base)

        rgba_png = ic.encode_png_rgb(w, h, base, color_type=6, filter_type=4)
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "a.png"
            p.write_bytes(rgba_png)
            res = ic.compare_images(p, golden_path=p)
            self.assertEqual(res["ssim"], 1.0)
            self.assertEqual(res["psnr_db"], 99.0)
            self.assertFalse(res["subrect_clip"])
            self.assertTrue(res["visual_pass"])

    def test_2_light_noise_passes(self) -> None:
        w, h = 64, 40
        base = _make_textured_rgb(w, h)
        noisy = bytearray(base)
        for i in range(0, len(noisy), 3):
            delta = 2 if (i // 3) % 2 == 0 else -2
            noisy[i] = max(0, min(255, noisy[i] + delta))
        with tempfile.TemporaryDirectory() as td:
            p_g = pathlib.Path(td) / "g.png"
            p_a = pathlib.Path(td) / "a.png"
            p_g.write_bytes(ic.encode_png_rgb(w, h, bytes(base)))
            p_a.write_bytes(ic.encode_png_rgb(w, h, bytes(noisy)))
            res = ic.compare_images(p_a, golden_path=p_g)
            self.assertGreaterEqual(res["ssim"], 0.92)
            self.assertGreaterEqual(res["psnr_db"], 28.0)
            self.assertTrue(res["visual_pass"])
            self.assertFalse(res["subrect_clip"])

    def test_3_heavy_distortion_fails(self) -> None:
        w, h = 64, 40
        base = _make_textured_rgb(w, h)
        inverted = bytes(255 - b for b in base)
        with tempfile.TemporaryDirectory() as td:
            p_g = pathlib.Path(td) / "g.png"
            p_a = pathlib.Path(td) / "a.png"
            p_g.write_bytes(ic.encode_png_rgb(w, h, bytes(base)))
            p_a.write_bytes(ic.encode_png_rgb(w, h, inverted))
            res = ic.compare_images(p_a, golden_path=p_g)
            self.assertLess(res["ssim"], 0.92)
            self.assertLess(res["psnr_db"], 28.0)
            self.assertFalse(res["visual_pass"])

    def test_4_subrect_clip_caught(self) -> None:
        w, h = 320, 200
        canvas = bytearray(w * h * 3)  # pure black
        # Draw textured content only in top-left 160x100 quadrant
        for y in range(100):
            for x in range(160):
                i = (y * w + x) * 3
                canvas[i] = 180
                canvas[i + 1] = 140
                canvas[i + 2] = 90
        clipped, reason, bbox = ic.detect_subrect_clip(w, h, bytes(canvas))
        self.assertTrue(clipped, reason)
        self.assertEqual(bbox, (0, 0, 160, 100))

    def test_5_symmetric_16_9_letterbox_exempt(self) -> None:
        w, h = 320, 200  # 16:10 (matches TB323FU 3040x1904 aspect)
        canvas = bytearray(w * h * 3)
        # Active 320x180 (exact 16:9) with symmetric 10px black bar top and bottom
        for y in range(10, 190):
            for x in range(w):
                i = (y * w + x) * 3
                canvas[i] = (x * 3 + 50) & 0xFF
                canvas[i + 1] = (y * 5 + 40) & 0xFF
                canvas[i + 2] = 120
        clipped, reason, bbox = ic.detect_subrect_clip(w, h, bytes(canvas))
        self.assertFalse(clipped, reason)
        self.assertIn("letterbox", reason)
        self.assertEqual(bbox, (0, 10, 320, 190))

    def test_6_dark_night_sky_low_variance_top_rows_exempt(self) -> None:
        w, h = 320, 200
        canvas = bytearray(w * h * 3)
        # Top 60 rows: dark night sky RGB (2, 3, 6) -> luma ~3.0 (below black_thresh=8.0, > 0.5, very low variance)
        for y in range(60):
            for x in range(w):
                i = (y * w + x) * 3
                canvas[i] = 2
                canvas[i + 1] = 3
                canvas[i + 2] = 6
        # Bottom 140 rows: full-width illuminated night city street
        for y in range(60, h):
            for x in range(w):
                i = (y * w + x) * 3
                canvas[i] = 90 + (x % 60)
                canvas[i + 1] = 80 + (y % 40)
                canvas[i + 2] = 70
        clipped, reason, _ = ic.detect_subrect_clip(w, h, bytes(canvas))
        self.assertFalse(clipped, reason)
        self.assertIn("night-sky", reason)

    def test_7_unsupported_png_formats_rejected(self) -> None:
        with self.assertRaises(ValueError):
            ic.decode_png_rgb(_make_grayscale_png(16, 16))
        with self.assertRaises(ValueError):
            ic.decode_png_rgb(_make_interlaced_png(16, 16))


if __name__ == "__main__":
    unittest.main()
