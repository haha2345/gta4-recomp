#!/usr/bin/env python3
"""
tools/lift/export_gta4_cfg.py

Clean-room recursive-descent CFG, MSVC RTTI, and jump-table exporter for
GTAIV.exe (v1.2.0.59, x86-32 PE).

Strictly analyzes genuine .text within RVA 0x00001000..0x00A72EFA
(VA 0x00D91000..0x01802EFA) starting from genuine CRT entry point 0x0178922B.
Exports clean JSON/text metadata to analysis/ with zero raw PE bytes.
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import re
import struct
import sys
import time
from pathlib import Path

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_FS

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_PE = "/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE/GTAIV.exe"
DEFAULT_OUT_DIR = REPO_ROOT / "analysis"

GENUINE_TEXT_START_RVA = 0x00001000
GENUINE_TEXT_END_RVA = 0x00A72EFA
GENUINE_CRT_EP_VA = 0x0178922B

NO_FALLTHROUGH_MNEMONICS = frozenset((
    "ret", "retn", "retf", "iret", "iretd", "hlt", "ud2", "int3",
))


def resolve_jumptable(table_va: int, text_lo: int, text_hi: int, reloc_vas: set[int], read_va) -> list[int]:
    """Read consecutive .reloc-verified 32-bit switch target VAs from table_va."""
    targets: list[int] = []
    for i in range(512):
        entry_va = table_va + 4 * i
        if entry_va not in reloc_vas:
            break
        raw = read_va(entry_va, 4)
        if len(raw) < 4:
            break
        t = struct.unpack("<I", raw)[0]
        if text_lo <= t < text_hi and t not in reloc_vas:
            targets.append(t)
        else:
            break
    return targets


def extract_msvc_rtti(pe: pefile.PE, ib: int, text_lo: int, text_hi: int, reloc_vas: set[int]) -> dict:
    """Extract MSVC 32-bit RTTI TypeDescriptors, COLs, vtables, and virtual method VAs."""
    rdata_sec = None
    data_sec = None
    for sec in pe.sections:
        name = sec.Name.decode("ascii", errors="ignore").rstrip("\x00")
        if name == ".rdata":
            rdata_sec = sec
        elif name == ".data":
            data_sec = sec

    if rdata_sec is None or data_sec is None:
        return {"type_descriptors": 0, "rage_type_descriptors": 0, "cols": 0, "vtables": [], "methods": []}

    rdata_va = (ib + rdata_sec.VirtualAddress) & 0xFFFFFFFF
    rdata_raw = rdata_sec.get_data()
    rdata_end = rdata_va + len(rdata_raw)

    data_va = (ib + data_sec.VirtualAddress) & 0xFFFFFFFF
    data_raw = data_sec.get_data()

    tds: dict[int, str] = {}
    for m in re.finditer(rb"\.\?A[VTU][^\x00]{1,256}\x00", data_raw):
        td_va = data_va + m.start() - 8
        if td_va in reloc_vas:
            tds[td_va] = m.group(0)[:-1].decode("ascii", errors="replace")

    cols: dict[int, str] = {}
    for off in range(0, len(rdata_raw) - 20, 4):
        va = rdata_va + off
        if (va + 12) in reloc_vas and (va + 16) in reloc_vas:
            sig, _offset, _cd_off, p_td, p_chd = struct.unpack_from("<IIIII", rdata_raw, off)
            if sig == 0 and p_td in tds and rdata_va <= p_chd < rdata_end:
                cols[va] = tds[p_td]

    vtables = []
    all_methods: set[int] = set()
    for off in range(0, len(rdata_raw) - 8, 4):
        va = rdata_va + off
        if va in reloc_vas:
            ptr = struct.unpack_from("<I", rdata_raw, off)[0]
            if ptr in cols:
                methods = []
                moff = off + 4
                while moff + 4 <= len(rdata_raw):
                    mva = rdata_va + moff
                    if mva not in reloc_vas:
                        break
                    fn = struct.unpack_from("<I", rdata_raw, moff)[0]
                    if text_lo <= fn < text_hi and fn not in reloc_vas:
                        methods.append(fn)
                        all_methods.add(fn)
                        moff += 4
                    else:
                        break
                if methods:
                    vtables.append({
                        "vtable_va": f"0x{va + 4:08X}",
                        "col_va": f"0x{ptr:08X}",
                        "class_name": cols[ptr],
                        "methods": [f"0x{m:08X}" for m in methods],
                    })

    return {
        "type_descriptors": len(tds),
        "rage_type_descriptors": sum(1 for v in tds.values() if "rage@@" in v),
        "cols": len(cols),
        "vtables": vtables,
        "methods": sorted(all_methods),
    }


def export_cfg(pe_path: str, out_dir: Path, crt_ep_va: int = GENUINE_CRT_EP_VA) -> dict:
    t0 = time.time()
    pe = pefile.PE(pe_path, fast_load=True)
    ib = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage

    text_lo = (ib + GENUINE_TEXT_START_RVA) & 0xFFFFFFFF
    text_hi = (ib + GENUINE_TEXT_END_RVA) & 0xFFFFFFFF
    text_len = text_hi - text_lo
    text_raw = pe.get_data(GENUINE_TEXT_START_RVA, text_len)
    text_mv = memoryview(text_raw)

    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_TLS"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
    ])

    reloc_vas: set[int] = set()
    for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for e in br.entries:
            if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                reloc_vas.add((ib + e.rva) & 0xFFFFFFFF)

    def read_va(va: int, n: int) -> bytes:
        if text_lo <= va < text_hi:
            off = va - text_lo
            return text_raw[off : off + n]
        try:
            return pe.get_data(va - ib, n)
        except Exception:
            return b""

    # IAT map (for noreturn import detection & telemetry)
    iat_names: dict[int, str] = {}
    dll_count = 0
    for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        dll_count += 1
        dll = entry.dll.decode("ascii", errors="ignore").lower()
        for imp in getattr(entry, "imports", []):
            if imp.address:
                va = imp.address if (ib <= imp.address < ib + image_size) else (ib + imp.address)
                name = imp.name.decode("ascii", errors="ignore") if imp.name else f"ord_{imp.ordinal}"
                iat_names[va & 0xFFFFFFFF] = f"{dll}!{name}"

    noreturn_iat_vas = {
        va for va, nm in iat_names.items()
        if nm in ("kernel32.dll!ExitProcess", "kernel32.dll!RaiseException")
    }

    # 1. Seed collection
    seeds: set[int] = set()
    if text_lo <= crt_ep_va < text_hi:
        seeds.add(crt_ep_va)

    safeseh_handlers: list[int] = []
    if hasattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG"):
        lc = pe.DIRECTORY_ENTRY_LOAD_CONFIG.struct
        for i in range(lc.SEHandlerCount):
            raw = read_va(lc.SEHandlerTable + 4 * i, 4)
            if len(raw) == 4:
                rva = struct.unpack("<I", raw)[0]
                va = (ib + rva) & 0xFFFFFFFF
                safeseh_handlers.append(va)
                if text_lo <= va < text_hi and va not in reloc_vas:
                    seeds.add(va)

    tls_callbacks: list[int] = []
    tls_info = {}
    if hasattr(pe, "DIRECTORY_ENTRY_TLS"):
        tls = pe.DIRECTORY_ENTRY_TLS.struct
        tls_info = {
            "start_va": f"0x{tls.StartAddressOfRawData:08X}",
            "end_va": f"0x{tls.EndAddressOfRawData:08X}",
            "size": tls.EndAddressOfRawData - tls.StartAddressOfRawData,
            "index_va": f"0x{tls.AddressOfIndex:08X}",
            "callbacks_va": f"0x{tls.AddressOfCallBacks:08X}",
        }
        for i in range(64):
            raw = read_va(tls.AddressOfCallBacks + 4 * i, 4)
            if len(raw) < 4:
                break
            va = struct.unpack("<I", raw)[0]
            if va == 0:
                break
            tls_callbacks.append(va)
            if text_lo <= va < text_hi and va not in reloc_vas:
                seeds.add(va)

    # Non-text .reloc code pointers
    non_text_reloc_seeds = 0
    for v in reloc_vas:
        if not (text_lo <= v < text_hi):
            raw = read_va(v, 4)
            if len(raw) == 4:
                val = struct.unpack("<I", raw)[0]
                if text_lo <= val < text_hi and val not in reloc_vas:
                    seeds.add(val)
                    non_text_reloc_seeds += 1

    # MSVC RTTI extraction
    rtti = extract_msvc_rtti(pe, ib, text_lo, text_hi, reloc_vas)
    for mva in rtti["methods"]:
        if text_lo <= mva < text_hi and mva not in reloc_vas:
            seeds.add(mva)

    # 2. Global recursive-descent basic-block & function discovery
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    func_entries: set[int] = set(seeds)
    # bb_cache maps instruction start VA -> (size, succs_in_fn, call_tgt, is_term, is_iat_noreturn, jt_info)
    decoded_insns: dict[int, tuple] = {}
    jt_map: dict[int, tuple[int, list[int]]] = {}
    mnemonics: collections.Counter[str] = collections.Counter()
    fs2c_count = 0
    fs0_count = 0
    dcall_count = 0
    icall_count = 0

    work = collections.deque(sorted(seeds))
    while work:
        bb = work.popleft()
        if bb in decoded_insns or bb in reloc_vas or not (text_lo <= bb < text_hi):
            continue
        cur = bb
        stopped = False
        while cur < text_hi and not stopped:
            if cur in decoded_insns or cur in reloc_vas:
                break
            off = cur - text_lo
            chunk = text_mv[off : min(text_len, off + 128)]
            progressed = False
            for ins in md.disasm(chunk, cur):
                progressed = True
                if ins.address != cur or ins.address in decoded_insns or ins.address in reloc_vas:
                    stopped = True
                    break

                m = ins.mnemonic
                mnemonics[m] += 1
                nxt = ins.address + ins.size
                cur = nxt
                ops = ins.operands

                for op in ops:
                    if op.type == X86_OP_MEM and op.mem.segment == X86_REG_FS:
                        d = op.mem.disp & 0xFFFFFFFF
                        if d == 0x2C:
                            fs2c_count += 1
                        elif d == 0:
                            fs0_count += 1

                enc = getattr(ins, "encoding", None)
                io = getattr(enc, "imm_offset", 0) if enc else 0
                do = getattr(enc, "disp_offset", 0) if enc else 0
                bm = m.split()[-1] if m.startswith(("rep", "lock ")) else m

                succs: list[int] = []
                is_term = False
                is_call = False
                call_tgt = 0

                if bm == "call":
                    is_call = True
                    if ops and ops[0].type == X86_OP_IMM:
                        dcall_count += 1
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if tgt != nxt and text_lo <= tgt < text_hi and tgt not in reloc_vas:
                            call_tgt = tgt
                            func_entries.add(tgt)
                            if tgt not in decoded_insns:
                                work.append(tgt)
                    else:
                        icall_count += 1
                        if (
                            ops
                            and ops[0].type == X86_OP_MEM
                            and ops[0].mem.base == 0
                            and ops[0].mem.index == 0
                            and (ops[0].mem.disp & 0xFFFFFFFF) in noreturn_iat_vas
                        ):
                            is_term = True
                elif bm == "int" and ops and ops[0].type == X86_OP_IMM and ops[0].imm == 0x29:
                    is_term = True
                elif bm in NO_FALLTHROUGH_MNEMONICS:
                    is_term = True
                elif bm == "jmp":
                    is_term = True
                    if ops and ops[0].type == X86_OP_IMM:
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if text_lo <= tgt < text_hi and tgt not in reloc_vas:
                            succs.append(tgt)
                            if tgt not in decoded_insns:
                                work.append(tgt)
                    elif ops and ops[0].type == X86_OP_MEM:
                        d = ops[0].mem.disp & 0xFFFFFFFF
                        if ops[0].mem.index and ops[0].mem.scale == 4 and d in reloc_vas:
                            tgts = resolve_jumptable(d, text_lo, text_hi, reloc_vas, read_va)
                            if tgts:
                                jt_map[ins.address] = (d, tgts)
                                for tv in tgts:
                                    succs.append(tv)
                                    if tv not in decoded_insns:
                                        work.append(tv)
                elif (bm.startswith("j") or bm in ("loop", "loope", "loopz", "loopne", "loopnz")) and ops and ops[0].type == X86_OP_IMM:
                    tgt = ops[0].imm & 0xFFFFFFFF
                    if text_lo <= tgt < text_hi and tgt not in reloc_vas:
                        succs.append(tgt)
                        if tgt not in decoded_insns:
                            work.append(tgt)
                    if nxt < text_hi and nxt not in reloc_vas:
                        succs.append(nxt)
                        if nxt not in decoded_insns:
                            work.append(nxt)
                    is_term = True

                if bm in ("push", "mov", "lea") and bm != "call":
                    for op_idx, op in enumerate(ops):
                        if op.type == X86_OP_IMM and io and (ins.address + io) in reloc_vas:
                            val = op.imm & 0xFFFFFFFF
                            if text_lo <= val < text_hi and val not in reloc_vas:
                                func_entries.add(val)
                                if val not in decoded_insns:
                                    work.append(val)
                        elif op.type == X86_OP_MEM and do and (ins.address + do) in reloc_vas:
                            disp = op.mem.disp & 0xFFFFFFFF
                            if text_lo <= disp < text_hi and disp not in reloc_vas:
                                if bm == "lea" or (op_idx == 0 and bm == "mov"):
                                    func_entries.add(disp)
                                    if disp not in decoded_insns:
                                        work.append(disp)

                decoded_insns[ins.address] = (ins.size, succs, is_term, is_call, call_tgt)
                if is_term:
                    stopped = True
                    break
            if not progressed:
                stopped = True
                break

    # 3. Partition reachable basic blocks into disjoint per-function spans.
    # Promote any block entered by >= 2 functions or entered from a different function
    # into a top-level function entry so every `dispatch(c, 0xTARGET)` resolves.
    def partition_functions(entries: set[int]):
        insn_owner: dict[int, int] = {}
        fn_blocks: dict[int, list[tuple[int, int]]] = {}
        promote: set[int] = set()

        for fn_va in sorted(entries):
            if fn_va not in decoded_insns:
                continue
            bb_q = collections.deque([fn_va])
            seen = set()
            ranges: list[tuple[int, int]] = []
            while bb_q:
                bb = bb_q.popleft()
                if bb in seen or (bb != fn_va and bb in entries) or bb not in decoded_insns:
                    continue
                cur = bb
                blk_start = bb
                blk_end = bb
                while cur in decoded_insns:
                    if cur != fn_va and cur in entries:
                        break
                    prev = insn_owner.get(cur)
                    if prev is not None and prev != fn_va:
                        # Two functions reach `cur`: promote `cur` to its own function entry
                        promote.add(cur)
                        break
                    if cur in seen:
                        break
                    seen.add(cur)
                    insn_owner[cur] = fn_va
                    sz, succs, is_term, _is_call, _ctgt = decoded_insns[cur]
                    blk_end = cur + sz
                    if is_term:
                        for sv in succs:
                            if sv not in entries and sv not in seen:
                                bb_q.append(sv)
                        break
                    cur = blk_end
                if blk_end > blk_start:
                    ranges.append((blk_start, blk_end))
            # Merge contiguous/adjacent ranges for compact CFG JSON
            ranges.sort()
            merged: list[list[int]] = []
            for s, e in ranges:
                if merged and s <= merged[-1][1]:
                    if e > merged[-1][1]:
                        merged[-1][1] = e
                else:
                    merged.append([s, e])
            if merged:
                fn_blocks[fn_va] = [(m[0], m[1]) for m in merged]
        return fn_blocks, promote

    for _round in range(8):
        fn_blocks, promote = partition_functions(func_entries)
        if not promote:
            break
        func_entries |= promote

    # Map jump tables to owning functions
    fn_jts: dict[int, dict[str, dict]] = collections.defaultdict(dict)
    # Build quick lookup for instruction -> function
    insn_to_fn: dict[int, int] = {}
    for fn_va, blocks in fn_blocks.items():
        for s, e in blocks:
            cur = s
            while cur < e and cur in decoded_insns:
                insn_to_fn[cur] = fn_va
                cur += decoded_insns[cur][0]

    for jmp_va, (tbl_va, tgts) in sorted(jt_map.items()):
        owner = insn_to_fn.get(jmp_va)
        if owner is not None:
            fn_jts[owner][f"0x{jmp_va:08X}"] = {
                "table": f"0x{tbl_va:08X}",
                "targets": [f"0x{t:08X}" for t in tgts],
            }

    # 4. Write clean analysis outputs (NO raw PE bytes!)
    out_dir.mkdir(parents=True, exist_ok=True)

    funcs_txt = out_dir / "GTAIV_funcs.txt"
    with funcs_txt.open("w", encoding="utf-8", newline="\n") as f:
        for fn_va in sorted(fn_blocks):
            blocks = fn_blocks[fn_va]
            span = max(e for _s, e in blocks) - fn_va
            f.write(f"0x{fn_va:08X}  {span}  FUN_{fn_va:08X}\n")

    cfg_json = out_dir / "GTAIV_cfg.json"
    cfg_payload = {
        "image_base": f"0x{ib:08X}",
        "text_start": f"0x{text_lo:08X}",
        "text_end": f"0x{text_hi:08X}",
        "crt_entry": f"0x{crt_ep_va:08X}",
        "functions": {
            f"0x{fn_va:08X}": {
                "blocks": [[f"0x{s:08X}", f"0x{e:08X}"] for s, e in fn_blocks[fn_va]],
                "jumptables": fn_jts.get(fn_va, {}),
            }
            for fn_va in sorted(fn_blocks)
        },
    }
    with cfg_json.open("w", encoding="utf-8", newline="\n") as f:
        json.dump(cfg_payload, f, separators=(",", ":"))

    jts_json = out_dir / "GTAIV_jumptables.json"
    jts_payload = {
        f"0x{jmp_va:08X}": {
            "owner": f"0x{insn_to_fn[jmp_va]:08X}" if jmp_va in insn_to_fn else None,
            "table": f"0x{tbl_va:08X}",
            "targets": [f"0x{t:08X}" for t in tgts],
        }
        for jmp_va, (tbl_va, tgts) in sorted(jt_map.items())
    }
    with jts_json.open("w", encoding="utf-8", newline="\n") as f:
        json.dump(jts_payload, f, indent=2)

    rtti_json = out_dir / "rtti_seeds.json"
    rtti_payload = {
        "type_descriptors": rtti["type_descriptors"],
        "rage_type_descriptors": rtti["rage_type_descriptors"],
        "cols": rtti["cols"],
        "vtables_count": len(rtti["vtables"]),
        "unique_virtual_methods": len(rtti["methods"]),
        "methods": [f"0x{m:08X}" for m in rtti["methods"]],
        "vtables": rtti["vtables"],
    }
    with rtti_json.open("w", encoding="utf-8", newline="\n") as f:
        json.dump(rtti_payload, f, indent=2)

    elapsed = time.time() - t0
    summary = {
        "pe_image_base": f"0x{ib:08X}",
        "pe_image_size": f"0x{image_size:08X}",
        "text_start_va": f"0x{text_lo:08X}",
        "text_end_va": f"0x{text_hi:08X}",
        "crt_entry_va": f"0x{crt_ep_va:08X}",
        "dll_imports": dll_count,
        "iat_slots": len(iat_names),
        "relocs_highlow": len(reloc_vas),
        "non_text_reloc_code_seeds": non_text_reloc_seeds,
        "safeseh_handlers": [f"0x{x:08X}" for x in safeseh_handlers],
        "tls": tls_info,
        "tls_callbacks": [f"0x{x:08X}" for x in tls_callbacks],
        "rtti_type_descriptors": rtti["type_descriptors"],
        "rtti_rage_type_descriptors": rtti["rage_type_descriptors"],
        "rtti_cols": rtti["cols"],
        "rtti_virtual_methods": len(rtti["methods"]),
        "cfg_functions": len(fn_blocks),
        "cfg_unique_instructions": len(decoded_insns),
        "cfg_distinct_mnemonics": len(mnemonics),
        "cfg_jump_tables": len(jt_map),
        "cfg_direct_calls": dcall_count,
        "cfg_indirect_calls": icall_count,
        "cfg_fs_2c_refs": fs2c_count,
        "cfg_fs_0_refs": fs0_count,
        "elapsed_sec": round(elapsed, 2),
        "top_mnemonics": mnemonics.most_common(30),
    }
    summary_json = out_dir / "gta4_cfg_summary.json"
    with summary_json.open("w", encoding="utf-8", newline="\n") as f:
        json.dump(summary, f, indent=2)

    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Clean-room CFG & RTTI exporter for GTAIV.exe")
    ap.add_argument("--pe", default=DEFAULT_PE, help="Path to GTAIV.exe")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="Output analysis directory")
    ap.add_argument("--crt-ep", type=lambda x: int(x, 0), default=GENUINE_CRT_EP_VA, help="Genuine CRT entry VA")
    args = ap.parse_args()

    summary = export_cfg(args.pe, args.out_dir, args.crt_ep)
    print(
        f"[OK] CFG exported in {summary['elapsed_sec']}s: "
        f"{summary['cfg_functions']:,} functions, "
        f"{summary['cfg_unique_instructions']:,} instructions, "
        f"{summary['cfg_jump_tables']:,} jump tables, "
        f"{summary['rtti_virtual_methods']:,} RTTI methods -> {args.out_dir}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
