#!/usr/bin/env python3
"""
tools/qa/audit_ops_resilience.py

Phase D Milestone MD.1.2 (D-D2, D-D5, D-D7, D-D8) Zero-Fake-PASS Auditor:
  1. brand_hits_0          : Zero legacy RP6 / Adreno 740 / SD8 Gen 2 / 5.5" hits across
                             all 14 MD.1.2 runtime files + positive Y700 / Adreno (TM) 840
                             (0x5143, 0x44050A31) / SM8850P (4608 MHz) identity verification.
  2. per_thread_altstack   : Per-slot static sigaltstack (>=16 KiB) in g_thread_diag[64],
                             bound in gta4_fr_register_thread(), libc sigaction(SA_SIGINFO |
                             SA_ONSTACK) for SIGSEGV/SIGABRT/SIGILL/SIGBUS with saved old_sa
                             chaining & fatal re-raise (zero raw SYS_rt_sigaction), plus
                             runtime forked crash verification ("on_altstack": true).
  3. no_snprintf           : Transitive call-graph scan of fr_crash_sig_handler and all
                             reachable helpers in flight_recorder.c proving ZERO snprintf /
                             stdio / malloc / locks / dladdr / TLS / Android log calls, plus
                             non-blocking self-pipe EFAULT memory probe on 0x025454DC.
  4. crashes_outside_saves : Hard rejection of saves/ crash paths + runtime proof that fatal
                             signals write valid crash_*.json inside crashes/ with 0 files in
                             saves/, 64 breadcrumbs, guest_eip, scr_thread_id/name, pc_rel/lr_rel.
  5. addr2line             : Real NDK llvm-addr2line symbolization of pc_rel & lr_rel from the
                             forked crash_*.json against Mach-O DWARF dSYM AND real Android
                             ARM64 ELF (-ffixed-x28 +nosve, check_y700_arm64_isa.sh SVE=0/MOPS=0/CSSC=0).
  6. vk_win_4sites         : Weak gta4_android_acquire_native_window(&gen), VkAdrenoSwapchain
                             bound_window + bound_gen, RAII ScopedNativeWindow at all 4
                             vulkan_adreno_ops.cpp acquisition sites (zero unpaired gets,
                             unlock-before-acquire lock hierarchy), generation-aware swapchain
                             recreation with ANativeWindow_release strictly after vkDestroySurfaceKHR,
                             gta4_vk_get_prewarm_progress(), and NDK ARM64 -fsyntax-only pass.
  7. bak5_atomic           : Rolling 5-backup rotation (.bak.4->.5 .. .bak.1->.2 via rename,
                             copy_file_atomic_under_wrlock(target, .bak.1), zero rename(target, bak)),
                             ordered recovery (.bak.1..5, .bak), and .tmp.<digits>/.bak* sidecar filtering.
  8. crypt_v1_v2           : GTA4RP6C v1 deterministic compatibility (tests/save_roundtrip_test.c)
                             + v2 metadata container roundtrip & HMAC tamper rejection.
  9. font_3k               : Y700 8.8" 16:10 (3040x1904, >=28px corner inset) parameterized spans
                             and line_h_norm == (36.0f * scale_y) / 1080.0f.
  10. sco_bits48_51        : Pure-Python stdlib AES-256-ECB decryption of REAL trilogy script.img
                             TOCs (IV, TLAD, TBoGT) using GTAIV.exe key @ 0xC5C73C proving all 6
                             minigame .sco names, plus g_touch_context_word bits 48..51 packing
                             without disturbing bits 0..47.
  11. uuid_heal            : .g4spv / .g4vk / VkPipelineCache {translator_abi, vendorID, deviceID,
                             driverVersion, pipelineCacheUUID[16]} validation, one-shot
                             GTA4_QA_SIMULATE_UUID_MISMATCH=1 self-healing, and lifecycle-safe
                             gta4_stream_trim_free_pages() MADV_DONTNEED reclamation.

Pure Python 3 stdlib only (zero third-party pip packages).
"""

from __future__ import annotations

import argparse
import hashlib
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

REQUIRED_GATES: Tuple[str, ...] = (
    "brand_hits_0",
    "per_thread_altstack",
    "no_snprintf",
    "crashes_outside_saves",
    "addr2line",
    "vk_win_4sites",
    "bak5_atomic",
    "crypt_v1_v2",
    "font_3k",
    "sco_bits48_51",
    "uuid_heal",
)

MD12_RUNTIME_FILES: Tuple[str, ...] = (
    "runtime/core/flight_recorder.h",
    "runtime/core/flight_recorder.c",
    "runtime/core/mem.h",
    "runtime/core/mem.c",
    "runtime/d3d9_bridge/vulkan_adreno_backend.h",
    "runtime/d3d9_bridge/vulkan_adreno_core.cpp",
    "runtime/d3d9_bridge/vulkan_adreno_ops.cpp",
    "runtime/native_overrides/rage_font.cpp",
    "runtime/rage_fixes/rage_fixes.h",
    "runtime/rage_fixes/rage_fixes.cpp",
    "runtime/win32/kernel32_shim.c",
    "runtime/win32/crypt_wintrust_ws2_shim.c",
    "runtime/win32/offline_trilogy_shim.c",
    "runtime/win32/misc_win32_shim.c",
)

EXPECTED_MINIGAME_SCOS: Tuple[Tuple[int, str, str], ...] = (
    (1, "tenpinbowl.sco", "GTA4_MINIGAME_BOWLING"),
    (2, "pool_game.sco", "GTA4_MINIGAME_POOL"),
    (3, "darts.sco", "GTA4_MINIGAME_DARTS"),
    (4, "golf.sco", "GTA4_MINIGAME_GOLF"),
    (5, "arm_wrestling.sco", "GTA4_MINIGAME_ARM_WRESTLING"),
    (6, "dancing.sco", "GTA4_MINIGAME_CLUB_DANCE"),
)


# ---------------------------------------------------------------------------
# Pure Python 3 stdlib FIPS-197 AES-256-ECB (16x rounds for GTA IV IMG v3)
# ---------------------------------------------------------------------------

_AES_SBOX: Tuple[int, ...] = (
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xb4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
)
_AES_INV_SBOX_LIST = [0] * 256
for _idx, _val in enumerate(_AES_SBOX):
    _AES_INV_SBOX_LIST[_val] = _idx
_AES_INV_SBOX: Tuple[int, ...] = tuple(_AES_INV_SBOX_LIST)


def _aes_xtime(a: int) -> int:
    return (((a << 1) ^ 0x1B) & 0xFF) if (a & 0x80) else (a << 1)


def _aes_gmul(a: int, b: int) -> int:
    p = 0
    for _ in range(8):
        if b & 1:
            p ^= a
        a = _aes_xtime(a)
        b >>= 1
    return p


_GF9: Tuple[int, ...] = tuple(_aes_gmul(i, 9) for i in range(256))
_GF11: Tuple[int, ...] = tuple(_aes_gmul(i, 11) for i in range(256))
_GF13: Tuple[int, ...] = tuple(_aes_gmul(i, 13) for i in range(256))
_GF14: Tuple[int, ...] = tuple(_aes_gmul(i, 14) for i in range(256))


def aes256_expand_key(key32: bytes) -> List[bytes]:
    if len(key32) != 32:
        raise ValueError("AES-256 key must be 32 bytes")
    w = [list(key32[i : i + 4]) for i in range(0, 32, 4)]
    rcon = 1
    for i in range(8, 60):
        t = list(w[i - 1])
        if i % 8 == 0:
            t = [_AES_SBOX[t[1]] ^ rcon, _AES_SBOX[t[2]], _AES_SBOX[t[3]], _AES_SBOX[t[0]]]
            rcon = _aes_xtime(rcon)
        elif i % 8 == 4:
            t = [_AES_SBOX[b] for b in t]
        w.append([w[i - 8][j] ^ t[j] for j in range(4)])
    return [bytes(w[4 * r] + w[4 * r + 1] + w[4 * r + 2] + w[4 * r + 3]) for r in range(15)]


