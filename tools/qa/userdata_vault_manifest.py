#!/usr/bin/env python3
"""
tools/qa/userdata_vault_manifest.py

Pure Python 3 stdlib manifest builder, validator, and crosschecker for
GTA IV Recomp Y700 userdata vaults (schema: gta4.userdata_vault.v1).
Zero third-party pip dependencies.

Exit codes:
  0  PASS
  1  Validation/verification failure (schema error, traversal, missing/mismatched/extra)
  3  CLI argument, missing input file, or JSON parse error
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import pathlib
import re
import sys
from typing import Any, Dict, List, Optional, Set, Tuple

SCHEMA_VERSION = "gta4.userdata_vault.v1"
VALID_PROFILES = ("player", "qa")
IGNORED_EXACT_NAMES = frozenset({"VAULT_MANIFEST.json", "VAULT_VERIFY_LAST.json"})
TRANSIENT_SUFFIX_RE = re.compile(r"(?:\.tmp(?:\.\d+)?|\.bak(?:$|[._-].*|\d+))$", re.IGNORECASE)
ALSOFT_CONF_RE = re.compile(r"^alsoft.*\.conf$", re.IGNORECASE)
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
DRIVE_PREFIX_RE = re.compile(r"^[A-Za-z]:")


def is_ignored_rel_path(rel_path: str) -> bool:
    name = pathlib.PurePosixPath(rel_path).name
    return (
        name in IGNORED_EXACT_NAMES
        or bool(TRANSIENT_SUFFIX_RE.search(name))
        or bool(ALSOFT_CONF_RE.match(name))
    )


def validate_rel_path(rel_path: Any) -> Tuple[bool, str]:
    if not isinstance(rel_path, str) or not rel_path:
        return False, f"invalid rel_path {rel_path!r}: must be a non-empty string"
    if "\x00" in rel_path:
        return False, f"invalid rel_path {rel_path!r}: contains NUL byte"
    if "\\" in rel_path:
        return False, f"invalid rel_path {rel_path!r}: must use POSIX '/' separators"
    if rel_path.startswith("/") or DRIVE_PREFIX_RE.match(rel_path):
        return False, f"invalid rel_path {rel_path!r}: absolute path forbidden"
    parts = rel_path.split("/")
    for part in parts:
        if part in ("", ".", ".."):
            return False, f"invalid rel_path {rel_path!r}: contains forbidden segment {part!r}"
    return True, ""


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def scan_vault_dir(root: pathlib.Path) -> Tuple[Dict[str, Dict[str, Any]], List[str]]:
    entries: Dict[str, Dict[str, Any]] = {}
    errors: List[str] = []
    if not root.is_dir():
        return entries, [f"vault directory does not exist: {root}"]

    root_resolved = root.resolve()
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        filenames.sort()
        dp = pathlib.Path(dirpath)
        for fname in filenames:
            fp = dp / fname
            rel_posix = fp.relative_to(root).as_posix()
            if is_ignored_rel_path(rel_posix):
                continue
            if fp.is_symlink():
                errors.append(f"unexpected symlink in vault: {rel_posix}")
                continue
            if not fp.is_file():
                continue
            try:
                fp.resolve().relative_to(root_resolved)
            except ValueError:
                errors.append(f"path escapes vault root: {rel_posix}")
                continue
            st = fp.stat()
            entries[rel_posix] = {
                "rel_path": rel_posix,
                "size": int(st.st_size),
                "sha256": sha256_file(fp),
                "mtime": int(st.st_mtime),
            }
    return entries, errors


def build_manifest(
    root: pathlib.Path,
    profile: str = "player",
    cert_sha256: str = "",
    inventory_unmigrated: Optional[List[Dict[str, str]]] = None,
) -> Dict[str, Any]:
    if profile not in VALID_PROFILES:
        raise ValueError(f"invalid profile {profile!r}; expected one of {VALID_PROFILES}")
    entries_map, errors = scan_vault_dir(root)
    if errors:
        raise ValueError("; ".join(errors))
    files = [entries_map[k] for k in sorted(entries_map.keys())]
    bytes_total = sum(item["size"] for item in files)
    manifest: Dict[str, Any] = {
        "schema": SCHEMA_VERSION,
        "profile": profile,
        "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "cert_sha256": cert_sha256.lower(),
        "files_total": len(files),
        "bytes_total": bytes_total,
        "files": files,
    }
    if inventory_unmigrated is not None:
        manifest["inventory_unmigrated"] = inventory_unmigrated
    return manifest


def validate_manifest_schema(manifest: Any) -> Tuple[List[str], Dict[str, Dict[str, Any]]]:
    errors: List[str] = []
    parsed_files: Dict[str, Dict[str, Any]] = {}

    if not isinstance(manifest, dict):
        return ["manifest root must be a JSON object"], parsed_files

    schema = manifest.get("schema")
    if schema != SCHEMA_VERSION:
        errors.append(f"invalid schema {schema!r} (expected {SCHEMA_VERSION!r})")

    profile = manifest.get("profile")
    if profile is not None and profile not in VALID_PROFILES:
        errors.append(f"invalid profile {profile!r} (expected one of {VALID_PROFILES})")

    files = manifest.get("files")
    if not isinstance(files, list):
        errors.append("manifest 'files' must be a list")
        return errors, parsed_files

    total_size = 0
    for idx, entry in enumerate(files):
        if not isinstance(entry, dict):
            errors.append(f"files[{idx}] must be an object")
            continue
        rel = entry.get("rel_path")
        ok, err = validate_rel_path(rel)
        if not ok:
            errors.append(f"files[{idx}]: {err}")
            continue
        if rel in parsed_files:
            errors.append(f"files[{idx}]: duplicate rel_path {rel!r}")
            continue

        size = entry.get("size")
        if isinstance(size, bool) or not isinstance(size, int) or size < 0:
            errors.append(f"files[{idx}] ({rel}): invalid size {size!r}")
            continue

        digest = entry.get("sha256")
        if not isinstance(digest, str) or not SHA256_RE.match(digest.lower()):
            errors.append(f"files[{idx}] ({rel}): invalid sha256 {digest!r}")
            continue

        total_size += size
        parsed_files[rel] = {
            "rel_path": rel,
            "size": size,
            "sha256": digest.lower(),
            "mtime": entry.get("mtime", 0),
        }

    files_total = manifest.get("files_total")
    if files_total is not None:
        if isinstance(files_total, bool) or not isinstance(files_total, int):
            errors.append(f"invalid files_total {files_total!r}")
        elif files_total != len(files):
            errors.append(f"files_total={files_total} does not match len(files)={len(files)}")

    bytes_total = manifest.get("bytes_total")
    if bytes_total is not None:
        if isinstance(bytes_total, bool) or not isinstance(bytes_total, int):
            errors.append(f"invalid bytes_total {bytes_total!r}")
        elif not errors and bytes_total != total_size:
            errors.append(f"bytes_total={bytes_total} does not match sum(size)={total_size}")

    return errors, parsed_files


def compare_expected_vs_actual(
    manifest: Any,
    actual_entries: Dict[str, Dict[str, Any]],
    scan_errors: Optional[List[str]] = None,
) -> Dict[str, Any]:
    errors: List[str] = list(scan_errors or [])
    schema_errors, expected = validate_manifest_schema(manifest)
    errors.extend(schema_errors)

    profile = manifest.get("profile", "unknown") if isinstance(manifest, dict) else "unknown"
    schema = manifest.get("schema", "") if isinstance(manifest, dict) else ""

    if schema_errors:
        return {
            "schema": schema,
            "profile": profile,
            "files_total": len(expected),
            "bytes_total": sum(e["size"] for e in expected.values()),
            "matched": 0,
            "missing": 0,
            "mismatched": 0,
            "extra": 0,
            "match_ratio": 0.0,
            "missing_files": [],
            "mismatched_files": [],
            "extra_files": [],
            "errors": errors,
            "pass": False,
        }

    matched = 0
    missing_files: List[str] = []
    mismatched_files: List[Dict[str, Any]] = []
    extra_files: List[str] = []

    for rel in sorted(expected.keys()):
        exp = expected[rel]
        act = actual_entries.get(rel)
        if act is None:
            missing_files.append(rel)
            continue
        size_mismatch = act.get("size") is not None and act["size"] != exp["size"]
        hash_mismatch = act["sha256"].lower() != exp["sha256"]
        if size_mismatch or hash_mismatch:
            mismatched_files.append(
                {
                    "rel_path": rel,
                    "expected_size": exp["size"],
                    "actual_size": act.get("size"),
                    "expected_sha256": exp["sha256"],
                    "actual_sha256": act["sha256"].lower(),
                }
            )
            continue
        matched += 1

    expected_keys: Set[str] = set(expected.keys())
    for rel in sorted(actual_entries.keys()):
        if is_ignored_rel_path(rel):
            continue
        if rel not in expected_keys:
            extra_files.append(rel)

    files_total = len(expected)
    bytes_total = sum(e["size"] for e in expected.values())
    if files_total == 0:
        match_ratio = 1.0 if (not extra_files and not errors) else 0.0
    elif matched == files_total:
        match_ratio = 1.0
    else:
        match_ratio = round(matched / files_total, 6)

    passed = (
        not errors
        and not missing_files
        and not mismatched_files
        and not extra_files
        and matched == files_total
    )

    return {
        "schema": schema,
        "profile": profile,
        "files_total": files_total,
        "bytes_total": bytes_total,
        "matched": matched,
        "missing": len(missing_files),
        "mismatched": len(mismatched_files),
        "extra": len(extra_files),
        "match_ratio": match_ratio,
        "missing_files": missing_files,
        "mismatched_files": mismatched_files,
        "extra_files": extra_files,
        "errors": errors,
        "pass": passed,
    }


def verify_vault(root: pathlib.Path, manifest: Any) -> Dict[str, Any]:
    # Always validate schema first so traversal/schema issues are reported cleanly
    schema_errors, expected = validate_manifest_schema(manifest)
    if schema_errors:
        return compare_expected_vs_actual(manifest, {}, schema_errors)

    if not root.is_dir():
        return compare_expected_vs_actual(
            manifest,
            {},
            [f"vault directory does not exist: {root}"],
        )

    root_resolved = root.resolve()
    path_errors: List[str] = []
    for rel in sorted(expected.keys()):
        candidate = (root / rel).resolve()
        try:
            candidate.relative_to(root_resolved)
        except ValueError:
            path_errors.append(f"path escapes vault root: {rel}")

    actual_entries, scan_errors = scan_vault_dir(root)
    return compare_expected_vs_actual(manifest, actual_entries, path_errors + scan_errors)


def parse_actual_list(text: str) -> Tuple[Dict[str, Dict[str, Any]], List[str]]:
    """
    Parse lines emitted by on-device toybox scan.
    Supported formats:
      <64-hex>|<size>|<rel_path>
      <64-hex>  <rel_path>
    """
    entries: Dict[str, Dict[str, Any]] = {}
    errors: List[str] = []
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line:
            continue
        if "|" in line:
            parts = line.split("|", 2)
            if len(parts) != 3:
                errors.append(f"actual:{lineno}: malformed pipe-delimited line")
                continue
            digest, size_s, rel = parts[0].strip().lower(), parts[1].strip(), parts[2].lstrip("./")
            try:
                size_v: Optional[int] = int(size_s)
            except ValueError:
                errors.append(f"actual:{lineno}: invalid size {size_s!r}")
                continue
        else:
            parts = line.split(None, 1)
            if len(parts) != 2:
                errors.append(f"actual:{lineno}: malformed checksum line")
                continue
            digest = parts[0].strip().lower()
            rel = parts[1].lstrip("*").strip()
            if rel.startswith("./"):
                rel = rel[2:]
            size_v = None

        if not SHA256_RE.match(digest):
            errors.append(f"actual:{lineno}: invalid sha256 {digest!r}")
            continue
        ok, err = validate_rel_path(rel)
        if not ok:
            errors.append(f"actual:{lineno}: {err}")
            continue
        if is_ignored_rel_path(rel):
            continue
        entries[rel] = {
            "rel_path": rel,
            "size": size_v,
            "sha256": digest,
        }
    return entries, errors


def _write_json(path: Optional[pathlib.Path], data: Dict[str, Any]) -> str:
    rendered = json.dumps(data, ensure_ascii=False, indent=2)
    if path is not None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(rendered + "\n", encoding="utf-8")
    return rendered


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="GTA IV Y700 userdata vault manifest tool")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Build VAULT_MANIFEST.json from a directory")
    p_build.add_argument("--dir", required=True, help="Vault root directory")
    p_build.add_argument("--profile", choices=VALID_PROFILES, default="player")
    p_build.add_argument("--cert-sha256", default="")
    p_build.add_argument("--out", help="Output manifest JSON path")

    p_verify = sub.add_parser("verify", help="Verify a vault directory against VAULT_MANIFEST.json")
    p_verify.add_argument("--dir", required=True, help="Vault root directory")
    p_verify.add_argument("--manifest", required=True, help="Path to VAULT_MANIFEST.json")
    p_verify.add_argument("--json-out", help="Write verification JSON report to this path")

    p_cross = sub.add_parser("crosscheck", help="Compare VAULT_MANIFEST.json against pre-scanned hash list")
    p_cross.add_argument("--manifest", required=True, help="Path to VAULT_MANIFEST.json")
    p_cross.add_argument("--actual", required=True, help="Path to scanned hash list file")
    p_cross.add_argument("--json-out", help="Write crosscheck JSON report to this path")

    args = parser.parse_args(argv)

    if args.cmd == "build":
        vault_dir = pathlib.Path(args.dir)
        if not vault_dir.is_dir():
            print(json.dumps({"error": f"vault dir not found: {vault_dir}"}), file=sys.stderr)
            return 3
        try:
            manifest = build_manifest(vault_dir, profile=args.profile, cert_sha256=args.cert_sha256)
        except Exception as exc:
            print(json.dumps({"error": str(exc)}), file=sys.stderr)
            return 1
        out_path = pathlib.Path(args.out) if args.out else None
        print(_write_json(out_path, manifest))
        return 0

    if args.cmd == "verify":
        manifest_path = pathlib.Path(args.manifest)
        if not manifest_path.is_file():
            print(json.dumps({"error": f"manifest not found: {manifest_path}"}), file=sys.stderr)
            return 3
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception as exc:
            print(json.dumps({"error": f"failed to parse manifest JSON: {exc}"}), file=sys.stderr)
            return 3
        result = verify_vault(pathlib.Path(args.dir), manifest)
        out_path = pathlib.Path(args.json_out) if args.json_out else None
        print(_write_json(out_path, result))
        return 0 if result["pass"] else 1

    if args.cmd == "crosscheck":
        manifest_path = pathlib.Path(args.manifest)
        actual_path = pathlib.Path(args.actual)
        if not manifest_path.is_file():
            print(json.dumps({"error": f"manifest not found: {manifest_path}"}), file=sys.stderr)
            return 3
        if not actual_path.is_file():
            print(json.dumps({"error": f"actual scan file not found: {actual_path}"}), file=sys.stderr)
            return 3
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception as exc:
            print(json.dumps({"error": f"failed to parse manifest JSON: {exc}"}), file=sys.stderr)
            return 3
        actual_entries, parse_errors = parse_actual_list(actual_path.read_text(encoding="utf-8"))
        result = compare_expected_vs_actual(manifest, actual_entries, parse_errors)
        out_path = pathlib.Path(args.json_out) if args.json_out else None
        print(_write_json(out_path, result))
        return 0 if result["pass"] else 1

    return 3


if __name__ == "__main__":
    raise SystemExit(main())
