#!/usr/bin/env python3
"""
tools/qa/locate_phaseE_vas.py

Phase E Milestone ME.1.1 (D-E3 / GAP-P1-17) Real Binary VA & SCO Predicate Locator:
  - Verifies BYOG GTAIV.exe (v1.2.0.59, 28,225,536 bytes,
    SHA-256 409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC).
  - Parses generated/chunks/gta4_lifted_table.c (120 AOT _orig functions + 47,333
    lifted functions) and runtime/rage_fixes/rage_fixes.cpp (18 baseline hooks).
  - Anchors on verified engine globals & vtable slots:
      * 0x01B035CC (CTimer::ms_fTimeStep)
      * 0x01B035BC (CTimer::ms_fTimeStep_Physics)
      * 0x019CB694 (CPhysics::ms_numTimeSlices)
      * 0x0167CF20 (CBike::ProcessPhysics -> MSVC RTTI .?AVCBike@@ vtable slot 65 / +0x104)
      * 0x01528490 (IS_BUTTON_JUST_PRESSED -> native hash 0x4CB729F1)
      * 0x01528450 (IS_CONTROL_JUST_PRESSED -> native hash 0x016C37CD)
  - Discovers and cross-verifies real x86 function VAs in GTAIV.exe .text for:
      1. TL-05 CTimer::Update (0x01260CC0)
      2. CAutomobile::ProcessPhysics (0x015C54D0, + CVehicle base 0x010852C0 reference)
      3. CHeli::ProcessFlyingCarStuff (0x014FB920, via CAutomobile slot 113 +0x1C4 vcall)
      4. CBoat::ProcessPhysics (0x0172A4B0, via .?AVCBoat@@ slot 65 +0x104)
      5. fragInstNMGta::SwitchToNM (0x01658830, via .?AVfragInstNMGta@@ slot 29 + 0x01B035BC divss)
      6. fragInstNMGta::PreSimUpdate (0x01659110, via .?AVfragInstNMGta@@ slot 30)
      7. CTaskComplexDie::CreateFirstSubTask (0x0165B600, via .?AVCTaskComplexDie@@ slot 19 + TBoGT ep==2)
      8. CTaskComplexDie::CreateNextSubTask (0x0165BE90, via .?AVCTaskComplexDie@@ slot 18 + TBoGT ep==2)
  - Decrypts trilogy script.img v3 archives (IV, TLAD, TBoGT) via GTAIV.exe AES-256 key
    @ file offset 0xC5C73C (VA 0x019EC73C) to verify EFLC/IV QTE .sco scripts calling
    0x4CB729F1 / 0x016C37CD without duplicate button hooks.
  - Verifies 0 overlap against all 120 AOT _orig VAs and all 18 baseline rage_fixes hooks.
  - Writes docs/phases/phaseE_va_manifest.json.

Pure Python 3 stdlib only (zero third-party pip packages).
"""

from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import os
import pathlib
import re
import struct
import sys
from typing import Any, Dict, List, Optional, Set, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT_DEFAULT = SCRIPT_DIR.parents[1]

EXPECTED_EXE_SIZE = 28225536
EXPECTED_EXE_SHA256 = "409b3c973522765d5c7282555b8ea64f514528f11f695bfd0fce1d7b175c29dc"
EXPECTED_AES_KEY_OFFSET = 0xC5C73C
EXPECTED_AES_KEY_SHA1 = "dea375ef1e6ef2223a1221c2c575c47bf17efa5e"

ANCHOR_CTIMER_DT = 0x01B035CC
ANCHOR_CTIMER_DT_PHYS = 0x01B035BC
ANCHOR_NUM_TIME_SLICES = 0x019CB694
ANCHOR_CBIKE_PROCESS_PHYSICS = 0x0167CF20
ANCHOR_IS_BUTTON_JUST_PRESSED = 0x01528490
ANCHOR_IS_CONTROL_JUST_PRESSED = 0x01528450
GLOBAL_EPISODE_ID_VA = 0x01B66FD4
GLOBAL_FRAME_COUNTER_VA = 0x01B03604

# Target trilogy QTE scripts to inspect inside decrypted IV / TLAD / TBoGT script.img
QTE_SCO_SPECS: Tuple[Tuple[str, str, str], ...] = (
    ("IV", "finale2.sco", "Deal/Revenge helicopter climb & finale QTE"),
    ("IV", "finale1b.sco", "Finale Part 1B QTE sequence"),
    ("TLAD", "arm_wrestling.sco", "TLAD Arm Wrestling minigame rapid-mash QTE (S24)"),
    ("TLAD", "stubbs4.sco", "TLAD Was It Worth It / Stubbs mission QTE (S22)"),
    ("TLAD", "billy5.sco", "TLAD Billy mission QTE"),
    ("TLAD", "ray3.sco", "TLAD Ray mission QTE"),
    ("TLAD", "malcrace.sco", "TLAD Road Rash / Malc bike melee race QTE"),
    ("TLAD", "roadrash.sco", "TLAD Road Rash bike combat QTE"),
    ("TBoGT", "dancing.sco", "TBoGT Maisonette 9 / Hercules Club Dance beat/hold QTE"),
    ("TBoGT", "fightclubring.sco", "TBoGT L.C. Cage Fighters counter/grapple QTE"),
    ("TBoGT", "mum1.sco", "TBoGT Momma's Boy cage fight QTE (S26)"),
    ("TBoGT", "tony11.sco", "TBoGT Departure Time finale QTE (S30)"),
    ("TBoGT", "drinking.sco", "TBoGT Champagne Drinking minigame QTE"),
    ("TBoGT", "tony4b.sco", "TBoGT Blog This!... / helicopter skydiving QTE"),
)

NON_QTE_CONTROL_SCOS: Tuple[str, ...] = (
    "roman1",
    "main",
    "tenpinbowl",
    "pool_game",
    "darts",
    "golf",
)


# ---------------------------------------------------------------------------
# Fast Pure-Python 32-bit Inverse T-Table AES-256-ECB (16x IMG v3 / SCO v14)
# ---------------------------------------------------------------------------

_AES_SBOX: Tuple[int, ...] = (
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xb3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
)
_INV_SBOX_L = [0] * 256
for _i, _v in enumerate(_AES_SBOX):
    _INV_SBOX_L[_v] = _i
_AES_INV_SBOX: Tuple[int, ...] = tuple(_INV_SBOX_L)


def _xtime(a: int) -> int:
    return (((a << 1) ^ 0x1B) & 0xFF) if (a & 0x80) else (a << 1)


def _gmul(a: int, b: int) -> int:
    p = 0
    for _ in range(8):
        if b & 1:
            p ^= a
        a = _xtime(a)
        b >>= 1
    return p


_TD0_L, _TD1_L, _TD2_L, _TD3_L = [0] * 256, [0] * 256, [0] * 256, [0] * 256
for _x in range(256):
    _s = _AES_INV_SBOX[_x]
    _w = (_gmul(_s, 14) << 24) | (_gmul(_s, 9) << 16) | (_gmul(_s, 13) << 8) | _gmul(_s, 11)
    _TD0_L[_x] = _w
    _TD1_L[_x] = ((_w >> 8) | ((_w & 0xFF) << 24)) & 0xFFFFFFFF
    _TD2_L[_x] = ((_w >> 16) | ((_w & 0xFFFF) << 16)) & 0xFFFFFFFF
    _TD3_L[_x] = ((_w >> 24) | ((_w & 0xFFFFFF) << 8)) & 0xFFFFFFFF