def aes256_decrypt_img_v3_block(block16: bytes, round_keys: List[bytes]) -> bytes:
    """GTA IV IMG v3 decrypts each 16-byte block 16 consecutive times with AES-256-ECB."""
    inv = _AES_INV_SBOX
    gf9, gf11, gf13, gf14 = _GF9, _GF11, _GF13, _GF14
    s = list(block16)
    for _ in range(16):
        rk14 = round_keys[14]
        s = [s[i] ^ rk14[i] for i in range(16)]
        for r in range(13, 0, -1):
            s = [
                inv[s[0]],  inv[s[13]], inv[s[10]], inv[s[7]],
                inv[s[4]],  inv[s[1]],  inv[s[14]], inv[s[11]],
                inv[s[8]],  inv[s[5]],  inv[s[2]],  inv[s[15]],
                inv[s[12]], inv[s[9]],  inv[s[6]],  inv[s[3]],
            ]
            rkr = round_keys[r]
            a00 = s[0] ^ rkr[0];   a01 = s[1] ^ rkr[1];   a02 = s[2] ^ rkr[2];   a03 = s[3] ^ rkr[3]
            a10 = s[4] ^ rkr[4];   a11 = s[5] ^ rkr[5];   a12 = s[6] ^ rkr[6];   a13 = s[7] ^ rkr[7]
            a20 = s[8] ^ rkr[8];   a21 = s[9] ^ rkr[9];   a22 = s[10] ^ rkr[10]; a23 = s[11] ^ rkr[11]
            a30 = s[12] ^ rkr[12]; a31 = s[13] ^ rkr[13]; a32 = s[14] ^ rkr[14]; a33 = s[15] ^ rkr[15]
            s = [
                gf14[a00] ^ gf11[a01] ^ gf13[a02] ^ gf9[a03],
                gf9[a00]  ^ gf14[a01] ^ gf11[a02] ^ gf13[a03],
                gf13[a00] ^ gf9[a01]  ^ gf14[a02] ^ gf11[a03],
                gf11[a00] ^ gf13[a01] ^ gf9[a02]  ^ gf14[a03],
                gf14[a10] ^ gf11[a11] ^ gf13[a12] ^ gf9[a13],
                gf9[a10]  ^ gf14[a11] ^ gf11[a12] ^ gf13[a13],
                gf13[a10] ^ gf9[a11]  ^ gf14[a12] ^ gf11[a13],
                gf11[a10] ^ gf13[a11] ^ gf9[a12]  ^ gf14[a13],
                gf14[a20] ^ gf11[a21] ^ gf13[a22] ^ gf9[a23],
                gf9[a20]  ^ gf14[a21] ^ gf11[a22] ^ gf13[a23],
                gf13[a20] ^ gf9[a21]  ^ gf14[a22] ^ gf11[a23],
                gf11[a20] ^ gf13[a21] ^ gf9[a22]  ^ gf14[a23],
                gf14[a30] ^ gf11[a31] ^ gf13[a32] ^ gf9[a33],
                gf9[a30]  ^ gf14[a31] ^ gf11[a32] ^ gf13[a33],
                gf13[a30] ^ gf9[a31]  ^ gf14[a32] ^ gf11[a33],
                gf11[a30] ^ gf13[a31] ^ gf9[a32]  ^ gf14[a33],
            ]
        s = [
            inv[s[0]],  inv[s[13]], inv[s[10]], inv[s[7]],
            inv[s[4]],  inv[s[1]],  inv[s[14]], inv[s[11]],
            inv[s[8]],  inv[s[5]],  inv[s[2]],  inv[s[15]],
            inv[s[12]], inv[s[9]],  inv[s[6]],  inv[s[3]],
        ]
        rk0 = round_keys[0]
        s = [s[i] ^ rk0[i] for i in range(16)]
    return bytes(s)


def decrypt_img_v3_toc_names(img_path: pathlib.Path, round_keys: List[bytes]) -> List[str]:
    with img_path.open("rb") as fp:
        raw_hdr = fp.read(20)
        if len(raw_hdr) != 20:
            raise RuntimeError(f"{img_path}: short IMG v3 header")
        hdr = aes256_decrypt_img_v3_block(raw_hdr[:16], round_keys) + raw_hdr[16:20]
        magic = int.from_bytes(hdr[0:4], "little")
        version = int.from_bytes(hdr[4:8], "little")
        num_items = int.from_bytes(hdr[8:12], "little")
        toc_bytes = int.from_bytes(hdr[12:16], "little")
        item_sz = int.from_bytes(hdr[16:18], "little")
        if magic != 0xA94E2A52 or version != 3 or item_sz != 16:
            raise RuntimeError(
                f"{img_path}: unexpected IMG header magic=0x{magic:08x} ver={version} item_sz={item_sz}"
            )
        enc_toc = fp.read(toc_bytes)
        if len(enc_toc) != toc_bytes:
            raise RuntimeError(f"{img_path}: truncated TOC ({len(enc_toc)}/{toc_bytes})")
    dec_toc = bytearray(enc_toc)
    num_blocks = toc_bytes // 16
    for blk in range(num_blocks):
        off = blk * 16
        dec_toc[off : off + 16] = aes256_decrypt_img_v3_block(enc_toc[off : off + 16], round_keys)
    names_offset = num_items * item_sz
    if names_offset > len(dec_toc):
        raise RuntimeError(f"{img_path}: invalid TOC names offset {names_offset} > {len(dec_toc)}")
    raw_names = bytes(dec_toc[names_offset:]).split(b"\x00")
    out: List[str] = []
    for item in raw_names[:num_items]:
        if item:
            out.append(item.decode("ascii", errors="replace").lower())
    return out


# ---------------------------------------------------------------------------
# C / C++ Source Stripping & Function Body Extraction Helpers
# ---------------------------------------------------------------------------

def strip_comments_and_strings(src: str) -> str:
    """Strip C/C++ comments and replace string/char literal bodies with empty quotes."""
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*'
    )

    def _repl(match: re.Match[str]) -> str:
        tok = match.group(0)
        if tok.startswith("/*") or tok.startswith("//"):
            return "\n" * tok.count("\n") + " "
        if tok.startswith('"'):
            return '""'
        return "''"

    return pattern.sub(_repl, src)


def strip_comments_only(src: str) -> str:
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*'
    )

    def _repl(match: re.Match[str]) -> str:
        tok = match.group(0)
        if tok.startswith("/*") or tok.startswith("//"):
            return "\n" * tok.count("\n") + " "
        return tok

    return pattern.sub(_repl, src)


def extract_c_functions(clean_src: str) -> Dict[str, str]:
    """Extract top-level C function bodies {func_name: body_without_outer_braces}."""
    funcs: Dict[str, str] = {}
    sig_re = re.compile(
        r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\([^;{}]*\)\s*\{",
        re.MULTILINE,
    )
    control_kw = {"if", "for", "while", "switch", "catch"}
    pos = 0
    n = len(clean_src)
    while pos < n:
        m = sig_re.search(clean_src, pos)
        if not m:
            break
        fname = m.group(1)
        brace_open = m.end() - 1
        if fname in control_kw:
            pos = m.end()
            continue
        depth = 1
        idx = brace_open + 1
        while idx < n and depth > 0:
            ch = clean_src[idx]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
            idx += 1
        if depth == 0:
            funcs[fname] = clean_src[brace_open + 1 : idx - 1]
            pos = idx
        else:
            break
    return funcs


def check_pure_c11_headers(repo_root: pathlib.Path) -> Tuple[bool, List[str]]:
    errs: List[str] = []
    for rel in (
        "runtime/core/flight_recorder.h",
        "runtime/core/mem.h",
        "runtime/rage_fixes/rage_fixes.h",
    ):
        hp = repo_root / rel
        if not hp.is_file():
            errs.append(f"missing header: {rel}")
            continue
        txt = hp.read_text(encoding="utf-8")
        for lineno, line in enumerate(txt.splitlines(), 1):
            if "//" in line:
                errs.append(f"{rel}:{lineno}: C++ '//' comment in pure-C11 header")
            if re.search(
                r"\b(nullptr|constexpr|namespace|class|template|static_cast|reinterpret_cast)\b",
                line,
            ):
                errs.append(f"{rel}:{lineno}: C++-only keyword in pure-C11 header")
    return (len(errs) == 0), errs


# ---------------------------------------------------------------------------
# Gate Static Evaluators (parameterized on text dicts for negative self-tests)
# ---------------------------------------------------------------------------

FORBIDDEN_BRAND_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("Adreno 740", re.compile(r"Adreno\s*(?:\(TM\)\s*)?740\b", re.IGNORECASE)),
    ("0x0740", re.compile(r"\b0x0*740\b", re.IGNORECASE)),
    ("Snapdragon 8 Gen 2", re.compile(r"Snapdragon\s*8\s*Gen\s*2\b", re.IGNORECASE)),
    ("SD8 Gen 2", re.compile(r"\bSD8\s*Gen\s*2\b", re.IGNORECASE)),
    ("3190_MHz", re.compile(r"\b3190u?\b")),
    ("Users\\RP6", re.compile(r"Users\\\\+RP6\b", re.IGNORECASE)),
    ("RP6 Offline", re.compile(r"RP6\s+Offline\b", re.IGNORECASE)),
    ("rp6-handheld", re.compile(r"rp6-handheld", re.IGNORECASE)),
    ("5.5_inch", re.compile(r'5\.5"')),
    ("RP6_BTN_TAG", re.compile(r"\[RP6_BTN_TAG\]")),
)


