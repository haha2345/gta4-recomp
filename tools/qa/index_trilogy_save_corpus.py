#!/usr/bin/env python3
"""
tools/qa/index_trilogy_save_corpus.py

Pure Python 3 stdlib indexer and SGTA400 stager for the external GTA IV Trilogy
154-save corpus (.7z archives). Uses /usr/bin/bsdtar with argv lists only
(shell=False, no 7z CLI). Raw .7z archives and saves are never committed to git
or bundled into APKs.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import time
from typing import Any, Dict, List, Optional, Tuple

BSDTAR = "/usr/bin/bsdtar"

# Exact archive filenames (NOTE: TBoGT archive intentionally preserves its literal trailing space!)
ARCHIVE_SPECS: List[Tuple[str, str]] = [
    ("iv", "GTA4全任务100%存档.7z"),
    ("tlad", "GTA4失落与诅咒100%全任务存档.7z"),
    ("tbogt", "GTA4夜生活之曲全金牌全任务100%存档 .7z"),
]

# 4 post-choice branches not pre-saved in the single-playthrough corpus
ONLINE_FORK_GAPS: List[Dict[str, str]] = [
    {
        "id": "kill_dwayne",
        "episode": "iv",
        "shard": "S15",
        "precursor": "IV/SGTA440",
        "reason": "Corpus killed Playboy X (Holland Play); killing Dwayne requires live online fork from IV/SGTA440.",
    },
    {
        "id": "kill_francis",
        "episode": "iv",
        "shard": "S15",
        "precursor": "IV/SGTA469",
        "reason": "Corpus killed Derrick (Blood Brothers); killing Francis requires live online fork from IV/SGTA469.",
    },
    {
        "id": "deal_finalea",
        "episode": "iv",
        "shard": "S16",
        "precursor": "IV/SGTA489",
        "reason": "Corpus chose Revenge (finaleb); Deal ending (finalea) requires live online fork from IV/SGTA489.",
    },
    {
        "id": "kill_brian",
        "episode": "tlad",
        "shard": "S20",
        "precursor": "TLAD/SGTA413",
        "reason": "Corpus spared Brian Jeremy; killing Brian requires live online fork from TLAD/SGTA413.",
    },
]

# Complete 36-shard deterministic test matrix bindings (S00..S35)
SHARD_BINDINGS: List[Dict[str, Any]] = [
    {"shard": "S00", "episode": "iv", "mode": "CLEAN_NEW_GAME", "fixtures": [], "note": "The Cousins Bellic (no IV/SGTA400)"},
    {"shard": "S01", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA409"]},
    {"shard": "S02", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA417"]},
    {"shard": "S03", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA423", "iv:SGTA446"]},
    {"shard": "S04", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA425", "iv:SGTA426"]},
    {"shard": "S05", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA427"]},
    {"shard": "S06", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA432"]},
    {"shard": "S07", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA431", "iv:SGTA433"]},
    {"shard": "S08", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA438", "iv:SGTA474"]},
    {"shard": "S09", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA451"]},
    {"shard": "S10", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA448"]},
    {"shard": "S11", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA452", "iv:SGTA453"]},
    {"shard": "S12", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA457", "iv:SGTA459"]},
    {"shard": "S13", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA463"]},
    {"shard": "S14", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA468", "iv:SGTA475"]},
    {
        "shard": "S15",
        "episode": "iv",
        "mode": "PRECURSOR_SAVE",
        "fixtures": ["iv:SGTA410", "iv:SGTA436", "iv:SGTA440", "iv:SGTA447", "iv:SGTA459", "iv:SGTA469", "iv:SGTA487", "iv:SGTA489"],
        "online_forks": ["kill_dwayne", "kill_francis", "deal_finalea"],
    },
    {
        "shard": "S16",
        "episode": "iv",
        "mode": "PRECURSOR_SAVE",
        "fixtures": ["iv:SGTA491", "iv:SGTA489"],
        "online_forks": ["deal_finalea"],
    },
    {"shard": "S17", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA493", "iv:SGTA4102", "iv:SGTA452", "iv:SGTA467"]},
    {"shard": "S18", "episode": "iv", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA4102", "iv:SGTA451", "iv:SGTA488"]},
    {"shard": "S19", "episode": "tlad", "mode": "CLEAN_NEW_GAME", "fixtures": [], "note": "Clean and Serene (no TLAD/SGTA400)"},
    {
        "shard": "S20",
        "episode": "tlad",
        "mode": "PRECURSOR_SAVE",
        "fixtures": ["tlad:SGTA403", "tlad:SGTA405", "tlad:SGTA412", "tlad:SGTA413"],
        "online_forks": ["kill_brian"],
    },
    {"shard": "S21", "episode": "tlad", "mode": "PRECURSOR_SAVE", "fixtures": ["tlad:SGTA408", "tlad:SGTA420"]},
    {"shard": "S22", "episode": "tlad", "mode": "PRECURSOR_SAVE", "fixtures": ["tlad:SGTA421"]},
    {"shard": "S23", "episode": "tlad", "mode": "PRECURSOR_SAVE", "fixtures": ["tlad:SGTA423", "tlad:SGTA424", "tlad:SGTA411", "tlad:SGTA405"]},
    {"shard": "S24", "episode": "tlad", "mode": "PRECURSOR_SAVE", "fixtures": ["tlad:SGTA424"]},
    {
        "shard": "S25",
        "episode": "tbogt",
        "mode": "CLEAN_NEW_GAME",
        "fixtures": ["tbogt:SGTA402"],
        "note": "I Luv LC uses CLEAN_NEW_GAME (no TBoGT/SGTA400); Practice Swing uses tbogt:SGTA402",
    },
    {"shard": "S26", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA403", "tbogt:SGTA414"]},
    {"shard": "S27", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA412", "tbogt:SGTA408"]},
    {"shard": "S28", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA406", "tbogt:SGTA422"]},
    {"shard": "S29", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA407", "tbogt:SGTA420", "tbogt:SGTA416"]},
    {"shard": "S30", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA410", "tbogt:SGTA425"]},
    {"shard": "S31", "episode": "tbogt", "mode": "PRECURSOR_SAVE", "fixtures": ["tbogt:SGTA427", "tbogt:SGTA428"]},
    {"shard": "S32", "episode": "all", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA4102", "tlad:SGTA424", "tbogt:SGTA428"]},
    {"shard": "S33", "episode": "all", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA4102", "tlad:SGTA424", "tbogt:SGTA428"]},
    {"shard": "S34", "episode": "all", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA4102", "tlad:SGTA424", "tbogt:SGTA428"]},
    {"shard": "S35", "episode": "all", "mode": "PRECURSOR_SAVE", "fixtures": ["iv:SGTA4102", "tlad:SGTA424", "tbogt:SGTA428"]},
]

SLOT_RE = re.compile(r"(?:^|/)((SGTA4\d+))$")


def bsdtar_list(archive_path: pathlib.Path) -> List[str]:
    proc = subprocess.run(
        [BSDTAR, "-tf", str(archive_path)],
        capture_output=True,
        check=True,
        shell=False,
    )
    text = proc.stdout.decode("utf-8", errors="replace")
    return [line.strip() for line in text.splitlines() if line.strip()]


def bsdtar_extract_bytes(archive_path: pathlib.Path, member: str) -> bytes:
    proc = subprocess.run(
        [BSDTAR, "-xOf", str(archive_path), member],
        capture_output=True,
        check=True,
        shell=False,
    )
    return proc.stdout


def parse_and_validate_save(raw: bytes) -> Dict[str, Any]:
    size = len(raw)
    if size < 280:
        return {"ok": False, "block_chain_ok": False, "checksum_ok": False, "error": "too_small"}

    version = struct.unpack_from("<I", raw, 0)[0]
    declared_size = struct.unpack_from("<I", raw, 4)[0]
    magic = raw[12:16]
    title_raw = raw[16:272]
    title = title_raw.decode("utf-16-le", errors="replace").split("\x00", 1)[0]

    off = 272
    block_count = 0
    block_chain_ok = False
    while off + 9 <= size:
        if raw[off : off + 5] == b"BLOCK":
            blen = struct.unpack_from("<I", raw, off + 5)[0]
            if blen < 9 or off + blen > size:
                break
            off += blen
            block_count += 1
        else:
            break

    has_end = (off + 8 == size) and (raw[off + 4 : off + 8] == b"END\x00")
    block_chain_ok = (block_count == 32) and has_end

    checksum_ok = False
    dcsum: Optional[int] = None
    stored_csum: Optional[int] = None
    if has_end:
        stored_csum = struct.unpack_from("<I", raw, off)[0]
        calc_csum = sum(raw[:off]) & 0xFFFFFFFF
        dcsum = (calc_csum - stored_csum) & 0xFFFFFFFF
        checksum_ok = dcsum == 0

    integrity_ok = (
        version == 57
        and declared_size == size
        and magic == b"SAVE"
        and block_chain_ok
        and checksum_ok
    )

    return {
        "ok": integrity_ok,
        "version": version,
        "size_bytes": size,
        "declared_size_bytes": declared_size,
        "magic": magic.decode("ascii", errors="replace"),
        "title": title,
        "block_count": block_count,
        "has_end_marker": has_end,
        "block_chain_ok": block_chain_ok,
        "stored_checksum": f"0x{stored_csum:08x}" if stored_csum is not None else None,
        "dcsum": dcsum,
        "checksum_ok": checksum_ok,
        "sha256": hashlib.sha256(raw).hexdigest(),
    }


def _natural_slot_key(slot: str) -> Tuple[int, str]:
    digits = slot[5:] if slot.startswith("SGTA4") else ""
    try:
        return (int(digits), slot)
    except ValueError:
        return (999999, slot)


def build_manifest(corpus_dir: pathlib.Path) -> Dict[str, Any]:
    if not pathlib.Path(BSDTAR).is_file():
        raise FileNotFoundError(f"Required tool not found: {BSDTAR}")

    saves: List[Dict[str, Any]] = []
    available_keys: set[str] = set()
    sha_to_keys: Dict[str, List[str]] = {}
    archive_summaries: Dict[str, Any] = {}

    integrity_ok = 0
    block_chain_ok = 0
    checksum_ok = 0

    for ep, fname in ARCHIVE_SPECS:
        archive_path = corpus_dir / fname
        if not archive_path.is_file():
            raise FileNotFoundError(f"Missing save archive: {archive_path!r}")

        entries = bsdtar_list(archive_path)
        save_members: List[Tuple[str, str]] = []
        for entry in entries:
            m = SLOT_RE.search(entry)
            if m:
                save_members.append((m.group(1), entry))
        save_members.sort(key=lambda item: _natural_slot_key(item[0]))

        ep_ok = 0
        for slot, member in save_members:
            raw = bsdtar_extract_bytes(archive_path, member)
            info = parse_and_validate_save(raw)
            key = f"{ep}:{slot}"
            available_keys.add(key)
            sha_to_keys.setdefault(info["sha256"], []).append(key)
            if info["ok"]:
                integrity_ok += 1
                ep_ok += 1
            if info["block_chain_ok"]:
                block_chain_ok += 1
            if info["checksum_ok"]:
                checksum_ok += 1
            saves.append(
                {
                    "key": key,
                    "episode": ep,
                    "slot": slot,
                    "member": member,
                    **info,
                }
            )

        archive_summaries[ep] = {
            "archive_name": fname,
            "save_count": len(save_members),
            "integrity_ok": ep_ok,
        }

    dup_groups = {sha: keys for sha, keys in sha_to_keys.items() if len(keys) > 1}

    # Verify all shard fixture references exist in the indexed corpus
    missing_fixtures: List[str] = []
    for sb in SHARD_BINDINGS:
        for fx in sb["fixtures"]:
            if fx not in available_keys:
                missing_fixtures.append(f"{sb['shard']}:{fx}")

    return {
        "schema_version": "2.1.0",
        "extractor": BSDTAR,
        "corpus_policy": "EXTERNAL_READ_ONLY_NO_SAVES_IN_GIT_OR_APK",
        "archives": archive_summaries,
        "total_saves": len(saves),
        "integrity_ok": integrity_ok,
        "block_chain_ok": block_chain_ok,
        "checksum_ok": checksum_ok,
        "duplicate_sha256_groups": len(dup_groups),
        "duplicate_groups_detail": dup_groups,
        "missing_shard_fixtures": missing_fixtures,
        "online_fork_gaps": ONLINE_FORK_GAPS,
        "shard_bindings": SHARD_BINDINGS,
        "saves": saves,
    }


def stage_save(
    corpus_dir: pathlib.Path,
    spec: str,
    out_dir: pathlib.Path,
    profile_src: Optional[pathlib.Path],
) -> Dict[str, Any]:
    if ":" not in spec:
        raise ValueError(f"Invalid --stage-save spec '{spec}', expected <ep>:<slot>")
    ep, slot = spec.split(":", 1)
    ep = ep.lower().strip()
    slot = slot.strip()

    archive_map = dict(ARCHIVE_SPECS)
    if ep not in archive_map:
        raise ValueError(f"Unknown episode '{ep}' (expected one of {sorted(archive_map)})")
    archive_path = corpus_dir / archive_map[ep]
    if not archive_path.is_file():
        raise FileNotFoundError(f"Missing save archive: {archive_path!r}")

    entries = bsdtar_list(archive_path)
    matched_member: Optional[str] = None
    for entry in entries:
        m = SLOT_RE.search(entry)
        if m and m.group(1) == slot:
            matched_member = entry
            break
    if matched_member is None:
        raise KeyError(f"Slot '{slot}' not found in archive '{archive_map[ep]}'")

    raw = bsdtar_extract_bytes(archive_path, matched_member)
    info = parse_and_validate_save(raw)
    if not info["ok"]:
        raise RuntimeError(f"Integrity validation failed for {ep}:{slot}: {info}")

    out_dir.mkdir(parents=True, exist_ok=True)
    # Remove any existing SGTA400..SGTA415 in out_dir
    removed: List[str] = []
    for idx in range(16):
        cand = out_dir / f"SGTA4{idx:02d}"
        if cand.exists() or cand.is_symlink():
            cand.unlink()
            removed.append(cand.name)

    dest = out_dir / "SGTA400"
    tmp = out_dir / "SGTA400.tmp"
    tmp.write_bytes(raw)
    tmp.replace(dest)

    # Round mtime to even second +2s so game treats staged slot as newest
    mtime = (int(time.time()) // 2) * 2 + 2
    os.utime(dest, (mtime, mtime))

    copied_profile: List[str] = []
    if profile_src is not None and profile_src.is_dir():
        for name in ("ControlMap.dat", "ProfileSettings"):
            src_file = profile_src / name
            if src_file.is_file():
                shutil.copy2(src_file, out_dir / name)
                copied_profile.append(name)

    return {
        "staged": f"{ep}:{slot}",
        "member": matched_member,
        "dest": str(dest),
        "size_bytes": info["size_bytes"],
        "sha256": info["sha256"],
        "title": info["title"],
        "mtime": mtime,
        "removed_slots": removed,
        "copied_profile_files": copied_profile,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Index or stage GTA IV Trilogy save corpus (.7z)")
    parser.add_argument(
        "--corpus-dir",
        default=os.environ.get("GTA4_SAVE_CORPUS_DIR", ".."),
        help="Directory containing the 3 external .7z save archives",
    )
    parser.add_argument("--out", help="Output path for trilogy_save_corpus_manifest.json")
    parser.add_argument("--stage-save", help="Stage <ep>:<slot> into --out-dir as SGTA400")
    parser.add_argument("--out-dir", help="Target profile save directory for --stage-save")
    parser.add_argument("--profile-src", help="Optional directory to copy ControlMap.dat/ProfileSettings from")
    args = parser.parse_args(argv)

    corpus_dir = pathlib.Path(args.corpus_dir)

    if args.stage_save:
        if not args.out_dir:
            parser.error("--out-dir is required with --stage-save")
        profile_src = pathlib.Path(args.profile_src) if args.profile_src else None
        result = stage_save(corpus_dir, args.stage_save, pathlib.Path(args.out_dir), profile_src)
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0

    if not args.out:
        parser.error("--out is required when not using --stage-save")

    manifest = build_manifest(corpus_dir)
    out_path = pathlib.Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    ok = (
        manifest["total_saves"] == 154
        and manifest["integrity_ok"] == 154
        and manifest["block_chain_ok"] == 154
        and manifest["checksum_ok"] == 154
        and manifest["duplicate_sha256_groups"] == 0
        and len(manifest["shard_bindings"]) == 36
        and len(manifest["missing_shard_fixtures"]) == 0
    )
    if not ok:
        print(
            f"[FAIL] Save corpus verification failed: total={manifest['total_saves']} "
            f"integrity={manifest['integrity_ok']} blocks={manifest['block_chain_ok']} "
            f"csum={manifest['checksum_ok']} dups={manifest['duplicate_sha256_groups']} "
            f"missing_fixtures={manifest['missing_shard_fixtures']}",
            file=sys.stderr,
        )
        return 1

    print(
        f"[OK] Indexed {manifest['total_saves']}/154 saves "
        f"(integrity={manifest['integrity_ok']}, blocks={manifest['block_chain_ok']}, "
        f"checksum={manifest['checksum_ok']}, dups={manifest['duplicate_sha256_groups']}, "
        f"shards={len(manifest['shard_bindings'])})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