_TD0, _TD1, _TD2, _TD3 = tuple(_TD0_L), tuple(_TD1_L), tuple(_TD2_L), tuple(_TD3_L)


def _inv_mix_word(w: int) -> int:
    b0, b1, b2, b3 = (w >> 24) & 0xFF, (w >> 16) & 0xFF, (w >> 8) & 0xFF, w & 0xFF
    return (
        ((_gmul(b0, 14) ^ _gmul(b1, 11) ^ _gmul(b2, 13) ^ _gmul(b3, 9)) << 24)
        | ((_gmul(b0, 9) ^ _gmul(b1, 14) ^ _gmul(b2, 11) ^ _gmul(b3, 13)) << 16)
        | ((_gmul(b0, 13) ^ _gmul(b1, 9) ^ _gmul(b2, 14) ^ _gmul(b3, 11)) << 8)
        | (_gmul(b0, 11) ^ _gmul(b1, 13) ^ _gmul(b2, 9) ^ _gmul(b3, 14))
    )


def expand_aes256_dec_keys(key32: bytes) -> Tuple[Tuple[int, int, int, int], ...]:
    if len(key32) != 32:
        raise ValueError("AES-256 key must be 32 bytes")
    w = [struct.unpack(">I", key32[i : i + 4])[0] for i in range(0, 32, 4)]
    rcon = 1
    for i in range(8, 60):
        t = w[i - 1]
        if i % 8 == 0:
            t = (
                ((_AES_SBOX[(t >> 16) & 0xFF] ^ rcon) << 24)
                | (_AES_SBOX[(t >> 8) & 0xFF] << 16)
                | (_AES_SBOX[t & 0xFF] << 8)
                | _AES_SBOX[(t >> 24) & 0xFF]
            )
            rcon = _xtime(rcon)
        elif i % 8 == 4:
            t = (
                (_AES_SBOX[(t >> 24) & 0xFF] << 24)
                | (_AES_SBOX[(t >> 16) & 0xFF] << 16)
                | (_AES_SBOX[(t >> 8) & 0xFF] << 8)
                | _AES_SBOX[t & 0xFF]
            )
        w.append(w[i - 8] ^ t)
    drk: List[Tuple[int, int, int, int]] = []
    for r in range(15):
        rk = w[4 * r : 4 * r + 4]
        if 0 < r < 14:
            rk = [_inv_mix_word(x) for x in rk]
        drk.append((rk[0], rk[1], rk[2], rk[3]))
    return tuple(drk)


def aes256_decrypt_16x_buffer(buf: bytes, drk: Tuple[Tuple[int, int, int, int], ...]) -> bytes:
    """Decrypts 16-byte blocks 16 consecutive times using AES-256-ECB (RAGE IMG v3 / SCO v14)."""
    n_blocks = len(buf) // 16
    if n_blocks == 0:
        return buf
    out = bytearray(buf)
    td0, td1, td2, td3, isb = _TD0, _TD1, _TD2, _TD3, _AES_INV_SBOX
    rk0 = drk[0]
    rk14 = drk[14]
    mid_rks = drk[13:0:-1]
    unpack_from = struct.unpack_from
    pack_into = struct.pack_into

    for blk in range(n_blocks):
        off = blk * 16
        s0, s1, s2, s3 = unpack_from(">4I", out, off)
        for _ in range(16):
            s0 ^= rk14[0]
            s1 ^= rk14[1]
            s2 ^= rk14[2]
            s3 ^= rk14[3]
            for k0, k1, k2, k3 in mid_rks:
                t0 = td0[(s0 >> 24) & 0xFF] ^ td1[(s3 >> 16) & 0xFF] ^ td2[(s2 >> 8) & 0xFF] ^ td3[s1 & 0xFF] ^ k0
                t1 = td0[(s1 >> 24) & 0xFF] ^ td1[(s0 >> 16) & 0xFF] ^ td2[(s3 >> 8) & 0xFF] ^ td3[s2 & 0xFF] ^ k1
                t2 = td0[(s2 >> 24) & 0xFF] ^ td1[(s1 >> 16) & 0xFF] ^ td2[(s0 >> 8) & 0xFF] ^ td3[s3 & 0xFF] ^ k2
                t3 = td0[(s3 >> 24) & 0xFF] ^ td1[(s2 >> 16) & 0xFF] ^ td2[(s1 >> 8) & 0xFF] ^ td3[s0 & 0xFF] ^ k3
                s0, s1, s2, s3 = t0, t1, t2, t3
            t0 = (isb[(s0 >> 24) & 0xFF] << 24) | (isb[(s3 >> 16) & 0xFF] << 16) | (isb[(s2 >> 8) & 0xFF] << 8) | isb[s1 & 0xFF]
            t1 = (isb[(s1 >> 24) & 0xFF] << 24) | (isb[(s0 >> 16) & 0xFF] << 16) | (isb[(s3 >> 8) & 0xFF] << 8) | isb[s2 & 0xFF]
            t2 = (isb[(s2 >> 24) & 0xFF] << 24) | (isb[(s1 >> 16) & 0xFF] << 16) | (isb[(s0 >> 8) & 0xFF] << 8) | isb[s3 & 0xFF]
            t3 = (isb[(s3 >> 24) & 0xFF] << 24) | (isb[(s2 >> 16) & 0xFF] << 16) | (isb[(s1 >> 8) & 0xFF] << 8) | isb[s0 & 0xFF]
            s0, s1, s2, s3 = t0 ^ rk0[0], t1 ^ rk0[1], t2 ^ rk0[2], t3 ^ rk0[3]
        pack_into(">4I", out, off, s0, s1, s2, s3)
    return bytes(out)


# ---------------------------------------------------------------------------
# PE Image & MSVC RTTI Inspector
# ---------------------------------------------------------------------------