def eval_brand_hits_0_static(file_texts: Dict[str, str]) -> Tuple[bool, Dict[str, Any]]:
    hits: List[str] = []
    for rel, txt in file_texts.items():
        for label, pat in FORBIDDEN_BRAND_PATTERNS:
            for m in pat.finditer(txt):
                lineno = txt[: m.start()].count("\n") + 1
                hits.append(f"{rel}:{lineno}:{label}:{m.group(0)}")

    k32 = file_texts.get("runtime/win32/kernel32_shim.c", "")
    cry = file_texts.get("runtime/win32/crypt_wintrust_ws2_shim.c", "")
    off = file_texts.get("runtime/win32/offline_trilogy_shim.c", "")
    msc = file_texts.get("runtime/win32/misc_win32_shim.c", "")

    required_identities = {
        "kernel32_y700_localappdata": r'"C:\\\\Users\\\\Y700\\\\AppData\\\\Local"',
        "winsock_y700_desc": r'"Y700 Offline WinSock2"',
        "winsock_y700_hostname": r'"y700-tablet"',
        "dxgi_adreno_840": r'"Adreno \(TM\) 840"',
        "dxgi_vendor_0x5143": r"\b0x5143u?\b",
        "dxgi_device_0x44050a31": r"\b0x44050A31u?\b",
        "wmi_sm8850p": r'"Snapdragon 8 Elite Gen 5"',
        "powrprof_4608_mhz": r"\b4608u?\b",
    }
    src_map = {
        "kernel32_y700_localappdata": k32,
        "winsock_y700_desc": cry,
        "winsock_y700_hostname": cry,
        "dxgi_adreno_840": off,
        "dxgi_vendor_0x5143": off,
        "dxgi_device_0x44050a31": off,
        "wmi_sm8850p": msc,
        "powrprof_4608_mhz": msc,
    }
    missing_identities = [
        key for key, pat in required_identities.items() if not re.search(pat, src_map[key])
    ]
    if not re.search(r'"Adreno \(TM\) 840"', msc):
        missing_identities.append("wmi_adreno_840")

    ok = (len(hits) == 0) and (len(missing_identities) == 0)
    return ok, {
        "forbidden_hits_count": len(hits),
        "forbidden_hits": hits,
        "missing_identities": missing_identities,
    }


def eval_per_thread_altstack_static(fr_h: str, fr_c: str) -> Tuple[bool, Dict[str, Any]]:
    clean_c = strip_comments_and_strings(fr_c)
    funcs = extract_c_functions(clean_c)

    has_min_16k = bool(re.search(r"#define\s+GTA4_FR_ALTSTACK_MIN_BYTES\s+16384u?", fr_h))
    has_slot_altstack = bool(
        re.search(
            r"(?:alignas|_Alignas)\s*\(\s*16\s*\)\s*uint8_t\s+alt_stack\s*\[\s*GTA4_FR_ALTSTACK_BYTES\s*\]",
            clean_c,
        )
    )
    reg_body = funcs.get("gta4_fr_register_thread", "")
    bind_body = funcs.get("fr_bind_thread_altstack", "")
    unreg_body = funcs.get("gta4_fr_unregister_thread", "")
    unbind_body = funcs.get("fr_unbind_thread_altstack_if_self", "")
    inst_body = funcs.get("gta4_fr_install_crash_handlers", "")

    binds_sigaltstack = (
        ("fr_bind_thread_altstack" in reg_body or "sigaltstack" in reg_body)
        and ("sigaltstack" in (reg_body + bind_body))
        and ("alt_stack" in (reg_body + bind_body))
    )
    unbinds_sigaltstack = (
        ("fr_unbind_thread_altstack_if_self" in unreg_body or "sigaltstack" in unreg_body)
        and ("sigaltstack" in (unreg_body + unbind_body))
        and ("SS_DISABLE" in (unreg_body + unbind_body))
    )
    has_sa_onstack = bool(
        re.search(r"SA_SIGINFO\s*\|\s*SA_ONSTACK|SA_ONSTACK\s*\|\s*SA_SIGINFO", inst_body)
    )
    uses_libc_sigaction = ("sigaction(" in inst_body) and ("g_fr_prev_crash_sa" in inst_body)
    no_raw_rt_sigaction = not bool(re.search(r"\bSYS_rt_sigaction\b|\b__NR_rt_sigaction\b", clean_c))
    all_4_signals = all(
        sig in clean_c for sig in ("SIGSEGV", "SIGABRT", "SIGILL", "SIGBUS")
    )
    chains_old_sa = (
        "fr_crash_chain_or_reraise" in funcs
        and "g_fr_prev_crash_sa" in funcs["fr_crash_chain_or_reraise"]
    )

    ok = all(
        (
            has_min_16k,
            has_slot_altstack,
            binds_sigaltstack,
            unbinds_sigaltstack,
            has_sa_onstack,
            uses_libc_sigaction,
            no_raw_rt_sigaction,
            all_4_signals,
            chains_old_sa,
        )
    )
    return ok, {
        "has_min_16k": has_min_16k,
        "has_slot_altstack": has_slot_altstack,
        "binds_sigaltstack": binds_sigaltstack,
        "unbinds_sigaltstack": unbinds_sigaltstack,
        "has_sa_onstack": has_sa_onstack,
        "uses_libc_sigaction": uses_libc_sigaction,
        "no_raw_rt_sigaction": no_raw_rt_sigaction,
        "all_4_signals": all_4_signals,
        "chains_old_sa": chains_old_sa,
    }


FORBIDDEN_ASYNC_SIGNAL_TOKENS: Tuple[str, ...] = (
    "snprintf",
    "vsnprintf",
    "sprintf",
    "vsprintf",
    "asprintf",
    "vasprintf",
    "printf",
    "fprintf",
    "vprintf",
    "vfprintf",
    "dprintf",
    "fopen",
    "fdopen",
    "freopen",
    "fwrite",
    "fread",
    "fflush",
    "fclose",
    "fputs",
    "puts",
    "malloc",
    "calloc",
    "realloc",
    "free",
    "aligned_alloc",
    "posix_memalign",
    "pthread_mutex_lock",
    "pthread_mutex_trylock",
    "pthread_mutex_unlock",
    "pthread_rwlock_rdlock",
    "pthread_rwlock_wrlock",
    "dladdr",
    "dl_iterate_phdr",
    "dlopen",
    "dlsym",
    "pthread_getspecific",
    "pthread_setspecific",
    "__android_log_print",
    "__android_log_write",
    "__android_log_vprint",
    "getenv",
    "setenv",
    "localtime",
    "gmtime",
)


def eval_no_snprintf_static(fr_c: str) -> Tuple[bool, Dict[str, Any]]:
    clean_c = strip_comments_and_strings(fr_c)
    funcs = extract_c_functions(clean_c)
    if "fr_crash_sig_handler" not in funcs:
        return False, {"error": "fr_crash_sig_handler not found"}

    # Build transitive closure of all internal functions reachable from fr_crash_sig_handler.
    reachable: List[str] = []
    seen: Set[str] = set()
    queue: List[str] = ["fr_crash_sig_handler"]
    call_re = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")

    while queue:
        fn = queue.pop(0)
        if fn in seen or fn not in funcs or fn == "defined":
            continue
        seen.add(fn)
        reachable.append(fn)
        for callee in call_re.findall(funcs[fn]):
            if callee in funcs and callee not in seen and callee != "defined":
                queue.append(callee)

    violations: List[str] = []
    for fn in reachable:
        body = funcs[fn]
        for bad in FORBIDDEN_ASYNC_SIGNAL_TOKENS:
            if re.search(rf"\b{re.escape(bad)}\b", body):
                violations.append(f"{fn}:{bad}")

    has_self_pipe_init = "fr_ensure_probe_pipe" in funcs and (
        "O_NONBLOCK" in funcs["fr_ensure_probe_pipe"]
    )
    has_self_pipe_probe = (
        "fr_safe_probe_read" in seen
        and "write(" in funcs.get("fr_safe_probe_read", "")
        and "read(" in funcs.get("fr_safe_probe_read", "")
    )
    probes_scr_025454dc = bool(re.search(r"0x025454DCu?", clean_c)) and (
        "FR_GTA4_VA_SCR_CUR_THREAD" in funcs["fr_crash_sig_handler"]
        or "0x025454DC" in funcs["fr_crash_sig_handler"]
    )
    has_cas_reentrancy = "__atomic_compare_exchange_n" in funcs["fr_crash_sig_handler"]

    ok = (
        len(violations) == 0
        and has_self_pipe_init
        and has_self_pipe_probe
        and probes_scr_025454dc
        and has_cas_reentrancy
    )
    return ok, {
        "reachable_crash_functions": reachable,
        "violations": violations,
        "has_self_pipe_init": has_self_pipe_init,
        "has_self_pipe_probe": has_self_pipe_probe,
        "probes_scr_025454dc": probes_scr_025454dc,
        "has_cas_reentrancy": has_cas_reentrancy,
    }


