#!/usr/bin/env python3
"""
Tier 0 BYOG Game Asset & Baseline Verifier for gta4-recomp.

Validates a read-only PC installation of Grand Theft Auto IV: The Complete Edition
(v1.2.0.59) without modifying any files or inspecting excluded binary regions.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import zipfile
import zlib
from pathlib import Path

DEFAULT_GAME_DIR = Path("/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE")

EXPECTED_EXE_SIZE = 28_225_536
EXPECTED_EXE_SHA256 = "409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC"
EXPECTED_IMAGE_BASE = 0x00D90000
EXPECTED_SIZE_OF_IMAGE = 0x01AEB000
IMAGE_FILE_LARGE_ADDRESS_AWARE = 0x0020

REQUIRED_GXTS = [
    "common/text/american.gxt",
    "update/common/text/american.gxt",
    "TLAD/common/text/american.gxt",
    "update/TLAD/common/text/american.gxt",
    "TBoGT/common/text/american.gxt",
    "update/TBoGT/common/text/american.gxt",
]

EXPECTED_RPF_COUNT = 49
EXPECTED_IMG_COUNT = 260
EXPECTED_WTD_COUNT = 192
EXPECTED_BIK_COUNT = 9

REQUIRED_FONT_ZIPS = {
    "MiSans.zip": [
        "MiSans/ttf/MiSans-Medium.ttf",
        "MiSans/ttf/MiSans-Demibold.ttf",
    ],
    "MiSans_Latin.zip": [
        "MiSans Latin/ttf/MiSansLatin-Medium.ttf",
        "MiSans Latin/ttf/MiSansLatin-Bold.ttf",
    ],
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def verify_gtaiv_exe(exe_path: Path) -> dict:
    if not exe_path.is_file():
        return {"ok": False, "error": "GTAIV.exe missing"}

    size = exe_path.stat().st_size
    sha256 = sha256_file(exe_path)

    with exe_path.open("rb") as f:
        dos_hdr = f.read(64)
        if len(dos_hdr) < 64 or dos_hdr[:2] != b"MZ":
            return {"ok": False, "size": size, "sha256": sha256, "error": "Invalid DOS header"}
        pe_off = struct.unpack("<I", dos_hdr[60:64])[0]
        f.seek(pe_off)
        pe_hdr = f.read(24 + 96)

    if len(pe_hdr) < 24 + 96 or pe_hdr[:4] != b"PE\x00\x00":
        return {"ok": False, "size": size, "sha256": sha256, "error": "Invalid PE signature"}

    machine, _num_sec, _ts, _sym_ptr, _num_sym, opt_sz, chars = struct.unpack("<HHIIIHH", pe_hdr[4:24])
    magic_opt = struct.unpack("<H", pe_hdr[24:26])[0]
    image_base = struct.unpack("<I", pe_hdr[24 + 28 : 24 + 32])[0]
    size_of_image = struct.unpack("<I", pe_hdr[24 + 56 : 24 + 60])[0]

    laa_ok = bool(chars & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    pe_ok = (
        machine == 0x014C
        and magic_opt == 0x010B
        and opt_sz >= 96
        and laa_ok
        and image_base == EXPECTED_IMAGE_BASE
        and size_of_image == EXPECTED_SIZE_OF_IMAGE
    )
    ok = (size == EXPECTED_EXE_SIZE) and (sha256 == EXPECTED_EXE_SHA256) and pe_ok

    return {
        "ok": ok,
        "size": size,
        "size_match": size == EXPECTED_EXE_SIZE,
        "sha256": sha256,
        "sha256_match": sha256 == EXPECTED_EXE_SHA256,
        "machine": hex(machine),
        "laa": laa_ok,
        "image_base": f"0x{image_base:08X}",
        "size_of_image": f"0x{size_of_image:08X}",
    }


def verify_gxt_file(gxt_path: Path) -> dict:
    if not gxt_path.is_file():
        return {"ok": False, "error": "missing"}
    data = gxt_path.read_bytes()
    if len(data) < 12:
        return {"ok": False, "error": "truncated header"}
    ver, bits_per_char, tag, tabl_sz = struct.unpack("<HH4sI", data[:12])
    if ver != 4 or bits_per_char != 16 or tag != b"TABL":
        return {"ok": False, "error": f"bad header ver={ver} bpc={bits_per_char} tag={tag!r}"}
    if 12 + tabl_sz > len(data) or tabl_sz % 12 != 0:
        return {"ok": False, "error": "invalid TABL size"}

    num_tables = tabl_sz // 12
    total_entries = 0
    for i in range(num_tables):
        t_off = 12 + i * 12
        _name_raw, sub_off = struct.unpack("<8sI", data[t_off : t_off + 12])
        pos = sub_off
        if pos + 8 > len(data):
            return {"ok": False, "error": f"subtable {i} offset out of range"}
        if data[pos : pos + 4] != b"TKEY":
            pos += 8
        if pos + 8 > len(data):
            return {"ok": False, "error": f"subtable {i} TKEY header out of range"}
        tkey_tag, tkey_sz = struct.unpack("<4sI", data[pos : pos + 8])
        if tkey_tag != b"TKEY" or tkey_sz % 8 != 0:
            return {"ok": False, "error": f"subtable {i} invalid TKEY"}
        n_entries = tkey_sz // 8
        tdat_hdr = pos + 8 + tkey_sz
        if tdat_hdr + 8 > len(data):
            return {"ok": False, "error": f"subtable {i} TDAT header out of range"}
        tdat_tag, tdat_sz = struct.unpack("<4sI", data[tdat_hdr : tdat_hdr + 8])
        if tdat_tag != b"TDAT":
            return {"ok": False, "error": f"subtable {i} missing TDAT"}
        tdat_start = tdat_hdr + 8
        if tdat_start + tdat_sz > len(data):
            return {"ok": False, "error": f"subtable {i} TDAT exceeds file length"}

        for j in range(n_entries):
            e_off = pos + 8 + j * 8
            str_off, _key_hash = struct.unpack("<II", data[e_off : e_off + 8])
            if str_off >= tdat_sz or (str_off & 1) != 0:
                return {"ok": False, "error": f"subtable {i} entry {j} bad offset {str_off}"}
            abs_s = tdat_start + str_off
            tdat_end = tdat_start + tdat_sz
            terminated = False
            while abs_s + 2 <= tdat_end:
                if data[abs_s] == 0 and data[abs_s + 1] == 0:
                    terminated = True
                    break
                abs_s += 2
            if not terminated:
                return {"ok": False, "error": f"subtable {i} entry {j} unterminated UTF-16LE"}
        total_entries += n_entries

    return {
        "ok": True,
        "size": len(data),
        "tables": num_tables,
        "entries": total_entries,
    }


def verify_rpf_archives(game_dir: Path) -> dict:
    rpfs = sorted(game_dir.rglob("*.rpf"))
    bad = []
    for p in rpfs:
        rel = p.relative_to(game_dir).as_posix()
        sz = p.stat().st_size
        if sz < 2048:
            bad.append({"path": rel, "error": "file smaller than 2048 bytes"})
            continue
        with p.open("rb") as f:
            hdr = f.read(20)
        magic = hdr[:4]
        _magic_u32, toc_size, entry_count, _unk, _enc_flag = struct.unpack("<5I", hdr)
        if magic not in (b"RPF2", b"RPF3"):
            bad.append({"path": rel, "error": f"bad magic {magic!r}"})
        elif entry_count == 0 or toc_size == 0 or 2048 + toc_size > sz:
            bad.append({"path": rel, "error": f"invalid toc_size={toc_size} entries={entry_count} sz={sz}"})
    return {
        "ok": len(bad) == 0 and len(rpfs) >= EXPECTED_RPF_COUNT,
        "count": len(rpfs),
        "expected_min": EXPECTED_RPF_COUNT,
        "bad": bad,
    }


def verify_img_archives(game_dir: Path) -> dict:
    imgs = sorted(game_dir.rglob("*.img"))
    bad = []
    unencrypted_v3 = 0
    for p in imgs:
        rel = p.relative_to(game_dir).as_posix()
        sz = p.stat().st_size
        if sz < 2048 or (sz % 2048) != 0:
            bad.append({"path": rel, "error": f"unaligned or tiny IMG size={sz}"})
            continue
        with p.open("rb") as f:
            hdr = f.read(20)
        magic, ver, count, toc_size, item_sz = struct.unpack("<5I", hdr)
        if magic == 0xA94E2A52 and ver == 3:
            unencrypted_v3 += 1
            if item_sz == 0 or toc_size + 20 > sz or count == 0:
                bad.append({"path": rel, "error": f"bad unencrypted IMG v3 toc_size={toc_size} count={count}"})
    return {
        "ok": len(bad) == 0 and len(imgs) >= EXPECTED_IMG_COUNT,
        "count": len(imgs),
        "expected_min": EXPECTED_IMG_COUNT,
        "unencrypted_v3": unencrypted_v3,
        "bad": bad,
    }


def verify_wtd_archives(game_dir: Path) -> dict:
    wtds = sorted(game_dir.rglob("*.wtd"))
    bad = []
    for p in wtds:
        rel = p.relative_to(game_dir).as_posix()
        data = p.read_bytes()
        if len(data) < 12:
            bad.append({"path": rel, "error": "truncated WTD header"})
            continue
        magic, ver, flags = struct.unpack("<III", data[:12])
        if magic != 0x05435352 or ver != 8:
            bad.append({"path": rel, "error": f"bad RSC magic=0x{magic:08X} ver={ver}"})
            continue
        v_size = (flags & 0x7FF) << (((flags >> 11) & 0xF) + 8)
        p_size = ((flags >> 15) & 0x7FF) << (((flags >> 26) & 0xF) + 8)
        try:
            raw = zlib.decompress(data[12:])
        except zlib.error as exc:
            bad.append({"path": rel, "error": f"zlib error: {exc}"})
            continue
        if len(raw) != v_size + p_size:
            bad.append({"path": rel, "error": f"size mismatch raw={len(raw)} expected={v_size + p_size}"})
    return {
        "ok": len(bad) == 0 and len(wtds) >= EXPECTED_WTD_COUNT,
        "count": len(wtds),
        "expected_min": EXPECTED_WTD_COUNT,
        "bad": bad,
    }


def verify_bik_movies(game_dir: Path) -> dict:
    biks = sorted(game_dir.rglob("*.bik"))
    bad = []
    for p in biks:
        rel = p.relative_to(game_dir).as_posix()
        with p.open("rb") as f:
            hdr = f.read(8)
        if len(hdr) < 8 or hdr[:3] != b"BIK":
            bad.append({"path": rel, "error": f"bad Bink magic {hdr[:4]!r}"})
    return {
        "ok": len(bad) == 0 and len(biks) >= EXPECTED_BIK_COUNT,
        "count": len(biks),
        "expected_min": EXPECTED_BIK_COUNT,
        "bad": bad,
    }


def verify_font_zips_and_chs(game_dir: Path) -> dict:
    zip_results = {}
    all_ok = True
    for zname, required_members in REQUIRED_FONT_ZIPS.items():
        zp = game_dir / zname
        if not zp.is_file():
            zip_results[zname] = {"ok": False, "error": "missing zip"}
            all_ok = False
            continue
        try:
            with zipfile.ZipFile(zp, "r") as zf:
                names = set(zf.namelist())
                missing = []
                sizes = {}
                for m in required_members:
                    if m not in names:
                        missing.append(m)
                    else:
                        info = zf.getinfo(m)
                        if info.file_size <= 0:
                            missing.append(f"{m} (empty)")
                        else:
                            sizes[m] = info.file_size
                z_ok = len(missing) == 0
                if not z_ok:
                    all_ok = False
                zip_results[zname] = {"ok": z_ok, "missing": missing, "sizes": sizes}
        except zipfile.BadZipFile as exc:
            zip_results[zname] = {"ok": False, "error": str(exc)}
            all_ok = False

    chs_dir = game_dir / "plugins" / "GTA4.CHS"
    chs_checks = {}
    ct_path = chs_dir / "char_table.dat"
    if ct_path.is_file():
        ct_bytes = ct_path.read_bytes()
        cnt = struct.unpack("<I", ct_bytes[:4])[0] if len(ct_bytes) >= 4 else 0
        ok_ct = len(ct_bytes) == 4 + cnt * 4 and cnt > 0
        chs_checks["char_table.dat"] = {"ok": ok_ct, "count": cnt, "size": len(ct_bytes)}
        if not ok_ct:
            all_ok = False
    else:
        chs_checks["char_table.dat"] = {"ok": False, "error": "missing"}
        all_ok = False

    whm_path = chs_dir / "whm_table.dat"
    if whm_path.is_file():
        wb = whm_path.read_bytes()
        n_whm = struct.unpack("<I", wb[:4])[0] if len(wb) >= 4 else 0
        pool_off = 4 + n_whm * 8
        pool_sz = struct.unpack("<I", wb[pool_off : pool_off + 4])[0] if len(wb) >= pool_off + 4 else 0
        ok_whm = n_whm > 0 and len(wb) == pool_off + 4 + pool_sz
        chs_checks["whm_table.dat"] = {"ok": ok_whm, "entries": n_whm, "size": len(wb)}
        if not ok_whm:
            all_ok = False
    else:
        chs_checks["whm_table.dat"] = {"ok": False, "error": "missing"}
        all_ok = False

    cj_path = chs_dir / "custom_translations.json"
    if cj_path.is_file():
        try:
            cj = json.loads(cj_path.read_text(encoding="utf-8-sig"))
            ok_cj = isinstance(cj, dict) and len(cj) > 0
            chs_checks["custom_translations.json"] = {"ok": ok_cj, "entries": len(cj)}
            if not ok_cj:
                all_ok = False
        except Exception as exc:
            chs_checks["custom_translations.json"] = {"ok": False, "error": str(exc)}
            all_ok = False
    else:
        chs_checks["custom_translations.json"] = {"ok": False, "error": "missing"}
        all_ok = False

    return {"ok": all_ok, "font_zips": zip_results, "localization_tables": chs_checks}


def verify_game_dir(game_dir: Path) -> dict:
    game_dir = game_dir.resolve()
    exe_res = verify_gtaiv_exe(game_dir / "GTAIV.exe")
    no_stale_d3d9 = not (game_dir / "d3d9.dll").exists()

    gxt_results = {}
    gxt_ok_count = 0
    for rel in REQUIRED_GXTS:
        res = verify_gxt_file(game_dir / rel)
        gxt_results[rel] = res
        if res.get("ok"):
            gxt_ok_count += 1

    rpf_res = verify_rpf_archives(game_dir)
    img_res = verify_img_archives(game_dir)
    wtd_res = verify_wtd_archives(game_dir)
    bik_res = verify_bik_movies(game_dir)
    fonts_chs_res = verify_font_zips_and_chs(game_dir)

    passed = (
        exe_res.get("ok", False)
        and no_stale_d3d9
        and gxt_ok_count == len(REQUIRED_GXTS)
        and rpf_res["ok"]
        and img_res["ok"]
        and wtd_res["ok"]
        and bik_res["ok"]
        and fonts_chs_res["ok"]
    )

    return {
        "game_dir": str(game_dir),
        "gtaiv_exe": exe_res,
        "no_stale_d3d9_dll": no_stale_d3d9,
        "gxt_valid_count": gxt_ok_count,
        "gxt_expected_count": len(REQUIRED_GXTS),
        "gxt_files": gxt_results,
        "rpf": rpf_res,
        "img": img_res,
        "wtd": wtd_res,
        "bik": bik_res,
        "fonts_and_chs": fonts_chs_res,
        "passed": passed,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Tier 0 BYOG GTA IV: TCE Asset Verifier")
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR, help="Read-only GTA IV TCE directory")
    parser.add_argument("--json", action="store_true", help="Print JSON report")
    args = parser.parse_args()

    report = verify_game_dir(args.game_dir)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        exe = report["gtaiv_exe"]
        print(f"=== Tier 0 GTA IV Asset Check: {report['game_dir']} ===")
        print(
            f"GTAIV.exe      : {'PASS' if exe.get('ok') else 'FAIL'} "
            f"(size={exe.get('size')}, sha256_match={exe.get('sha256_match')}, "
            f"ImageBase={exe.get('image_base')}, LAA={exe.get('laa')})"
        )
        print(f"No stale d3d9  : {'PASS' if report['no_stale_d3d9_dll'] else 'FAIL'}")
        print(f"american.gxt   : {report['gxt_valid_count']}/{report['gxt_expected_count']} valid")
        for rel, info in report["gxt_files"].items():
            if not info.get("ok"):
                print(f"  [FAIL] {rel}: {info.get('error')}")
        print(
            f"Archives       : RPF={report['rpf']['count']} ({'PASS' if report['rpf']['ok'] else 'FAIL'}), "
            f"IMG={report['img']['count']} ({'PASS' if report['img']['ok'] else 'FAIL'}), "
            f"WTD={report['wtd']['count']} ({'PASS' if report['wtd']['ok'] else 'FAIL'}), "
            f"BIK={report['bik']['count']} ({'PASS' if report['bik']['ok'] else 'FAIL'})"
        )
        fc = report["fonts_and_chs"]
        print(f"Fonts & CHS    : {'PASS' if fc['ok'] else 'FAIL'}")
        for zname, zinfo in fc["font_zips"].items():
            print(f"  {zname}: {'OK' if zinfo.get('ok') else 'FAIL'} {zinfo.get('missing', '')}")
        print(f"Tier 0 Asset Check: {'PASS' if report['passed'] else 'FAIL'}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