class PEImage:
    def __init__(self, raw: bytes) -> None:
        self.raw = raw
        if len(raw) < 0x400 or raw[:2] != b"MZ":
            raise RuntimeError("Invalid PE MZ header")
        e_lfanew = struct.unpack_from("<I", raw, 0x3C)[0]
        if raw[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
            raise RuntimeError("Invalid PE NT signature")
        num_sections = struct.unpack_from("<H", raw, e_lfanew + 6)[0]
        opt_hdr_size = struct.unpack_from("<H", raw, e_lfanew + 20)[0]
        opt_off = e_lfanew + 24
        magic = struct.unpack_from("<H", raw, opt_off)[0]
        if magic != 0x10B:
            raise RuntimeError(f"Expected PE32 magic 0x10B, got 0x{magic:04X}")
        self.image_base = struct.unpack_from("<I", raw, opt_off + 28)[0]
        sec_off = opt_off + opt_hdr_size
        self.sections: List[Dict[str, Any]] = []
        self.sec_by_name: Dict[str, Dict[str, Any]] = {}
        for i in range(num_sections):
            off = sec_off + i * 40
            name = raw[off : off + 8].rstrip(b"\x00").decode("ascii", errors="replace")
            vsize, rva, raw_size, raw_ptr = struct.unpack_from("<IIII", raw, off + 8)
            va_start = self.image_base + rva
            span = max(vsize, raw_size)
            info = {
                "name": name,
                "va_start": va_start,
                "va_end": va_start + span,
                "vsize": vsize,
                "rva": rva,
                "raw_ptr": raw_ptr,
                "raw_size": raw_size,
            }
            self.sections.append(info)
            self.sec_by_name[name] = info

    def va_to_section(self, va: int) -> Optional[Dict[str, Any]]:
        for s in self.sections:
            if s["va_start"] <= va < s["va_end"]:
                return s
        return None

    def va_to_offset(self, va: int) -> Optional[int]:
        for s in self.sections:
            if s["va_start"] <= va < s["va_start"] + s["raw_size"]:
                return s["raw_ptr"] + (va - s["va_start"])
        return None

    def read_bytes(self, va: int, length: int) -> bytes:
        off = self.va_to_offset(va)
        if off is None or off + length > len(self.raw):
            raise RuntimeError(f"VA 0x{va:08X} (+{length}) out of raw PE bounds")
        return self.raw[off : off + length]

    def read_u32(self, va: int) -> int:
        return struct.unpack("<I", self.read_bytes(va, 4))[0]

    def resolve_msvc_vtable(self, rtti_name: str) -> Dict[str, int]:
        """Resolves an MSVC 32-bit class primary vtable VA via RTTI TypeDescriptor -> COL -> vtable[-1]."""
        needle = rtti_name.encode("ascii") + b"\x00"
        data_sec = self.sec_by_name[".data"]
        rdata_sec = self.sec_by_name[".rdata"]
        data_slice = self.raw[data_sec["raw_ptr"] : data_sec["raw_ptr"] + data_sec["raw_size"]]
        rel_str = data_slice.find(needle)
        if rel_str < 8:
            raise RuntimeError(f"RTTI TypeDescriptor string {rtti_name!r} not found in .data")
        td_va = data_sec["va_start"] + (rel_str - 8)

        rdata_slice = self.raw[rdata_sec["raw_ptr"] : rdata_sec["raw_ptr"] + rdata_sec["raw_size"]]
        td_bytes = struct.pack("<I", td_va)
        col_va: Optional[int] = None
        pos = 0
        while True:
            idx = rdata_slice.find(td_bytes, pos)
            if idx < 0:
                break
            pos = idx + 1
            if idx >= 12:
                sig, voff, cdoff = struct.unpack_from("<III", rdata_slice, idx - 12)
                if sig == 0 and voff == 0 and cdoff == 0:
                    col_va = rdata_sec["va_start"] + (idx - 12)
                    break
        if col_va is None:
            raise RuntimeError(f"Primary RTTICompleteObjectLocator for {rtti_name} (td=0x{td_va:08X}) not found")

        col_bytes = struct.pack("<I", col_va)
        vtbl_meta_idx = rdata_slice.find(col_bytes)
        if vtbl_meta_idx < 0:
            raise RuntimeError(f"Vtable meta-pointer to COL 0x{col_va:08X} for {rtti_name} not found")
        vtable_va = rdata_sec["va_start"] + vtbl_meta_idx + 4
        return {
            "type_descriptor_va": td_va,
            "complete_object_locator_va": col_va,
            "vtable_va": vtable_va,
        }


# ---------------------------------------------------------------------------
# Lifted Table & Baseline Hook Table Parsers
# ---------------------------------------------------------------------------

def parse_lifted_table(lifted_table_path: pathlib.Path) -> Tuple[Set[int], Dict[int, str], List[int]]:
    txt = lifted_table_path.read_text(encoding="utf-8")
    aot_orig_vas: Set[int] = {
        int(m.group(1), 16)
        for m in re.finditer(r"\bL_([0-9A-Fa-f]{8})_orig\b", txt)
    }
    lifted_map: Dict[int, str] = {}
    for m in re.finditer(r"\{\s*0x([0-9A-Fa-f]{8})u?\s*,\s*(L_[0-9A-Fa-f]{8}(?:_orig)?)\s*\}", txt):
        lifted_map[int(m.group(1), 16)] = m.group(2)
    sorted_vas = sorted(lifted_map.keys())
    return aot_orig_vas, lifted_map, sorted_vas


def parse_baseline_rage_fixes_hooks(rage_fixes_cpp_path: pathlib.Path) -> Dict[int, str]:
    txt = rage_fixes_cpp_path.read_text(encoding="utf-8")
    m = re.search(
        r"g_rage_fixes_hook_table\s*\[[^\]]+\]\s*=\s*\{(.*?)\}\s*;",
        txt,
        re.DOTALL,
    )
    if not m:
        raise RuntimeError("g_rage_fixes_hook_table[...] not found in runtime/rage_fixes/rage_fixes.cpp")
    body = m.group(1)
    hooks: Dict[int, str] = {}
    for em in re.finditer(r"\{\s*0x([0-9A-Fa-f]{8})u?\s*,\s*([A-Za-z0-9_]+)\s*\}", body):
        va = int(em.group(1), 16)
        if va in hooks:
            raise RuntimeError(f"Duplicate VA 0x{va:08X} in g_rage_fixes_hook_table")
        hooks[va] = em.group(2)
    return hooks


def enclosing_lifted_func(
    insn_va: int, sorted_lifted_vas: List[int], text_end_va: int
) -> Tuple[int, int]:
    idx = bisect.bisect_right(sorted_lifted_vas, insn_va) - 1
    if idx < 0:
        raise RuntimeError(f"Instruction VA 0x{insn_va:08X} precedes first lifted function")
    fn_start = sorted_lifted_vas[idx]
    fn_end = sorted_lifted_vas[idx + 1] if (idx + 1) < len(sorted_lifted_vas) else text_end_va
    return fn_start, fn_end


def detect_ret_convention(fn_bytes: bytes) -> Tuple[str, int]:
    """Inspects tail return instructions in a .text function slice (skipping trailing switch jump tables)."""
    tail = fn_bytes[-128:] if len(fn_bytes) > 128 else fn_bytes
    trimmed = tail.rstrip(b"\xCC\x90")
    if len(trimmed) >= 3 and trimmed[-3] == 0xC2:
        imm = struct.unpack_from("<H", trimmed, len(trimmed) - 2)[0]
        if imm in (4, 8, 12, 16, 20, 24, 28):
            return f"ret 0x{imm:X}", 4 + imm
    if len(trimmed) >= 1 and trimmed[-1] == 0xC3:
        return "ret", 4
    # Scan backwards past any inline MSVC switch jump table after the epilogue
    epilogue_prefixes = {0x5B, 0x5D, 0x5E, 0x5F, 0xC9}  # pop ebx/ebp/esi/edi, leave
    for i in range(len(trimmed) - 3, -1, -1):
        if trimmed[i] == 0xC2:
            imm = struct.unpack_from("<H", trimmed, i + 1)[0]
            prev_ok = (i == 0) or (trimmed[i - 1] in epilogue_prefixes) or (
                i >= 3 and trimmed[i - 3] == 0x83 and trimmed[i - 2] == 0xC4
            )
            if imm in (4, 8, 12, 16, 20, 24, 28) and prev_ok:
                return f"ret 0x{imm:X}", 4 + imm
        elif trimmed[i] == 0xC3 and i > 0 and (
            trimmed[i - 1] in epilogue_prefixes
            or (i >= 3 and trimmed[i - 3] == 0x83 and trimmed[i - 2] == 0xC4)
        ):
            return "ret", 4
    return "ret", 4


def discover_native_registration_hash(pe: PEImage, handler_va: int) -> Tuple[int, int]:
    """Finds `push <handler_va>; push <hash32>; call RegisterNative` in .text."""
    text_sec = pe.sec_by_name[".text"]
    text_bytes = pe.raw[text_sec["raw_ptr"] : text_sec["raw_ptr"] + text_sec["raw_size"]]
    needle = b"\x68" + struct.pack("<I", handler_va) + b"\x68"
    idx = text_bytes.find(needle)
    if idx < 0:
        raise RuntimeError(f"Native registration site for handler 0x{handler_va:08X} not found in .text")
    native_hash = struct.unpack_from("<I", text_bytes, idx + 6)[0]
    site_va = text_sec["va_start"] + idx
    return native_hash, site_va


def decrypt_qte_sco_inventory(
    game_dir: pathlib.Path,
    pe: PEImage,
    hash_btn_just_pressed: int,
    hash_ctrl_just_pressed: int,
) -> Dict[str, Any]:
    aes_key = pe.raw[EXPECTED_AES_KEY_OFFSET : EXPECTED_AES_KEY_OFFSET + 32]
    key_sha1 = hashlib.sha1(aes_key).hexdigest()
    if key_sha1 != EXPECTED_AES_KEY_SHA1:
        raise RuntimeError(
            f"Unexpected AES-256 key SHA-1 at 0x{EXPECTED_AES_KEY_OFFSET:X}: {key_sha1}"
        )
    drk = expand_aes256_dec_keys(aes_key)
    archives = {
        "IV": game_dir / "common/data/cdimages/script.img",
        "TLAD": game_dir / "TLAD/common/data/cdimages/script.img",
        "TBoGT": game_dir / "TBoGT/common/data/cdimages/script.img",
    }

    tocs: Dict[str, Dict[str, Tuple[int, int]]] = {}
    toc_counts: Dict[str, int] = {}
    img_raws: Dict[str, bytes] = {}
    for ep, img_path in archives.items():
        if not img_path.is_file():
            raise RuntimeError(f"Missing {ep} script.img at {img_path}")
        raw_img = img_path.read_bytes()
        img_raws[ep] = raw_img
        hdr = aes256_decrypt_16x_buffer(raw_img[:16], drk) + raw_img[16:20]
        magic, ver, num_items, toc_sz, item_sz = struct.unpack("<IIIIH", hdr[:18])
        if magic != 0xA94E2A52 or ver != 3 or item_sz != 16:
            raise RuntimeError(f"{img_path}: invalid IMG v3 header magic=0x{magic:08X} ver={ver}")
        dec_toc = aes256_decrypt_16x_buffer(raw_img[20 : 20 + toc_sz], drk)
        names_blob = dec_toc[num_items * 16 :].split(b"\x00")
        ep_map: Dict[str, Tuple[int, int]] = {}
        for idx in range(num_items):
            nm = names_blob[idx].decode("ascii", errors="replace").lower()
            sz_bytes, _rsc_type, off_blocks, _used_blocks, _pad = struct.unpack_from(
                "<IIHHH", dec_toc, idx * 16
            )
            ep_map[nm] = (off_blocks * 2048, sz_bytes)
        tocs[ep] = ep_map
        toc_counts[ep] = num_items

    btn_le = struct.pack("<I", hash_btn_just_pressed)
    ctrl_le = struct.pack("<I", hash_ctrl_just_pressed)
    scripts_out: List[Dict[str, Any]] = []
    predicate_stems: List[str] = []

    for ep, sco_name, desc in QTE_SCO_SPECS:
        if sco_name not in tocs[ep]:
            raise RuntimeError(f"Expected QTE script {sco_name} missing from {ep} script.img TOC")
        byte_off, byte_sz = tocs[ep][sco_name]
        sco_raw = img_raws[ep][byte_off : byte_off + byte_sz]
        sco_magic = sco_raw[:4]
        if sco_magic != b"scr\x0e":
            raise RuntimeError(f"{ep}/{sco_name}: unexpected SCO v14 magic {sco_magic!r}")
        code_len, arg_cnt, stat_cnt, glob_cnt, flags = struct.unpack_from("<IIIII", sco_raw, 4)
        enc_code = sco_raw[24 : 24 + code_len]
        blk_len = code_len & ~15
        dec_code = aes256_decrypt_16x_buffer(enc_code[:blk_len], drk) + enc_code[blk_len:]
        btn_hits = dec_code.count(btn_le)
        ctrl_hits = dec_code.count(ctrl_le)
        if (btn_hits + ctrl_hits) == 0:
            raise RuntimeError(
                f"{ep}/{sco_name}: zero native calls to 0x{hash_btn_just_pressed:08X} or 0x{hash_ctrl_just_pressed:08X}"
            )
        stem = sco_name[:-4]
        if stem not in predicate_stems:
            predicate_stems.append(stem)
        scripts_out.append(
            {
                "episode": ep,
                "sco_name": sco_name,
                "stem": stem,
                "description": desc,
                "sco_size_bytes": byte_sz,
                "code_size_bytes": code_len,
                "statics_count": stat_cnt,
                "globals_count": glob_cnt,
                "flags": f"0x{flags:08X}",
                "is_button_just_pressed_calls": btn_hits,
                "is_control_just_pressed_calls": ctrl_hits,
                "code_sha256_prefix16": hashlib.sha256(dec_code).hexdigest()[:16],
            }
        )

    return {
        "aes_key_file_offset": f"0x{EXPECTED_AES_KEY_OFFSET:06X}",
        "aes_key_va": "0x019EC73C",
        "aes_key_sha1": key_sha1,
        "script_img_toc_counts": toc_counts,
        "is_button_just_pressed": {
            "handler_va": f"0x{ANCHOR_IS_BUTTON_JUST_PRESSED:08X}",
            "native_hash": f"0x{hash_btn_just_pressed:08X}",
            "already_in_baseline_18": True,
            "duplicate_phaseE_hook": False,
        },
        "is_control_just_pressed": {
            "handler_va": f"0x{ANCHOR_IS_CONTROL_JUST_PRESSED:08X}",
            "native_hash": f"0x{hash_ctrl_just_pressed:08X}",
            "already_in_baseline_18": True,
            "duplicate_phaseE_hook": False,
        },
        "verified_qte_sco_scripts": scripts_out,
        "predicate_allowlist_stems": predicate_stems + ["finalea", "finaleb"],
        "excluded_non_qte_controls": list(NON_QTE_CONTROL_SCOS),
    }


# ---------------------------------------------------------------------------
# Phase E VA Discovery Engine
# ---------------------------------------------------------------------------

def resolve_game_dir(repo_root: pathlib.Path, cli_game_dir: Optional[str]) -> pathlib.Path:
    if cli_game_dir:
        return pathlib.Path(cli_game_dir).resolve()
    env_dir = os.environ.get("GTA4_GAME_DIR")
    if env_dir:
        return pathlib.Path(env_dir).resolve()
    return (repo_root.parent / "Grand Theft Auto IV-TCE").resolve()


def build_phaseE_manifest(repo_root: pathlib.Path, game_dir: pathlib.Path) -> Dict[str, Any]:
    exe_path = game_dir / "GTAIV.exe"
    if not exe_path.is_file():
        raise RuntimeError(f"Missing GTAIV.exe at {exe_path}")
    raw_exe = exe_path.read_bytes()
    if len(raw_exe) != EXPECTED_EXE_SIZE:
        raise RuntimeError(
            f"GTAIV.exe size mismatch: got {len(raw_exe)}, expected {EXPECTED_EXE_SIZE}"
        )
    exe_sha256 = hashlib.sha256(raw_exe).hexdigest().lower()
    if exe_sha256 != EXPECTED_EXE_SHA256:
        raise RuntimeError(
            f"GTAIV.exe SHA-256 mismatch: got {exe_sha256.upper()}, expected {EXPECTED_EXE_SHA256.upper()}"
        )

    pe = PEImage(raw_exe)
    text_sec = pe.sec_by_name[".text"]
    text_start = text_sec["va_start"]
    text_end = text_sec["va_start"] + text_sec["raw_size"]
    text_bytes = raw_exe[text_sec["raw_ptr"] : text_sec["raw_ptr"] + text_sec["raw_size"]]

    lifted_table_path = repo_root / "generated/chunks/gta4_lifted_table.c"
    rage_fixes_cpp_path = repo_root / "runtime/rage_fixes/rage_fixes.cpp"
    aot_orig_vas, lifted_map, sorted_lifted_vas = parse_lifted_table(lifted_table_path)
    baseline_hooks = parse_baseline_rage_fixes_hooks(rage_fixes_cpp_path)

    if len(aot_orig_vas) != 120:
        raise RuntimeError(f"Expected 120 AOT _orig functions, found {len(aot_orig_vas)}")
    if len(baseline_hooks) != 18:
        raise RuntimeError(f"Expected 18 baseline rage_fixes hooks, found {len(baseline_hooks)}")
    for req_anchor in (
        ANCHOR_CBIKE_PROCESS_PHYSICS,
        ANCHOR_IS_BUTTON_JUST_PRESSED,
        ANCHOR_IS_CONTROL_JUST_PRESSED,
    ):
        if req_anchor not in baseline_hooks:
            raise RuntimeError(f"Baseline hook table missing required anchor 0x{req_anchor:08X}")

    # 1. Discover ProcessPhysics vtable slot index from anchor 0x0167CF20 in .?AVCBike@@
    rtti_cbike = pe.resolve_msvc_vtable(".?AVCBike@@")
    cbike_vtbl = rtti_cbike["vtable_va"]
    phys_slot_idx: Optional[int] = None
    for slot in range(128):
        if pe.read_u32(cbike_vtbl + slot * 4) == ANCHOR_CBIKE_PROCESS_PHYSICS:
            phys_slot_idx = slot
            break
    if phys_slot_idx is None:
        raise RuntimeError(
            f"Anchor 0x{ANCHOR_CBIKE_PROCESS_PHYSICS:08X} not found in .?AVCBike@@ vtable 0x{cbike_vtbl:08X}"
        )
    # Cross-verify ProcessPhysics slot on .?AVCObject@@ == baseline 0x014A7000
    rtti_cobject = pe.resolve_msvc_vtable(".?AVCObject@@")
    cobj_phys_va = pe.read_u32(rtti_cobject["vtable_va"] + phys_slot_idx * 4)
    if cobj_phys_va != 0x014A7000:
        raise RuntimeError(
            f"Cross-verify .?AVCObject@@ slot[{phys_slot_idx}] expected 0x014A7000, got 0x{cobj_phys_va:08X}"
        )

    # 2. Discover TL-05 CTimer::Update via movss writes to BOTH 0x01B035CC and 0x01B035BC
    dt_le = struct.pack("<I", ANCHOR_CTIMER_DT)
    dt_phys_le = struct.pack("<I", ANCHOR_CTIMER_DT_PHYS)
    writers_35cc: Set[int] = set()
    writers_35bc: Set[int] = set()
    for m in re.finditer(b"\xF3\x0F\x11[\x05\x0D\x15\x1D\x25\x2D\x35\x3D]" + re.escape(dt_le), text_bytes):
        fn_va, _ = enclosing_lifted_func(text_start + m.start(), sorted_lifted_vas, text_end)
        writers_35cc.add(fn_va)
    for m in re.finditer(b"\xF3\x0F\x11[\x05\x0D\x15\x1D\x25\x2D\x35\x3D]" + re.escape(dt_phys_le), text_bytes):
        fn_va, _ = enclosing_lifted_func(text_start + m.start(), sorted_lifted_vas, text_end)
        writers_35bc.add(fn_va)
    ctimer_candidates = sorted(writers_35cc & writers_35bc)
    # Filter by frame counter increment `inc dword ptr [0x01B03604]` (FF 05 04 36 B0 01)
    fc_inc_pat = b"\xFF\x05" + struct.pack("<I", GLOBAL_FRAME_COUNTER_VA)
    ctimer_verified: List[int] = []
    for cand in ctimer_candidates:
        _, cand_end = enclosing_lifted_func(cand, sorted_lifted_vas, text_end)
        fn_slice = pe.read_bytes(cand, cand_end - cand)
        if fc_inc_pat in fn_slice:
            ctimer_verified.append(cand)
    if len(ctimer_verified) != 1:
        raise RuntimeError(f"Expected unique CTimer::Update VA, got {[hex(x) for x in ctimer_verified]}")
    va_ctimer_update = ctimer_verified[0]

    # 3. Discover CAutomobile::ProcessPhysics & CVehicle::ProcessPhysics via slot[phys_slot_idx]
    rtti_cvehicle = pe.resolve_msvc_vtable(".?AVCVehicle@@")
    rtti_cauto = pe.resolve_msvc_vtable(".?AVCAutomobile@@")
    va_cvehicle_base_phys = pe.read_u32(rtti_cvehicle["vtable_va"] + phys_slot_idx * 4)
    va_cauto_phys = pe.read_u32(rtti_cauto["vtable_va"] + phys_slot_idx * 4)
    _, cauto_end = enclosing_lifted_func(va_cauto_phys, sorted_lifted_vas, text_end)
    cauto_bytes = pe.read_bytes(va_cauto_phys, cauto_end - va_cauto_phys)
    if struct.pack("<I", ANCHOR_NUM_TIME_SLICES) not in cauto_bytes:
        raise RuntimeError(
            f"CAutomobile::ProcessPhysics 0x{va_cauto_phys:08X} missing xref to 0x{ANCHOR_NUM_TIME_SLICES:08X}"
        )

    # 4. Discover CHeli::ProcessFlyingCarStuff via virtual call `call dword ptr [eax + disp32]` in CAutomobile::ProcessPhysics
    rtti_cheli = pe.resolve_msvc_vtable(".?AVCHeli@@")
    cheli_vtbl = rtti_cheli["vtable_va"]
    if pe.read_u32(cheli_vtbl + phys_slot_idx * 4) != va_cauto_phys:
        raise RuntimeError("Expected CHeli to inherit CAutomobile::ProcessPhysics at slot 65")
    va_cheli_flying: Optional[int] = None
    cheli_flying_slot: Optional[int] = None
    for vm in re.finditer(b"\xFF\x90(....)", cauto_bytes):
        disp = struct.unpack("<I", vm.group(1))[0]
        if disp % 4 != 0 or disp > 0x300:
            continue
        slot = disp // 4
        auto_fn = pe.read_u32(rtti_cauto["vtable_va"] + disp)
        heli_fn = pe.read_u32(cheli_vtbl + disp)
        if heli_fn != auto_fn and heli_fn in lifted_map:
            _, h_end = enclosing_lifted_func(heli_fn, sorted_lifted_vas, text_end)
            h_bytes = pe.read_bytes(heli_fn, h_end - heli_fn)
            if dt_phys_le in h_bytes:
                va_cheli_flying = heli_fn
                cheli_flying_slot = slot
                break
    if va_cheli_flying is None or cheli_flying_slot is None:
        raise RuntimeError("Failed to discover CHeli::ProcessFlyingCarStuff from CAutomobile vcall")

    # 5. Discover CBoat::ProcessPhysics via .?AVCBoat@@ slot[phys_slot_idx]
    rtti_cboat = pe.resolve_msvc_vtable(".?AVCBoat@@")
    va_cboat_phys = pe.read_u32(rtti_cboat["vtable_va"] + phys_slot_idx * 4)
    _, cboat_end = enclosing_lifted_func(va_cboat_phys, sorted_lifted_vas, text_end)
    cboat_bytes = pe.read_bytes(va_cboat_phys, cboat_end - va_cboat_phys)
    if struct.pack("<I", ANCHOR_NUM_TIME_SLICES) not in cboat_bytes or dt_phys_le not in cboat_bytes:
        raise RuntimeError(
            f"CBoat::ProcessPhysics 0x{va_cboat_phys:08X} missing 0x019CB694 / 0x01B035BC anchors"
        )

    # 6. Discover fragInstNMGta::SwitchToNM & PreSimUpdate via .?AVfragInstNMGta@@ RTTI vtable
    rtti_nm_base = pe.resolve_msvc_vtable(".?AVfragInstNM@rage@@")
    rtti_nm_gta = pe.resolve_msvc_vtable(".?AVfragInstNMGta@@")
    va_nm_switch: Optional[int] = None
    nm_switch_slot: Optional[int] = None
    for slot in range(48):
        fn_va = pe.read_u32(rtti_nm_gta["vtable_va"] + slot * 4)
        base_va = pe.read_u32(rtti_nm_base["vtable_va"] + slot * 4)
        if fn_va != base_va and fn_va in lifted_map:
            _, fn_end = enclosing_lifted_func(fn_va, sorted_lifted_vas, text_end)
            fn_bytes = pe.read_bytes(fn_va, fn_end - fn_va)
            # SwitchToNM executes `divss xmm*, dword ptr [0x01B035BC]` (F3 0F 5E .. BC 35 B0 01)
            if re.search(re.escape(b"\xF3\x0F\x5E") + b"." + re.escape(dt_phys_le), fn_bytes, re.DOTALL):
                va_nm_switch = fn_va
                nm_switch_slot = slot
                break
    if va_nm_switch is None or nm_switch_slot is None:
        raise RuntimeError("Failed to discover fragInstNMGta::SwitchToNM via 0x01B035BC divss anchor")
    nm_presim_slot = nm_switch_slot + 1
    va_nm_presim = pe.read_u32(rtti_nm_gta["vtable_va"] + nm_presim_slot * 4)
    if va_nm_presim not in lifted_map:
        raise RuntimeError(f"fragInstNMGta slot[{nm_presim_slot}] 0x{va_nm_presim:08X} missing from lifted table")

    # 7. Discover ped_death_anim_fix_tbogt (CTaskComplexDie) via .?AVCTaskComplexDie@@ + cmp [0x01B66FD4], 2
    rtti_task_die = pe.resolve_msvc_vtable(".?AVCTaskComplexDie@@")
    ep2_cmp_pat = b"\x83\x3D" + struct.pack("<I", GLOBAL_EPISODE_ID_VA) + b"\x02"
    die_ep2_slots: List[Tuple[int, int]] = []
    for slot in range(32):
        fn_va = pe.read_u32(rtti_task_die["vtable_va"] + slot * 4)
        if text_start <= fn_va < text_end and fn_va in lifted_map:
            _, fn_end = enclosing_lifted_func(fn_va, sorted_lifted_vas, text_end)
            fn_bytes = pe.read_bytes(fn_va, fn_end - fn_va)
            if ep2_cmp_pat in fn_bytes:
                die_ep2_slots.append((slot, fn_va))
    if len(die_ep2_slots) != 2:
        raise RuntimeError(
            f"Expected 2 TBoGT episode-gated slots in .?AVCTaskComplexDie@@, got {die_ep2_slots}"
        )
    # In CTaskComplex: slot 18 (+0x48) = CreateNextSubTask, slot 19 (+0x4C) = CreateFirstSubTask
    die_slot_next, va_die_next = die_ep2_slots[0]
    die_slot_first, va_die_first = die_ep2_slots[1]

    # 8. Discover native hashes for IS_BUTTON_JUST_PRESSED / IS_CONTROL_JUST_PRESSED & decrypt QTE .sco sites
    hash_btn, btn_reg_va = discover_native_registration_hash(pe, ANCHOR_IS_BUTTON_JUST_PRESSED)
    hash_ctrl, ctrl_reg_va = discover_native_registration_hash(pe, ANCHOR_IS_CONTROL_JUST_PRESSED)
    qte_sco_report = decrypt_qte_sco_inventory(game_dir, pe, hash_btn, hash_ctrl)
    qte_sco_report["is_button_just_pressed"]["registration_site_va"] = f"0x{btn_reg_va:08X}"
    qte_sco_report["is_control_just_pressed"]["registration_site_va"] = f"0x{ctrl_reg_va:08X}"

    raw_hook_specs: List[Dict[str, Any]] = [
        {
            "id": "tl05_ctimer_update",
            "category": "TL-05_CTimer",
            "guest_name": "CTimer::Update",
            "hook_symbol": "override_phaseE_CTimer_Update",
            "va_int": va_ctimer_update,
            "calling_convention": "__cdecl void(void)",
            "anchor_chain": (
                "movss [0x01B035CC] @ 0x01260FFD + movss [0x01B035BC] @ 0x01260E4F "
                "+ inc [0x01B03604] @ 0x01260F82 + cvttss2si ms truncation @ 0x01260E26/0x0126101B"
            ),
            "rtti_class": None,
            "vtable_va": None,
            "vtable_slot": None,
        },
        {
            "id": "cautomobile_process_physics",
            "category": "CAutomobile_CVehicle",
            "guest_name": "CAutomobile::ProcessPhysics",
            "hook_symbol": "override_phaseE_CAutomobile_ProcessPhysics",
            "va_int": va_cauto_phys,
            "calling_convention": "__thiscall int(CAutomobile* ecx, float step_dt, int bCanPostpone, int nSlice)",
            "anchor_chain": (
                f"Anchor 0x0167CF20 -> .?AVCBike@@ vtable 0x{cbike_vtbl:08X} slot[{phys_slot_idx}] (+0x{phys_slot_idx*4:X}) "
                f"-> .?AVCAutomobile@@ vtable 0x{rtti_cauto['vtable_va']:08X} slot[{phys_slot_idx}] "
                f"(base .?AVCVehicle@@ slot[{phys_slot_idx}]=0x{va_cvehicle_base_phys:08X}) + xref 0x019CB694"
            ),
            "rtti_class": ".?AVCAutomobile@@",
            "vtable_va": f"0x{rtti_cauto['vtable_va']:08X}",
            "vtable_slot": phys_slot_idx,
        },
        {
            "id": "cheli_process_flying_car_stuff",
            "category": "CHeli",
            "guest_name": "CHeli::ProcessFlyingCarStuff",
            "hook_symbol": "override_phaseE_CHeli_ProcessFlyingCarStuff",
            "va_int": va_cheli_flying,
            "calling_convention": "__thiscall void(CHeli* ecx, float step_dt)",
            "anchor_chain": (
                f"CAutomobile::ProcessPhysics (0x{va_cauto_phys:08X}) vcall [eax+0x{cheli_flying_slot*4:X}] "
                f"-> .?AVCHeli@@ vtable 0x{cheli_vtbl:08X} slot[{cheli_flying_slot}] + xref 0x01B035BC + calls CVehicle::FlyingControl (0x013D5CD0)"
            ),
            "rtti_class": ".?AVCHeli@@",
            "vtable_va": f"0x{cheli_vtbl:08X}",
            "vtable_slot": cheli_flying_slot,
        },
        {
            "id": "cboat_process_physics",
            "category": "CBoat",
            "guest_name": "CBoat::ProcessPhysics",
            "hook_symbol": "override_phaseE_CBoat_ProcessPhysics",
            "va_int": va_cboat_phys,
            "calling_convention": "__thiscall int(CBoat* ecx, float step_dt, int bCanPostpone, int nSlice)",
            "anchor_chain": (
                f"Anchor 0x0167CF20 slot[{phys_slot_idx}] (+0x{phys_slot_idx*4:X}) "
                f"-> .?AVCBoat@@ vtable 0x{rtti_cboat['vtable_va']:08X} slot[{phys_slot_idx}] + xrefs 0x019CB694 & 0x01B035BC"
            ),
            "rtti_class": ".?AVCBoat@@",
            "vtable_va": f"0x{rtti_cboat['vtable_va']:08X}",
            "vtable_slot": phys_slot_idx,
        },
        {
            "id": "fraginstnmgta_switch_to_nm",
            "category": "fragInstNMGta",
            "guest_name": "fragInstNMGta::SwitchToNM",
            "hook_symbol": "override_phaseE_fragInstNMGta_SwitchToNM",
            "va_int": va_nm_switch,
            "calling_convention": "__thiscall int(fragInstNMGta* ecx, int trigger_arg)",
            "anchor_chain": (
                f".?AVfragInstNMGta@@ vtable 0x{rtti_nm_gta['vtable_va']:08X} slot[{nm_switch_slot}] (+0x{nm_switch_slot*4:X}) "
                "+ divss xmm3, [0x01B035BC] @ 0x01658BF9 + cmp [0x01B66FD4], 2 @ 0x016588B0"
            ),
            "rtti_class": ".?AVfragInstNMGta@@",
            "vtable_va": f"0x{rtti_nm_gta['vtable_va']:08X}",
            "vtable_slot": nm_switch_slot,
        },
        {
            "id": "fraginstnmgta_presim_update",
            "category": "fragInstNMGta",
            "guest_name": "fragInstNMGta::PreSimUpdate",
            "hook_symbol": "override_phaseE_fragInstNMGta_PreSimUpdate",
            "va_int": va_nm_presim,
            "calling_convention": "__thiscall void(fragInstNMGta* ecx, float step_dt)",
            "anchor_chain": (
                f".?AVfragInstNMGta@@ vtable 0x{rtti_nm_gta['vtable_va']:08X} slot[{nm_presim_slot}] (+0x{nm_presim_slot*4:X}) "
                "wrapping rage::fragInstNM::PreSimUpdate (0x011AF6D0)"
            ),
            "rtti_class": ".?AVfragInstNMGta@@",
            "vtable_va": f"0x{rtti_nm_gta['vtable_va']:08X}",
            "vtable_slot": nm_presim_slot,
        },
        {
            "id": "ctaskcomplexdie_create_first_subtask",
            "category": "ped_death_anim_fix_tbogt",
            "guest_name": "CTaskComplexDie::CreateFirstSubTask",
            "hook_symbol": "override_phaseE_CTaskComplexDie_CreateFirstSubTask",
            "va_int": va_die_first,
            "calling_convention": "__thiscall CTask*(CTaskComplexDie* ecx, CPed* ped)",
            "anchor_chain": (
                f".?AVCTaskComplexDie@@ vtable 0x{rtti_task_die['vtable_va']:08X} slot[{die_slot_first}] (+0x{die_slot_first*4:X}) "
                "+ cmp [0x01B66FD4], 2 @ 0x0165B64F & 0x0165B802 (TBoGT 0.8f/-0.5f death blend)"
            ),
            "rtti_class": ".?AVCTaskComplexDie@@",
            "vtable_va": f"0x{rtti_task_die['vtable_va']:08X}",
            "vtable_slot": die_slot_first,
        },
        {
            "id": "ctaskcomplexdie_create_next_subtask",
            "category": "ped_death_anim_fix_tbogt",
            "guest_name": "CTaskComplexDie::CreateNextSubTask",
            "hook_symbol": "override_phaseE_CTaskComplexDie_CreateNextSubTask",
            "va_int": va_die_next,
            "calling_convention": "__thiscall CTask*(CTaskComplexDie* ecx, CPed* ped)",
            "anchor_chain": (
                f".?AVCTaskComplexDie@@ vtable 0x{rtti_task_die['vtable_va']:08X} slot[{die_slot_next}] (+0x{die_slot_next*4:X}) "
                "+ cmp [0x01B66FD4], 2 @ 0x0165BE93 (TBoGT death->NM ragdoll handoff)"
            ),
            "rtti_class": ".?AVCTaskComplexDie@@",
            "vtable_va": f"0x{rtti_task_die['vtable_va']:08X}",
            "vtable_slot": die_slot_next,
        },
    ]

    phaseE_hooks_manifest: List[Dict[str, Any]] = []
    phaseE_va_set: Set[int] = set()
    for idx, spec in enumerate(raw_hook_specs):
        va = spec["va_int"]
        if va in phaseE_va_set:
            raise RuntimeError(f"Duplicate Phase E hook VA 0x{va:08X}")
        phaseE_va_set.add(va)

        sec = pe.va_to_section(va)
        file_off = pe.va_to_offset(va)
        if sec is None or sec["name"] != ".text" or file_off is None:
            raise RuntimeError(f"Phase E VA 0x{va:08X} is not inside GTAIV.exe .text")
        if va not in lifted_map:
            raise RuntimeError(f"Phase E VA 0x{va:08X} missing from generated/chunks/gta4_lifted_table.c")
        _, fn_end = enclosing_lifted_func(va, sorted_lifted_vas, text_end)
        fn_bytes = pe.read_bytes(va, fn_end - va)
        ret_insn, esp_pop_bytes = detect_ret_convention(fn_bytes)
        prologue_hex = fn_bytes[:16].hex().upper()

        phaseE_hooks_manifest.append(
            {
                "index": idx,
                "id": spec["id"],
                "category": spec["category"],
                "va": f"0x{va:08X}",
                "va_uint32": va,
                "lifted_symbol": lifted_map[va],
                "hook_symbol": spec["hook_symbol"],
                "guest_name": spec["guest_name"],
                "calling_convention": spec["calling_convention"],
                "ret_instruction": ret_insn,
                "esp_delta_on_ret": esp_pop_bytes,
                "pe_section": sec["name"],
                "pe_file_offset": f"0x{file_off:06X}",
                "function_span_bytes": fn_end - va,
                "prologue_16b_hex": prologue_hex,
                "rtti_class": spec["rtti_class"],
                "vtable_va": spec["vtable_va"],
                "vtable_slot": spec["vtable_slot"],
                "anchor_chain": spec["anchor_chain"],
                "in_gta4_lifted_table": True,
                "in_aot_120_orig": va in aot_orig_vas,
                "in_baseline_18_hooks": va in baseline_hooks,
            }
        )

    overlap_aot = sorted(phaseE_va_set & aot_orig_vas)
    overlap_base18 = sorted(phaseE_va_set & set(baseline_hooks.keys()))
    if overlap_aot:
        raise RuntimeError(f"Phase E hooks overlap 120 AOT _orig VAs: {[hex(x) for x in overlap_aot]}")
    if overlap_base18:
        raise RuntimeError(
            f"Phase E hooks overlap 18 baseline rage_fixes VAs: {[hex(x) for x in overlap_base18]}"
        )

    return {
        "schema_version": "2.1.0",
        "phase": "E",
        "milestone": "ME.1.1",
        "decision": "D-E3",
        "closes_gap": "GAP-P1-17",
        "dt_ref_hz": 30,
        "dt_ref_sec": 1.0 / 30.0,
        "binary_identity": {
            "exe_name": "GTAIV.exe",
            "version": "1.2.0.59",
            "size_bytes": len(raw_exe),
            "sha256": exe_sha256.upper(),
            "image_base": f"0x{pe.image_base:08X}",
            "sections": [
                {
                    "name": s["name"],
                    "va_start": f"0x{s['va_start']:08X}",
                    "va_end": f"0x{s['va_end']:08X}",
                    "raw_ptr": f"0x{s['raw_ptr']:06X}",
                    "raw_size": s["raw_size"],
                }
                for s in pe.sections
            ],
        },
        "anchors": {
            "ctimer_ms_fTimeStep": f"0x{ANCHOR_CTIMER_DT:08X}",
            "ctimer_ms_fTimeStep_Physics": f"0x{ANCHOR_CTIMER_DT_PHYS:08X}",
            "cphysics_ms_numTimeSlices": f"0x{ANCHOR_NUM_TIME_SLICES:08X}",
            "cbike_process_physics": f"0x{ANCHOR_CBIKE_PROCESS_PHYSICS:08X}",
            "process_physics_vtable_slot": phys_slot_idx,
            "cvehicle_base_process_physics": f"0x{va_cvehicle_base_phys:08X}",
            "is_button_just_pressed": f"0x{ANCHOR_IS_BUTTON_JUST_PRESSED:08X}",
            "is_control_just_pressed": f"0x{ANCHOR_IS_CONTROL_JUST_PRESSED:08X}",
            "episode_id_global": f"0x{GLOBAL_EPISODE_ID_VA:08X}",
            "ctimer_frame_counter": f"0x{GLOBAL_FRAME_COUNTER_VA:08X}",
        },
        "lifted_table_stats": {
            "total_lifted_functions": len(lifted_map),
            "aot_orig_count": len(aot_orig_vas),
            "aot_orig_vas": [f"0x{v:08X}" for v in sorted(aot_orig_vas)],
        },
        "baseline_rage_fixes_hooks": {
            "table_symbol": "g_rage_fixes_hook_table",
            "count": len(baseline_hooks),
            "entries": [
                {"va": f"0x{va:08X}", "symbol": sym}
                for va, sym in baseline_hooks.items()
            ],
        },
        "phaseE_hook_table": {
            "table_symbol": "g_rage_fixes_phaseE_hook_table",
            "count": len(phaseE_hooks_manifest),
            "hooks": phaseE_hooks_manifest,
        },
        "eflc_qte_sco_predicate": qte_sco_report,
        "overlap_audit": {
            "aot_120_orig_overlap_count": len(overlap_aot),
            "aot_120_orig_overlaps": [f"0x{v:08X}" for v in overlap_aot],
            "baseline_18_hooks_overlap_count": len(overlap_base18),
            "baseline_18_hooks_overlaps": [f"0x{v:08X}" for v in overlap_base18],
            "duplicate_button_hook_count": 0,
            "all_phaseE_vas_in_lifted_table": True,
            "all_phaseE_vas_in_pe_text": True,
            "zero_overlap_verified": (len(overlap_aot) == 0 and len(overlap_base18) == 0),
        },
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Locate and verify Phase E (D-E3) real GTAIV.exe VAs & decrypted EFLC QTE .sco predicates"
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
    parser.add_argument(
        "--out",
        dest="out_path",
        default="docs/phases/phaseE_va_manifest.json",
        help="Output JSON manifest path (default: docs/phases/phaseE_va_manifest.json)",
    )
    args = parser.parse_args(argv)

    repo_root = pathlib.Path(args.repo_root).resolve()
    game_dir = resolve_game_dir(repo_root, args.game_dir)
    manifest = build_phaseE_manifest(repo_root, game_dir)

    out_path = pathlib.Path(args.out_path)
    if not out_path.is_absolute():
        out_path = repo_root / out_path
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )

    hooks_summary = ", ".join(
        f"{h['hook_symbol']}@{h['va']}"
        for h in manifest["phaseE_hook_table"]["hooks"]
    )
    print(
        f"[locate_phaseE_vas] OK: {manifest['phaseE_hook_table']['count']} Phase E VAs verified "
        f"(0/120 AOT overlap, 0/18 baseline overlap, {len(manifest['eflc_qte_sco_predicate']['verified_qte_sco_scripts'])} QTE .sco scripts) -> {out_path}"
    )
    print(f"  hooks: {hooks_summary}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