def eval_crashes_outside_saves_static(fr_c: str) -> Tuple[bool, Dict[str, Any]]:
    clean_only = strip_comments_only(fr_c)
    funcs = extract_c_functions(clean_only)
    saves_guard_body = funcs.get("fr_path_is_inside_saves_raw", "")
    has_saves_guard = all(
        ch in saves_guard_body for ch in ("'s'", "'a'", "'v'", "'e'")
    )
    apply_body = funcs.get("fr_apply_crash_dir_locked", "")
    set_body = funcs.get("gta4_fr_set_crash_dir", "")
    set_dir_checks = (
        "fr_path_is_inside_saves_raw" in apply_body
        and "fr_apply_crash_dir_locked" in set_body
    )
    handler_checks = "fr_path_is_inside_saves_raw" in funcs.get("fr_crash_sig_handler", "")
    derive_body = funcs.get("fr_derive_default_crash_dir", "")
    sibling_crashes = ('"%s/crashes"' in derive_body) and (
        "fr_path_is_inside_saves_raw" in derive_body
    )
    ok = has_saves_guard and set_dir_checks and handler_checks and sibling_crashes
    return ok, {
        "has_saves_guard": has_saves_guard,
        "set_dir_checks": set_dir_checks,
        "handler_checks": handler_checks,
        "sibling_crashes": sibling_crashes,
    }


def eval_vk_win_4sites_static(
    vk_h: str, vk_core: str, vk_ops: str
) -> Tuple[bool, Dict[str, Any]]:
    h_clean = strip_comments_and_strings(vk_h)
    core_clean = strip_comments_and_strings(vk_core)
    ops_clean = strip_comments_and_strings(vk_ops)

    has_weak_acquire = bool(
        re.search(
            r"gta4_android_acquire_native_window\s*\(\s*uint32_t\s*\*\s*out_gen\s*\)",
            h_clean,
        )
    )
    has_bound_fields = bool(
        re.search(r"ANativeWindow\s*\*\s*bound_window\s*=\s*nullptr", h_clean)
        and re.search(r"uint32_t\s+bound_gen\s*=\s*0u?", h_clean)
    )
    has_prewarm_decl = bool(
        re.search(
            r"void\s+gta4_vk_get_prewarm_progress\s*\(\s*uint32_t\s*\*\s*done_out\s*,\s*uint32_t\s*\*\s*total_out\s*\)",
            h_clean,
        )
    )
    has_prewarm_def = bool(
        re.search(
            r"void\s+gta4_vk_get_prewarm_progress\s*\(\s*uint32_t\s*\*\s*done_out\s*,\s*uint32_t\s*\*\s*total_out\s*\)",
            core_clean,
        )
    )

    # Verify ScopedNativeWindow RAII reset()/dtor calls ANativeWindow_release and all 4 sites use acquire_native_window_helper.
    has_raii_guard = bool(
        re.search(
            r"struct\s+ScopedNativeWindow\s*\{[\s\S]*?ANativeWindow_release\s*\(\s*win\s*\)[\s\S]*?~ScopedNativeWindow\s*\(\s*\)\s*\{\s*reset\s*\(\s*\)\s*;\s*\}",
            ops_clean,
        )
    )
    scoped_uses = len(
        re.findall(
            r"(?:ScopedNativeWindow\s+[A-Za-z_][A-Za-z0-9_]*|[A-Za-z_][A-Za-z0-9_]*)\s*=\s*acquire_native_window_helper\s*\(",
            ops_clean,
        )
    )
    # Outside the extern declaration and acquire_native_window_helper itself, zero direct calls to gta4_android_get_native_window!
    ops_without_helper = re.sub(
        r"static\s+ScopedNativeWindow\s+acquire_native_window_helper[\s\S]*?\n\}",
        "",
        ops_clean,
        count=1,
    )
    # Exclude top-level extern prototype declaration line `ANativeWindow *gta4_android_get_native_window(void);`
    ops_without_decl = re.sub(
        r"ANativeWindow\s*\*\s*gta4_android_get_native_window\s*\(\s*void\s*\)\s*;",
        "",
        ops_without_helper,
    )
    unpaired_raw_gets = len(re.findall(r"\bgta4_android_get_native_window\b", ops_without_decl))

    # Verify lock-order discipline: slk.unlock() appears immediately before retry acquire_native_window_helper, followed by slk.lock().
    unlock_before_retry_acquire = bool(
        re.search(
            r"slk\.unlock\s*\(\s*\)\s*;\s*win_guard\s*=\s*acquire_native_window_helper\s*\([^)]+\)\s*;\s*slk\.lock\s*\(\s*\)",
            ops_clean,
        )
    )

    # Verify generation-aware comparison in create_or_recreate_swapchain:
    gen_compare_ok = bool(
        re.search(
            r"native_win\s*!=\s*sc\.bound_window\s*\|\|\s*win_gen\s*!=\s*sc\.bound_gen",
            core_clean,
        )
    )

    # Verify DestroySurfaceKHR precedes ANativeWindow_release(old_bound) in BOTH destroy_swapchain and create_or_recreate_swapchain.
    release_after_destroy_sites = len(
        re.findall(
            r"DestroySurfaceKHR\s*\([\s\S]{0,600}?ANativeWindow_release\s*\(\s*old_bound\s*\)",
            core_clean,
        )
    )
    premature_release_before_destroy = bool(
        re.search(
            r"ANativeWindow_release\s*\(\s*(?:old_bound|sc\.bound_window)\s*\)[\s\S]{0,250}?DestroySurfaceKHR",
            core_clean,
        )
    )

    ok = (
        has_weak_acquire
        and has_bound_fields
        and has_prewarm_decl
        and has_prewarm_def
        and has_raii_guard
        and scoped_uses == 4
        and unpaired_raw_gets == 0
        and unlock_before_retry_acquire
        and gen_compare_ok
        and release_after_destroy_sites >= 2
        and not premature_release_before_destroy
    )
    return ok, {
        "has_weak_acquire": has_weak_acquire,
        "has_bound_fields": has_bound_fields,
        "has_prewarm_getter": has_prewarm_decl and has_prewarm_def,
        "has_raii_guard": has_raii_guard,
        "scoped_acquire_sites": scoped_uses,
        "unpaired_raw_gets": unpaired_raw_gets,
        "unlock_before_retry_acquire": unlock_before_retry_acquire,
        "gen_compare_ok": gen_compare_ok,
        "release_after_destroy_sites": release_after_destroy_sites,
        "premature_release_before_destroy": premature_release_before_destroy,
    }


def eval_bak5_atomic_static(k32_src: str) -> Tuple[bool, Dict[str, Any]]:
    clean = strip_comments_only(k32_src)
    funcs = extract_c_functions(clean)
    write_body = funcs.get("gta4_atomic_write_file", "")
    recover_body = funcs.get("gta4_atomic_recover_file", "")
    sidecar_body = funcs.get("is_atomic_sidecar_name", "")

    rotates_4_to_1 = bool(
        re.search(r"for\s*\(\s*int\s+b\s*=\s*4\s*;\s*b\s*>=\s*1\s*;\s*--b\s*\)", write_body)
        and '"%s.bak.%d"' in write_body
        and "rename(bak_newer, bak_older)" in write_body
    )
    copies_target_to_bak1 = bool(
        re.search(r"copy_file_atomic_under_wrlock\s*\(\s*target_path\s*,\s*bak1_path\s*\)", write_body)
    )
    never_renames_target = not bool(
        re.search(r"\brename\s*\(\s*target_path\s*,", write_body)
    )
    recovers_1_to_5_and_legacy = all(
        tok in recover_body
        for tok in ('".bak.1"', '".bak.2"', '".bak.3"', '".bak.4"', '".bak.5"', '".bak"')
    )
    filters_tmp_and_bak = (
        '".tmp."' in sidecar_body
        and "is_atomic_tmp_seq_suffix" in sidecar_body
        and '".bak"' in sidecar_body
    )
    ok = (
        rotates_4_to_1
        and copies_target_to_bak1
        and never_renames_target
        and recovers_1_to_5_and_legacy
        and filters_tmp_and_bak
    )
    return ok, {
        "rotates_4_to_1": rotates_4_to_1,
        "copies_target_to_bak1": copies_target_to_bak1,
        "never_renames_target": never_renames_target,
        "recovers_1_to_5_and_legacy": recovers_1_to_5_and_legacy,
        "filters_tmp_and_bak": filters_tmp_and_bak,
    }


def eval_font_3k_static(font_src: str) -> Tuple[bool, Dict[str, Any]]:
    clean = strip_comments_and_strings(font_src)
    has_y700_8p8 = bool(re.search(r"kY700PanelDiagInches\s*=\s*8\.8f", clean))
    has_3040x1904 = bool(
        re.search(r"kY700NativeAspect\s*=\s*3040\.0f\s*/\s*1904\.0f", clean)
    )
    has_28px_inset = bool(re.search(r"kY700SafeCornerInsetPx\s*=\s*28\.0f", clean))
    has_1080_line_h = bool(
        re.search(
            r"line_h_norm\s*=\s*\(\s*36\.0f\s*\*\s*params->scale_y\s*\)\s*/\s*1080\.0f",
            clean,
        )
    )
    no_screen_h_line_h = not bool(
        re.search(r"line_h_norm\s*=[\s\S]{0,80}?screen_h", clean)
    )
    ok = has_y700_8p8 and has_3040x1904 and has_28px_inset and has_1080_line_h and no_screen_h_line_h
    return ok, {
        "has_y700_8p8": has_y700_8p8,
        "has_3040x1904": has_3040x1904,
        "has_28px_inset": has_28px_inset,
        "has_1080_line_h": has_1080_line_h,
        "no_screen_h_line_h": no_screen_h_line_h,
    }


def eval_uuid_heal_static(vk_h: str, vk_core: str, mem_c: str) -> Tuple[bool, Dict[str, Any]]:
    h_clean = strip_comments_only(vk_h)
    core_clean = strip_comments_only(vk_core)
    mem_clean = strip_comments_only(mem_c)

    has_env_hook = '"GTA4_QA_SIMULATE_UUID_MISMATCH"' in h_clean
    has_oneshot_atomic = (
        "qa_uuid_mismatch_consumed_flag" in h_clean and "exchange(true" in h_clean
    )
    core_calls_consume = "consume_qa_simulate_uuid_mismatch()" in core_clean
    checks_5_fields = all(
        fld in core_clean
        for fld in ("translator_abi", "vendor_id", "device_id", "driver_version", "cache_uuid")
    )
    purges_on_mismatch = (
        core_clean.count("std::remove(pso_cache_path.c_str())") >= 2
        and core_clean.count("std::remove(spv_cache_path.c_str())") >= 1
        and core_clean.count("std::remove(spv_wal_path.c_str())") >= 1
        and core_clean.count("std::remove(pso_recipes_path.c_str())") >= 1
    )
    mem_trim_safe = (
        "PTHREAD_MUTEX_INITIALIZER" in mem_clean
        and "g_mem_ready" in mem_clean
        and "MADV_DONTNEED" in mem_clean
        and "dontneed_calls" in mem_clean
        and "dontneed_bytes" in mem_clean
    )
    ok = (
        has_env_hook
        and has_oneshot_atomic
        and core_calls_consume
        and checks_5_fields
        and purges_on_mismatch
        and mem_trim_safe
    )
    return ok, {
        "has_env_hook": has_env_hook,
        "has_oneshot_atomic": has_oneshot_atomic,
        "core_calls_consume": core_calls_consume,
        "checks_5_fields": checks_5_fields,
        "purges_on_mismatch": purges_on_mismatch,
        "mem_trim_safe": mem_trim_safe,
    }


def run_negative_mutation_self_checks(file_texts: Dict[str, str]) -> Tuple[bool, List[str]]:
    """Bidirectional zero-fake-PASS check: real code MUST pass and mutated broken code MUST fail."""
    failures: List[str] = []

    # 1. brand_hits_0
    if not eval_brand_hits_0_static(file_texts)[0]:
        failures.append("brand_hits_0 positive baseline failed")
    mut_files = dict(file_texts)
    mut_files["runtime/win32/offline_trilogy_shim.c"] = (
        mut_files["runtime/win32/offline_trilogy_shim.c"] + '\n/* "Adreno 740" */\n'
    )
    if eval_brand_hits_0_static(mut_files)[0]:
        failures.append("brand_hits_0 failed to detect injected Adreno 740")

    # 2. per_thread_altstack
    if not eval_per_thread_altstack_static(
        file_texts["runtime/core/flight_recorder.h"],
        file_texts["runtime/core/flight_recorder.c"],
    )[0]:
        failures.append("per_thread_altstack positive baseline failed")
    bad_fr_c = file_texts["runtime/core/flight_recorder.c"].replace("SA_ONSTACK", "0")
    if eval_per_thread_altstack_static(file_texts["runtime/core/flight_recorder.h"], bad_fr_c)[0]:
        failures.append("per_thread_altstack failed to detect missing SA_ONSTACK")

    # 3. no_snprintf
    if not eval_no_snprintf_static(file_texts["runtime/core/flight_recorder.c"])[0]:
        failures.append("no_snprintf positive baseline failed")
    bad_fr_snprintf = file_texts["runtime/core/flight_recorder.c"].replace(
        "jb.buf = g_fr_crash_json_buf;",
        'snprintf(g_fr_crash_path_buf, 16, "%d", sig); jb.buf = g_fr_crash_json_buf;',
        1,
    )
    if (
        bad_fr_snprintf == file_texts["runtime/core/flight_recorder.c"]
        or eval_no_snprintf_static(bad_fr_snprintf)[0]
    ):
        failures.append("no_snprintf failed to detect injected snprintf inside fr_crash_sig_handler")

    # 4. crashes_outside_saves
    if not eval_crashes_outside_saves_static(file_texts["runtime/core/flight_recorder.c"])[0]:
        failures.append("crashes_outside_saves positive baseline failed")
    bad_fr_saves = file_texts["runtime/core/flight_recorder.c"].replace(
        "fr_path_is_inside_saves_raw", "fr_noop_guard"
    )
    if eval_crashes_outside_saves_static(bad_fr_saves)[0]:
        failures.append("crashes_outside_saves failed to detect missing saves/ path rejection")

    # 5. vk_win_4sites
    if not eval_vk_win_4sites_static(
        file_texts["runtime/d3d9_bridge/vulkan_adreno_backend.h"],
        file_texts["runtime/d3d9_bridge/vulkan_adreno_core.cpp"],
        file_texts["runtime/d3d9_bridge/vulkan_adreno_ops.cpp"],
    )[0]:
        failures.append("vk_win_4sites positive baseline failed")
    bad_vk_ops = (
        file_texts["runtime/d3d9_bridge/vulkan_adreno_ops.cpp"]
        + "\nvoid leak_probe() { (void)gta4_android_get_native_window(); }\n"
    )
    if eval_vk_win_4sites_static(
        file_texts["runtime/d3d9_bridge/vulkan_adreno_backend.h"],
        file_texts["runtime/d3d9_bridge/vulkan_adreno_core.cpp"],
        bad_vk_ops,
    )[0]:
        failures.append("vk_win_4sites failed to detect unpaired gta4_android_get_native_window()")

    # 6. bak5_atomic
    if not eval_bak5_atomic_static(file_texts["runtime/win32/kernel32_shim.c"])[0]:
        failures.append("bak5_atomic positive baseline failed")
    bad_k32 = file_texts["runtime/win32/kernel32_shim.c"].replace(
        "copy_file_atomic_under_wrlock(target_path, bak1_path)",
        "rename(target_path, bak1_path)",
    )
    if eval_bak5_atomic_static(bad_k32)[0]:
        failures.append("bak5_atomic failed to detect destructive rename(target_path, bak1_path)")

    # 7. font_3k
    if not eval_font_3k_static(file_texts["runtime/native_overrides/rage_font.cpp"])[0]:
        failures.append("font_3k positive baseline failed")
    bad_font = file_texts["runtime/native_overrides/rage_font.cpp"].replace(
        "(36.0f * params->scale_y) / 1080.0f",
        "(36.0f * params->scale_y) / static_cast<float>(screen_h)",
    )
    if eval_font_3k_static(bad_font)[0]:
        failures.append("font_3k failed to detect screen_h division regression")

    # 8. uuid_heal
    if not eval_uuid_heal_static(
        file_texts["runtime/d3d9_bridge/vulkan_adreno_backend.h"],
        file_texts["runtime/d3d9_bridge/vulkan_adreno_core.cpp"],
        file_texts["runtime/core/mem.c"],
    )[0]:
        failures.append("uuid_heal positive baseline failed")
    bad_vk_h = file_texts["runtime/d3d9_bridge/vulkan_adreno_backend.h"].replace(
        "GTA4_QA_SIMULATE_UUID_MISMATCH", "DISABLED_HOOK"
    )
    if eval_uuid_heal_static(
        bad_vk_h,
        file_texts["runtime/d3d9_bridge/vulkan_adreno_core.cpp"],
        file_texts["runtime/core/mem.c"],
    )[0]:
        failures.append("uuid_heal failed to detect missing GTA4_QA_SIMULATE_UUID_MISMATCH")

    return (len(failures) == 0), failures


# ---------------------------------------------------------------------------
# Toolchain Discovery, Native Test Execution & Symbolization
# ---------------------------------------------------------------------------

def find_ndk_toolchain_bin() -> Optional[pathlib.Path]:
    ndk_home = os.environ.get("ANDROID_NDK_HOME")
    candidates: List[pathlib.Path] = []
    if ndk_home:
        candidates.append(pathlib.Path(ndk_home))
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
            if (tbin / "aarch64-linux-android35-clang").is_file():
                return tbin
    return None


def build_and_run_ops_test(
    repo_root: pathlib.Path, tmp_dir: pathlib.Path
) -> Tuple[bool, Dict[str, Any]]:
    c_sources = (
        "runtime/core/mem.c",
        "runtime/core/tls_seh.c",
        "runtime/core/dispatch.c",
        "runtime/core/flight_recorder.c",
        "runtime/vcomp/sched_rp6.c",
        "runtime/win32/kernel32_shim.c",
        "runtime/win32/user32_gdi32_shim.c",
        "runtime/win32/crypt_wintrust_ws2_shim.c",
        "runtime/win32/offline_trilogy_shim.c",
        "runtime/win32/misc_win32_shim.c",
        "runtime/native_overrides/zlib_ng_bridge.c",
    )
    cxx_sources = (
        "runtime/native_overrides/rage_font.cpp",
        "runtime/rage_fixes/rage_fixes.cpp",
        "tests/ops_crash_save_font_test.cpp",
    )
    zlib_inc = repo_root / "build/deps_mac/zlib-ng/include"
    zlib_lib = repo_root / "build/deps_mac/zlib-ng/lib/libz.a"
    objs: List[str] = []

    for rel in c_sources:
        obj = tmp_dir / (pathlib.Path(rel).stem + ".o")
        cmd = [
            "clang",
            "-std=c11",
            "-g",
            "-O1",
            "-fno-omit-frame-pointer",
            f"-I{repo_root}",
            f"-I{repo_root / 'runtime'}",
            f"-I{zlib_inc}",
            "-c",
            str(repo_root / rel),
            "-o",
            str(obj),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            return False, {"stage": f"compile {rel}", "stderr": res.stderr[-2000:]}
        objs.append(str(obj))

    for rel in cxx_sources:
        obj = tmp_dir / (pathlib.Path(rel).stem + ".o")
        cmd = [
            "clang++",
            "-std=c++20",
            "-g",
            "-O1",
            "-fno-omit-frame-pointer",
            f"-I{repo_root}",
            f"-I{repo_root / 'runtime'}",
            "-c",
            str(repo_root / rel),
            "-o",
            str(obj),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            return False, {"stage": f"compile {rel}", "stderr": res.stderr[-2000:]}
        objs.append(str(obj))

    bin_path = tmp_dir / "ops_crash_save_font_test"
    link_cmd = ["clang++", "-g", "-o", str(bin_path), *objs]
    if zlib_lib.is_file():
        link_cmd.append(str(zlib_lib))
    else:
        link_cmd.append("-lz")
    link_cmd.append("-lpthread")

    lres = subprocess.run(link_cmd, capture_output=True, text=True)
    if lres.returncode != 0:
        return False, {"stage": "link ops_crash_save_font_test", "stderr": lres.stderr[-2000:]}

    if sys.platform == "darwin":
        dres = subprocess.run(["dsymutil", str(bin_path)], capture_output=True, text=True)
        if dres.returncode != 0:
            return False, {"stage": "dsymutil", "stderr": dres.stderr[-1000:]}

    crash_json_path = tmp_dir / "forked_crash_dump.json"
    rres = subprocess.run(
        [str(bin_path), "--crash-json-out", str(crash_json_path)],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        timeout=60,
    )
    if rres.returncode != 0:
        return False, {
            "stage": "run ops_crash_save_font_test",
            "returncode": rres.returncode,
            "stdout": rres.stdout[-2000:],
            "stderr": rres.stderr[-2000:],
        }
    if not crash_json_path.is_file():
        return False, {"stage": "missing crash_json_out"}

    crash_data = json.loads(crash_json_path.read_text(encoding="utf-8"))
    return True, {
        "bin_path": str(bin_path),
        "crash_json_path": str(crash_json_path),
        "crash_json": crash_data,
        "stdout": rres.stdout,
    }


def build_and_run_save_roundtrip_test(
    repo_root: pathlib.Path, tmp_dir: pathlib.Path
) -> Tuple[bool, Dict[str, Any]]:
    c_sources = (
        "tests/save_roundtrip_test.c",
        "runtime/core/mem.c",
        "runtime/core/tls_seh.c",
        "runtime/core/dispatch.c",
        "runtime/core/flight_recorder.c",
        "runtime/vcomp/sched_rp6.c",
        "runtime/win32/kernel32_shim.c",
        "runtime/win32/user32_gdi32_shim.c",
        "runtime/win32/crypt_wintrust_ws2_shim.c",
        "runtime/win32/offline_trilogy_shim.c",
        "runtime/win32/misc_win32_shim.c",
    )
    stub_c = tmp_dir / "save_roundtrip_stubs.c"
    stub_c.write_text(
        "void gta4_register_rage_fixes(void) {}\n"
        "void gta4_register_m1_rage_hooks(void) {}\n"
        "void gta4_register_m2_hooks(void) {}\n",
        encoding="utf-8",
    )
    bin_path = tmp_dir / "save_roundtrip_test"
    cmd = [
        "clang",
        "-std=c11",
        "-O1",
        f"-I{repo_root}",
        f"-I{repo_root / 'runtime'}",
        *[str(repo_root / rel) for rel in c_sources],
        str(stub_c),
        "-lpthread",
        "-o",
        str(bin_path),
    ]
    cres = subprocess.run(cmd, capture_output=True, text=True)
    if cres.returncode != 0:
        return False, {"stage": "compile save_roundtrip_test", "stderr": cres.stderr[-2000:]}
    rres = subprocess.run(
        [str(bin_path)], cwd=str(repo_root), capture_output=True, text=True, timeout=60
    )
    ok = (
        rres.returncode == 0
        and "ALL SAVE_ROUNDTRIP & WIN32 HLE TESTS PASSED" in rres.stdout
    )
    return ok, {
        "returncode": rres.returncode,
        "banner_found": "ALL SAVE_ROUNDTRIP & WIN32 HLE TESTS PASSED" in rres.stdout,
    }


def run_ndk_arm64_and_addr2line_checks(
    repo_root: pathlib.Path,
    tmp_dir: pathlib.Path,
    ops_bin_path: pathlib.Path,
    crash_json: Dict[str, Any],
) -> Tuple[bool, bool, Dict[str, Any]]:
    """Returns (ndk_syntax_ok, addr2line_ok, details)."""
    tbin = find_ndk_toolchain_bin()
    if tbin is None:
        return False, False, {"error": "Android NDK 28.2 toolchain not found"}

    clang = str(tbin / "aarch64-linux-android35-clang")
    clangxx = str(tbin / "aarch64-linux-android35-clang++")
    addr2line = str(tbin / "llvm-addr2line")
    llvm_nm = str(tbin / "llvm-nm")
    isa_flags = [
        "-ffixed-x28",
        "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve",
    ]

    c_units = (
        "runtime/core/flight_recorder.c",
        "runtime/core/mem.c",
        "runtime/win32/kernel32_shim.c",
        "runtime/win32/crypt_wintrust_ws2_shim.c",
        "runtime/win32/offline_trilogy_shim.c",
        "runtime/win32/misc_win32_shim.c",
    )
    cxx_units = (
        "runtime/d3d9_bridge/vulkan_adreno_core.cpp",
        "runtime/d3d9_bridge/vulkan_adreno_ops.cpp",
        "runtime/native_overrides/rage_font.cpp",
        "runtime/rage_fixes/rage_fixes.cpp",
    )

    for rel in c_units:
        res = subprocess.run(
            [
                clang,
                "-std=c11",
                *isa_flags,
                "-fsyntax-only",
                f"-I{repo_root}",
                f"-I{repo_root / 'runtime'}",
                f"-I{repo_root / 'android/app/src/main/cpp'}",
                str(repo_root / rel),
            ],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            return False, False, {"stage": f"ndk syntax {rel}", "stderr": res.stderr[-1500:]}

    for rel in cxx_units:
        res = subprocess.run(
            [
                clangxx,
                "-std=c++20",
                *isa_flags,
                "-fsyntax-only",
                f"-I{repo_root}",
                f"-I{repo_root / 'runtime'}",
                f"-I{repo_root / 'android/app/src/main/cpp'}",
                f"-I{repo_root / 'build/deps_android/glslang/include'}",
                str(repo_root / rel),
            ],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            return False, False, {"stage": f"ndk syntax {rel}", "stderr": res.stderr[-1500:]}

    # Build real Android ARM64 ELF .so from flight_recorder.c + mem.c, verify ISA gate + ELF llvm-addr2line
    elf_so = tmp_dir / "libgta4_d12_probe.so"
    so_res = subprocess.run(
        [
            clang,
            "-std=c11",
            "-g",
            "-O1",
            "-shared",
            "-fPIC",
            *isa_flags,
            f"-I{repo_root}",
            f"-I{repo_root / 'runtime'}",
            str(repo_root / "runtime/core/flight_recorder.c"),
            str(repo_root / "runtime/core/mem.c"),
            "-Wl,--build-id=sha1",
            "-llog",
            "-o",
            str(elf_so),
        ],
        capture_output=True,
        text=True,
    )
    if so_res.returncode != 0:
        return True, False, {"stage": "ndk link probe .so", "stderr": so_res.stderr[-1500:]}

    isa_res = subprocess.run(
        ["/bin/bash", str(repo_root / "tools/qa/check_y700_arm64_isa.sh"), str(elf_so)],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
    )
    isa_ok = isa_res.returncode == 0 and "SVE=0 MOPS=0 CSSC=0" in isa_res.stdout

    nm_res = subprocess.run([llvm_nm, str(elf_so)], capture_output=True, text=True)
    elf_handler_rel = None
    for line in nm_res.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3 and parts[-1] == "fr_crash_sig_handler":
            elf_handler_rel = f"0x{parts[0]}"
            break
    if not elf_handler_rel:
        return True, False, {"stage": "llvm-nm fr_crash_sig_handler missing"}

    elf_a2l = subprocess.run(
        [addr2line, "-f", "-C", "-e", str(elf_so), elf_handler_rel],
        capture_output=True,
        text=True,
    )
    elf_a2l_ok = (
        elf_a2l.returncode == 0
        and "fr_crash_sig_handler" in elf_a2l.stdout
        and "flight_recorder.c:" in elf_a2l.stdout
    )

    # Symbolize real forked crash_dump.json pc_rel & lr_rel via NDK llvm-addr2line!
    pc_rel_int = int(str(crash_json.get("pc_rel", "0x0")), 16)
    lr_rel_int = int(str(crash_json.get("lr_rel", "0x0")), 16)
    if sys.platform == "darwin":
        dwarf_img = (
            ops_bin_path.parent
            / f"{ops_bin_path.name}.dSYM/Contents/Resources/DWARF/{ops_bin_path.name}"
        )
        pc_query = hex(0x100000000 + pc_rel_int)
        lr_query = hex(0x100000000 + lr_rel_int)
    else:
        dwarf_img = ops_bin_path
        pc_query = hex(pc_rel_int)
        lr_query = hex(lr_rel_int)

    host_a2l = subprocess.run(
        [addr2line, "-f", "-C", "-e", str(dwarf_img), pc_query, lr_query],
        capture_output=True,
        text=True,
    )
    host_a2l_ok = (
        host_a2l.returncode == 0
        and "trigger_deliberate_crash_for_addr2line" in host_a2l.stdout
        and "crash_worker_entry" in host_a2l.stdout
        and "ops_crash_save_font_test.cpp:" in host_a2l.stdout
    )

    addr2line_ok = isa_ok and elf_a2l_ok and host_a2l_ok and pc_rel_int > 0 and lr_rel_int > 0
    return True, addr2line_ok, {
        "ndk_units_checked": len(c_units) + len(cxx_units),
        "arm64_isa_gate_stdout": isa_res.stdout.strip(),
        "arm64_isa_ok": isa_ok,
        "elf_handler_rel": elf_handler_rel,
        "elf_addr2line_out": [ln.strip() for ln in elf_a2l.stdout.splitlines() if ln.strip()],
        "crash_pc_rel": crash_json.get("pc_rel"),
        "crash_lr_rel": crash_json.get("lr_rel"),
        "crash_addr2line_out": [ln.strip() for ln in host_a2l.stdout.splitlines() if ln.strip()],
    }


def verify_trilogy_script_imgs_and_sco_bits(
    repo_root: pathlib.Path, game_dir: pathlib.Path
) -> Tuple[bool, Dict[str, Any]]:
    exe_path = game_dir / "GTAIV.exe"
    if not exe_path.is_file():
        return False, {"error": f"missing GTAIV.exe at {exe_path}"}

    with exe_path.open("rb") as fp:
        fp.seek(0xC5C73C)
        aes_key = fp.read(32)
    key_sha1 = hashlib.sha1(aes_key).hexdigest()
    if key_sha1 != "dea375ef1e6ef2223a1221c2c575c47bf17efa5e":
        return False, {"error": f"unexpected AES key SHA-1 {key_sha1}"}

    rks = aes256_expand_key(aes_key)
    archives = {
        "IV": game_dir / "common/data/cdimages/script.img",
        "TLAD": game_dir / "TLAD/common/data/cdimages/script.img",
        "TBoGT": game_dir / "TBoGT/common/data/cdimages/script.img",
    }
    toc_sets: Dict[str, Set[str]] = {}
    toc_counts: Dict[str, int] = {}
    for ep, ipath in archives.items():
        if not ipath.is_file():
            return False, {"error": f"missing {ep} script.img at {ipath}"}
        names = decrypt_img_v3_toc_names(ipath, rks)
        toc_sets[ep] = set(names)
        toc_counts[ep] = len(names)

    expected_presence = {
        "tenpinbowl.sco": ("IV", "TLAD", "TBoGT"),
        "pool_game.sco": ("IV", "TLAD", "TBoGT"),
        "darts.sco": ("IV", "TLAD", "TBoGT"),
        "golf.sco": ("TBoGT",),
        "arm_wrestling.sco": ("TLAD",),
        "dancing.sco": ("TBoGT",),
    }
    proven_locations: Dict[str, List[str]] = {}
    missing_scos: List[str] = []
    for sco_name, req_eps in expected_presence.items():
        found_in = [ep for ep in ("IV", "TLAD", "TBoGT") if sco_name in toc_sets[ep]]
        proven_locations[sco_name] = found_in
        for req_ep in req_eps:
            if req_ep not in found_in:
                missing_scos.append(f"{sco_name} missing in {req_ep}")

    # Static cross-check of rage_fixes.h, rage_fixes.cpp, and TouchControlConfig.kt
    rf_h = (repo_root / "runtime/rage_fixes/rage_fixes.h").read_text(encoding="utf-8")
    rf_cpp = (repo_root / "runtime/rage_fixes/rage_fixes.cpp").read_text(encoding="utf-8")
    kt_txt = (
        repo_root / "android/app/src/main/java/com/gta4recomp/TouchControlConfig.kt"
    ).read_text(encoding="utf-8")

    enum_ok = all(
        re.search(rf"#define\s+{macro}\s+{mid}u\b", rf_h)
        for mid, _sco, macro in EXPECTED_MINIGAME_SCOS
    )
    shift_ok = bool(
        re.search(r"#define\s+GTA4_TOUCH_CTX_MINIGAME_SHIFT\s+48u\b", rf_h)
        and re.search(r"<<\s*GTA4_TOUCH_CTX_MINIGAME_SHIFT|<<\s*48", rf_cpp)
    )
    scos_in_cpp = all(
        f'"{sco[:-4]}"' in rf_cpp for _mid, sco, _macro in EXPECTED_MINIGAME_SCOS
    )
    kotlin_aligned = all(
        pat in kt_txt
        for pat in (
            "MINIGAME_BOWLING = 1",
            "MINIGAME_POOL = 2",
            "MINIGAME_DARTS = 3",
            "MINIGAME_GOLF = 4",
            "MINIGAME_ARM_WRESTLING = 5",
            "MINIGAME_CLUB_DANCE = 6",
            "ushr 48",
        )
    )

    ok = (
        len(missing_scos) == 0
        and enum_ok
        and shift_ok
        and scos_in_cpp
        and kotlin_aligned
    )
    return ok, {
        "aes_key_sha1": key_sha1,
        "script_img_toc_counts": toc_counts,
        "proven_sco_locations": proven_locations,
        "missing_scos": missing_scos,
        "enum_ok": enum_ok,
        "shift_48_ok": shift_ok,
        "kotlin_touch_aligned": kotlin_aligned,
    }


def resolve_game_dir(repo_root: pathlib.Path, cli_game_dir: Optional[str]) -> pathlib.Path:
    if cli_game_dir:
        return pathlib.Path(cli_game_dir).resolve()
    env_dir = os.environ.get("GTA4_GAME_DIR")
    if env_dir:
        return pathlib.Path(env_dir).resolve()
    return (repo_root.parent / "Grand Theft Auto IV-TCE").resolve()


def run_audit(repo_root: pathlib.Path, game_dir: pathlib.Path) -> Dict[str, Any]:
    errors: List[str] = []
    file_texts: Dict[str, str] = {}
    for rel in MD12_RUNTIME_FILES:
        fp = repo_root / rel
        if not fp.is_file():
            errors.append(f"missing required write-set file: {rel}")
        else:
            file_texts[rel] = fp.read_text(encoding="utf-8")

    c11_headers_ok, c11_errs = check_pure_c11_headers(repo_root)
    if not c11_headers_ok:
        errors.extend(c11_errs)

    neg_ok, neg_errs = (False, ["skipped due to missing files"])
    if not errors:
        neg_ok, neg_errs = run_negative_mutation_self_checks(file_texts)
        if not neg_ok:
            errors.extend(neg_errs)

    gate_details: Dict[str, Dict[str, Any]] = {}

    with tempfile.TemporaryDirectory(prefix="gta4_d12_audit_") as tmp_raw:
        tmp_dir = pathlib.Path(tmp_raw)

        ops_ok, ops_info = build_and_run_ops_test(repo_root, tmp_dir)
        if not ops_ok:
            errors.append(f"ops_crash_save_font_test failed: {ops_info}")

        srt_ok, srt_info = build_and_run_save_roundtrip_test(repo_root, tmp_dir)
        if not srt_ok:
            errors.append(f"save_roundtrip_test failed: {srt_info}")

        crash_json: Dict[str, Any] = ops_info.get("crash_json", {}) if ops_ok else {}
        ndk_syntax_ok = False
        a2l_ok = False
        ndk_a2l_info: Dict[str, Any] = {}
        if ops_ok:
            ndk_syntax_ok, a2l_ok, ndk_a2l_info = run_ndk_arm64_and_addr2line_checks(
                repo_root,
                tmp_dir,
                pathlib.Path(ops_info["bin_path"]),
                crash_json,
            )
            if not ndk_syntax_ok:
                errors.append(f"NDK ARM64 syntax check failed: {ndk_a2l_info}")
            if not a2l_ok:
                errors.append(f"addr2line / ARM64 ISA check failed: {ndk_a2l_info}")

    # Evaluate each of the 11 required gates (static + dynamic + negative self-check)
    s_brand, d_brand = eval_brand_hits_0_static(file_texts)
    gate_details["brand_hits_0"] = {
        "static_ok": s_brand,
        "dynamic_ok": ops_ok and srt_ok,
        "negative_self_check_ok": neg_ok,
        **d_brand,
        "pass": bool(s_brand and ops_ok and srt_ok and neg_ok and c11_headers_ok),
    }

    s_alt, d_alt = eval_per_thread_altstack_static(
        file_texts.get("runtime/core/flight_recorder.h", ""),
        file_texts.get("runtime/core/flight_recorder.c", ""),
    )
    dyn_alt = bool(ops_ok and crash_json.get("on_altstack") is True)
    gate_details["per_thread_altstack"] = {
        "static_ok": s_alt,
        "dynamic_ok": dyn_alt,
        **d_alt,
        "pass": bool(s_alt and dyn_alt and neg_ok),
    }

    s_nosnp, d_nosnp = eval_no_snprintf_static(
        file_texts.get("runtime/core/flight_recorder.c", "")
    )
    dyn_nosnp = bool(
        ops_ok
        and crash_json.get("scr_thread_id") == 4242
        and crash_json.get("scr_thread_name") == "tenpinbowl"
    )
    gate_details["no_snprintf"] = {
        "static_ok": s_nosnp,
        "dynamic_ok": dyn_nosnp,
        **d_nosnp,
        "pass": bool(s_nosnp and dyn_nosnp and neg_ok),
    }

    s_saves, d_saves = eval_crashes_outside_saves_static(
        file_texts.get("runtime/core/flight_recorder.c", "")
    )
    dyn_saves = bool(
        ops_ok
        and crash_json.get("signal") == 11
        and crash_json.get("guest_eip") == "0x0129BEEF"
        and isinstance(crash_json.get("breadcrumbs"), list)
        and len(crash_json.get("breadcrumbs", [])) == 64
        and crash_json.get("build_id") not in (None, "", "unknown")
    )
    gate_details["crashes_outside_saves"] = {
        "static_ok": s_saves,
        "dynamic_ok": dyn_saves,
        **d_saves,
        "breadcrumbs_captured": len(crash_json.get("breadcrumbs", [])) if ops_ok else 0,
        "pass": bool(s_saves and dyn_saves and neg_ok),
    }

    gate_details["addr2line"] = {
        "static_ok": ndk_syntax_ok,
        "dynamic_ok": a2l_ok,
        **ndk_a2l_info,
        "pass": bool(ndk_syntax_ok and a2l_ok),
    }

    s_vk, d_vk = eval_vk_win_4sites_static(
        file_texts.get("runtime/d3d9_bridge/vulkan_adreno_backend.h", ""),
        file_texts.get("runtime/d3d9_bridge/vulkan_adreno_core.cpp", ""),
        file_texts.get("runtime/d3d9_bridge/vulkan_adreno_ops.cpp", ""),
    )
    gate_details["vk_win_4sites"] = {
        "static_ok": s_vk,
        "ndk_arm64_syntax_ok": ndk_syntax_ok,
        **d_vk,
        "pass": bool(s_vk and ndk_syntax_ok and neg_ok),
    }

    s_bak5, d_bak5 = eval_bak5_atomic_static(
        file_texts.get("runtime/win32/kernel32_shim.c", "")
    )
    gate_details["bak5_atomic"] = {
        "static_ok": s_bak5,
        "dynamic_ok": bool(ops_ok and srt_ok),
        **d_bak5,
        "pass": bool(s_bak5 and ops_ok and srt_ok and neg_ok),
    }

    cry_txt = file_texts.get("runtime/win32/crypt_wintrust_ws2_shim.c", "")
    s_crypt = all(
        tok in cry_txt
        for tok in (
            "kRp6Magic",
            "ver != 1u && ver != 2u",
            "GTA4_SAVE_CONTAINER_VER",
            "gta4_crypt_protect_bytes_v2",
            "gta4_crypt_inspect_container",
        )
    )
    gate_details["crypt_v1_v2"] = {
        "static_ok": s_crypt,
        "save_roundtrip_v1_ok": srt_ok,
        "ops_v1_v2_tamper_ok": ops_ok,
        "pass": bool(s_crypt and srt_ok and ops_ok),
    }

    s_font, d_font = eval_font_3k_static(
        file_texts.get("runtime/native_overrides/rage_font.cpp", "")
    )
    gate_details["font_3k"] = {
        "static_ok": s_font,
        "dynamic_ok": ops_ok,
        **d_font,
        "pass": bool(s_font and ops_ok and neg_ok),
    }

    s_sco, d_sco = verify_trilogy_script_imgs_and_sco_bits(repo_root, game_dir)
    if not s_sco:
        errors.append(f"sco_bits48_51 decryption/check failed: {d_sco}")
    gate_details["sco_bits48_51"] = {
        "static_and_img_decrypt_ok": s_sco,
        "dynamic_ok": ops_ok,
        **d_sco,
        "pass": bool(s_sco and ops_ok),
    }

    s_uuid, d_uuid = eval_uuid_heal_static(
        file_texts.get("runtime/d3d9_bridge/vulkan_adreno_backend.h", ""),
        file_texts.get("runtime/d3d9_bridge/vulkan_adreno_core.cpp", ""),
        file_texts.get("runtime/core/mem.c", ""),
    )
    gate_details["uuid_heal"] = {
        "static_ok": s_uuid,
        "dynamic_ok": ops_ok,
        "ndk_arm64_syntax_ok": ndk_syntax_ok,
        **d_uuid,
        "pass": bool(s_uuid and ops_ok and ndk_syntax_ok and neg_ok),
    }

    truly_passing_gates = [g for g in REQUIRED_GATES if gate_details.get(g, {}).get("pass") is True]
    overall_pass = (len(truly_passing_gates) == len(REQUIRED_GATES)) and (len(errors) == 0)

    for g in REQUIRED_GATES:
        if not gate_details.get(g, {}).get("pass"):
            errors.append(f"gate failed: {g}")

    return {
        "schema_version": "2.1.0",
        "milestone": "MD.1.2",
        "pass": overall_pass,
        "gates": truly_passing_gates if overall_pass else [],
        "required_gates_count": len(REQUIRED_GATES),
        "passed_gates_count": len(truly_passing_gates),
        "c11_headers_clean": c11_headers_ok,
        "negative_self_checks_ok": neg_ok,
        "ndk_arm64_syntax_check": {
            "ran": True,
            "ok": ndk_syntax_ok,
        },
        "native_tests": {
            "ops_crash_save_font_test_pass": ops_ok,
            "save_roundtrip_test_pass": srt_ok,
        },
        "gate_details": gate_details,
        "errors": errors,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Phase D MD.1.2 operational resilience, crash dump, save & 3K font/SCO auditor"
    )
    parser.add_argument(
        "--json",
        dest="json_out",
        default=None,
        help="Path to write JSON evidence report (e.g. docs/phases/evidence/phaseD/d12.json)",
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
        help="Path to Grand Theft Auto IV-TCE directory (defaults to $GTA4_GAME_DIR or ../Grand Theft Auto IV-TCE)",
    )
    args = parser.parse_args(argv)

    repo_root = pathlib.Path(args.repo_root).resolve()
    game_dir = resolve_game_dir(repo_root, args.game_dir)
    report = run_audit(repo_root, game_dir)

    formatted = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
    if args.json_out:
        out_path = pathlib.Path(args.json_out)
        if not out_path.is_absolute():
            out_path = repo_root / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(formatted, encoding="utf-8")

    print(
        f"[MD.1.2] pass={report['pass']} gates={report['passed_gates_count']}/{report['required_gates_count']} "
        f"({', '.join(report['gates'])})"
    )
    if report["errors"]:
        for err in report["errors"]:
            print(f"  [ERROR] {err}", file=sys.stderr)
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
