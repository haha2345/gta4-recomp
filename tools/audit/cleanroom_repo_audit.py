#!/usr/bin/env python3
"""
Tier 0 Clean-Room & BYOG Repository Audit for gta4-recomp.

Ensures the repository contains:
  - 0 forbidden proprietary binary/asset/keystore extensions
  - 0 copied GTAIV.exe PE slices or lifted dumps
  - 0 references to excluded DRM/crack binaries or forbidden trailing RVA region
  - 0 external .asi injection dependencies in code/build scripts
  - Valid .gitignore BYOG rules
"""
from __future__ import annotations

from fnmatch import fnmatchcase
import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

FORBIDDEN_EXTS_ALL = {
    ".exe", ".dll", ".rpf", ".img", ".wtd", ".wdr", ".wdd", ".wbd",
    ".wft", ".whm", ".wpl", ".gxt", ".bik", ".sco", ".fxc", ".awc",
    ".asi", ".ttf", ".otf", ".zip", ".jks", ".keystore", ".apk", ".aab",
}

FORBIDDEN_TRACKED_EXTS = FORBIDDEN_EXTS_ALL | {
    ".dat", ".bin", ".pak", ".dds", ".tga", ".wmv", ".sav",
    ".dxvk-cache", ".o", ".obj", ".a", ".lib", ".so", ".dex", ".class",
}

ALLOWED_BAKED_ASSETS = {
    "build/assets/rp6_fonts.pak",
    "build/assets/rp6_font_metrics.bin",
    "build/assets/rp6_buttons.pak",
}

ALLOWED_TURNIP_DRIVER_RE = re.compile(r"build/android_arm64/drivers/Turnip_[^/]+\.zip")
ALLOWED_ANDROID_APK_RE = re.compile(r"build/android_arm64/gta4-recomp-[^/]+\.apk")
ALLOWED_MACOS_RELEASE_RE = re.compile(r"build/macos_release/GTA4Recomp-macOS-arm64-[^/]+\.zip")
ALLOWED_ANDROID_KEYSTORE_RE = re.compile(r"android/keystore/[^/]+\.jks")

# Constructed dynamically so this auditor never embeds raw forbidden literals.
_DRM_NAMES = (
    "1911" + ".dll",
    "launc" + ".dll",
    "MTLX" + ".dll",
    "socialclub" + ".dll",
    "orig_socialclub" + ".dll",
)
_ASI_NAMES = (
    "GTAIV.EFLC.FusionFix" + ".asi",
    "GTA4.CHS" + ".asi",
    "RP6.HandheldCore" + ".asi",
)
_FORBIDDEN_RVA_START = 0x00A72EFA + 6  # 0x00A72F00
_FORBIDDEN_VA_START = 0x00D90000 + _FORBIDDEN_RVA_START
_FORBIDDEN_RVA_LITERALS = (
    f"0x{_FORBIDDEN_RVA_START:08x}",
    f"0x{_FORBIDDEN_RVA_START:06x}",
    f"0x{_FORBIDDEN_VA_START:08x}",
)

TEXT_SCAN_EXTS = {
    ".py", ".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hh",
    ".sh", ".kt", ".kts", ".java", ".gradle", ".xml", ".json",
    ".txt", ".cmake", ".yml", ".yaml", ".toml", ".ini", ".cfg",
}

REQUIRED_GITIGNORE_TOKENS = [
    "*.exe", "*.dll", "*.rpf", "*.img", "*.wtd", "*.gxt",
    "*.bik", "*.ttf", "*.zip", "*.jks", "*.apk", "build/", "generated/",
]


def _git_tracked_files(repo_root: Path) -> set[str]:
    if not (repo_root / ".git").exists():
        return set()
    try:
        res = subprocess.run(
            ["git", "-C", str(repo_root), "ls-files", "-z"],
            capture_output=True,
            check=True,
        )
        items = res.stdout.decode("utf-8", errors="replace").split("\0")
        return {x.replace("\\", "/") for x in items if x}
    except Exception:
        return set()


def _parse_gitignore_rules(gi_text: str) -> list[tuple[bool, str]]:
    """Parse non-comment .gitignore lines into (is_negated, pattern) pairs."""
    rules: list[tuple[bool, str]] = []
    for raw in gi_text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        neg = line.startswith("!")
        if neg:
            line = line[1:].strip()
        if line:
            rules.append((neg, line))
    return rules


def _matches_gitignore_rule(rel_p: str, rule: str) -> bool:
    """Match a POSIX relative file path against a single .gitignore pattern."""
    dir_only = rule.endswith("/")
    pat = rule.rstrip("/")
    anchored = pat.startswith("/") or "/" in pat
    pat = pat.lstrip("/")
    if not pat:
        return False

    parts = rel_p.split("/")
    parent_prefixes = ["/".join(parts[:i]) for i in range(1, len(parts))]

    if dir_only:
        if anchored:
            return any(fnmatchcase(prefix, pat) for prefix in parent_prefixes)
        return any(fnmatchcase(d, pat) for d in parts[:-1])

    if anchored:
        return fnmatchcase(rel_p, pat) or any(
            fnmatchcase(prefix, pat) for prefix in parent_prefixes
        )
    return fnmatchcase(parts[-1], pat) or any(fnmatchcase(d, pat) for d in parts[:-1])


def _find_gitignored_paths(
    repo_root: Path,
    candidates: list[str],
    gi_rules: list[tuple[bool, str]],
) -> set[str]:
    """Return subset of candidate relative paths that are ignored by .gitignore."""
    if not candidates:
        return set()
    if (repo_root / ".git").exists():
        try:
            res = subprocess.run(
                ["git", "-C", str(repo_root), "check-ignore", "-z", "--stdin"],
                input=("\0".join(candidates) + "\0").encode("utf-8"),
                capture_output=True,
            )
            if res.returncode in (0, 1):
                items = res.stdout.decode("utf-8", errors="replace").split("\0")
                return {x.replace("\\", "/") for x in items if x}
        except Exception:
            pass

    ignored: set[str] = set()
    for rel_p in candidates:
        is_ignored = False
        for neg, rule in gi_rules:
            if _matches_gitignore_rule(rel_p, rule):
                is_ignored = not neg
        if is_ignored:
            ignored.add(rel_p)
    return ignored


def _is_pe_header(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            head = f.read(64)
        if len(head) < 64 or head[:2] != b"MZ":
            return False
        pe_off = int.from_bytes(head[60:64], "little")
        if pe_off < 64 or pe_off > 4096:
            return False
        with path.open("rb") as f:
            f.seek(pe_off)
            return f.read(4) == b"PE\x00\x00"
    except OSError:
        return False


def _match_gitignored_artifact(rel_p: str, fn: str) -> str | None:
    """Return violation detail if rel_p is a conditional local build/keystore artifact."""
    if ALLOWED_TURNIP_DRIVER_RE.fullmatch(rel_p) and "misans" not in fn.lower():
        return "Turnip driver package must be gitignored and untracked"
    if ALLOWED_ANDROID_APK_RE.fullmatch(rel_p):
        return "Android APK build artifact must be gitignored and untracked"
    if ALLOWED_MACOS_RELEASE_RE.fullmatch(rel_p):
        return "macOS release archive must be gitignored and untracked"
    if ALLOWED_ANDROID_KEYSTORE_RE.fullmatch(rel_p):
        return "Android keystore must be gitignored and untracked"
    return None


def audit_repo(repo_root: Path) -> dict:
    repo_root = repo_root.resolve()
    violations: list[dict] = []
    files_scanned = 0
    tracked = _git_tracked_files(repo_root)

    def add_violation(category: str, rel_path: str, detail: str) -> None:
        violations.append({
            "category": category,
            "path": rel_path,
            "detail": detail,
        })

    # 1. Validate .gitignore presence and mandatory BYOG rules
    gitignore_path = repo_root / ".gitignore"
    gi_rules: list[tuple[bool, str]] = []
    if not gitignore_path.is_file():
        add_violation("gitignore", ".gitignore", "Missing .gitignore in repository root")
    else:
        gi_text = gitignore_path.read_text(encoding="utf-8", errors="replace")
        gi_lines = {
            line.strip()
            for line in gi_text.splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        }
        gi_rules = _parse_gitignore_rules(gi_text)
        for tok in REQUIRED_GITIGNORE_TOKENS:
            if tok not in gi_lines:
                add_violation("gitignore", ".gitignore", f"Missing required BYOG rule: {tok}")

    # 2. Check tracked files for forbidden extensions
    for rel in sorted(tracked):
        ext = Path(rel).suffix.lower()
        if ext in FORBIDDEN_TRACKED_EXTS:
            add_violation("tracked_proprietary_ext", rel, f"Forbidden tracked extension: {ext}")
        if rel.startswith("build/") or rel.startswith("generated/") or rel.startswith("lifted/"):
            add_violation("tracked_build_artifact", rel, "Build/lifted output must not be tracked")

    # 3. Walk working tree
    hex_byte_array_re = re.compile(r"(?:0x[0-9a-fA-F]{2}\s*,\s*){512,}")
    hex_rva_re = re.compile(r"\b0x[0-9a-fA-F]{6,8}\b")

    walk_entries: list[tuple[Path, str, str, str]] = []
    gitignore_candidates: list[str] = []

    for dirpath, dirnames, filenames in os.walk(repo_root):
        dirnames[:] = [d for d in dirnames if d not in {".git", "__pycache__", ".pytest_cache"}]
        cur_dir = Path(dirpath)
        rel_dir = cur_dir.relative_to(repo_root).as_posix()

        if rel_dir == "lifted" or rel_dir.startswith("lifted/"):
            for fn in filenames:
                rel_p = f"{rel_dir}/{fn}"
                add_violation("copied_lifted_slice", rel_p, "Lifted directory present in repo")
            continue

        is_generated_dir = rel_dir == "generated" or rel_dir.startswith("generated/")
        for fn in filenames:
            fpath = cur_dir / fn
            rel_p = f"{rel_dir}/{fn}" if rel_dir != "." else fn
            walk_entries.append((fpath, rel_p, rel_dir, fn))
            if is_generated_dir or _match_gitignored_artifact(rel_p, fn) is not None:
                gitignore_candidates.append(rel_p)

    gitignored_paths = _find_gitignored_paths(repo_root, gitignore_candidates, gi_rules)

    for fpath, rel_p, rel_dir, fn in walk_entries:
        if rel_dir == "generated" or rel_dir.startswith("generated/"):
            if rel_p in tracked:
                continue  # Already flagged in step 2 as tracked_build_artifact
            if rel_p not in gitignored_paths:
                add_violation("copied_lifted_slice", rel_p, "File inside generated/ must be gitignored")
                continue

        files_scanned += 1
        ext = fpath.suffix.lower()

        artifact_err = _match_gitignored_artifact(rel_p, fn)
        if artifact_err is not None:
            if rel_p not in tracked and rel_p in gitignored_paths:
                continue
            add_violation("forbidden_extension", rel_p, artifact_err)
            continue

        if ext in FORBIDDEN_EXTS_ALL:
            add_violation("forbidden_extension", rel_p, f"Forbidden proprietary extension: {ext}")
            continue

        if ext in {".dat", ".bin", ".pak"} and rel_p not in ALLOWED_BAKED_ASSETS:
            add_violation("forbidden_binary_asset", rel_p, f"Unexpected binary asset outside build/assets/: {ext}")
            continue

        if rel_p in ALLOWED_BAKED_ASSETS:
            continue

        if _is_pe_header(fpath):
            add_violation("pe_binary_slice", rel_p, "File contains a Windows PE (MZ/PE) executable header")
            continue

        # Exempt docs/ for design documentation explaining clean-room boundaries
        is_docs = rel_p == "docs" or rel_p.startswith("docs/") or rel_p == "README.md"
        is_self = rel_p == "tools/audit/cleanroom_repo_audit.py"
        if is_docs or is_self:
            continue

        if ext in TEXT_SCAN_EXTS or fn in {"CMakeLists.txt", "Makefile"}:
            try:
                raw_text = fpath.read_text(encoding="utf-8", errors="replace")
            except OSError as exc:
                add_violation("io_error", rel_p, str(exc))
                continue

            lower_text = raw_text.lower()

            for drm in _DRM_NAMES:
                if drm.lower() in lower_text:
                    add_violation("drm_reference", rel_p, f"Forbidden DRM/crack binary reference: {drm}")

            for asi in _ASI_NAMES:
                if asi.lower() in lower_text:
                    add_violation("asi_dependency", rel_p, f"Forbidden external .asi plugin reference: {asi}")

            for lit in _FORBIDDEN_RVA_LITERALS:
                if lit in lower_text:
                    add_violation("forbidden_rva_region", rel_p, f"Forbidden trailing RVA/VA literal: {lit}")

            if hex_byte_array_re.search(raw_text):
                add_violation("copied_exe_slice", rel_p, "Large raw hex byte array (>=512 bytes) detected")

            # Flag lifter/slice files referencing RVAs in forbidden padding [0x00A72F00, 0x00C2DD34)
            if "lift" in rel_p.lower() or "slice" in rel_p.lower() or "rva" in lower_text:
                for m in hex_rva_re.finditer(raw_text):
                    val = int(m.group(0), 16)
                    if _FORBIDDEN_RVA_START <= val < 0x00C2DD34:
                        add_violation(
                            "forbidden_rva_range",
                            rel_p,
                            f"RVA {m.group(0)} falls in excluded trailing padding zone",
                        )

    passed = len(violations) == 0
    return {
        "repo_root": str(repo_root),
        "files_scanned": files_scanned,
        "tracked_count": len(tracked),
        "cleanroom_violations": len(violations),
        "violations": violations,
        "passed": passed,
    }


def main() -> int:
    default_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Tier 0 Clean-Room Repository Audit for gta4-recomp")
    parser.add_argument("--repo-root", type=Path, default=default_root, help="Repository root path")
    parser.add_argument("--json", action="store_true", help="Print JSON report")
    args = parser.parse_args()

    report = audit_repo(args.repo_root)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== Tier 0 Clean-Room Repo Audit: {report['repo_root']} ===")
        print(f"Files scanned       : {report['files_scanned']} (tracked: {report['tracked_count']})")
        print(f"Clean-room violations: {report['cleanroom_violations']}")
        for v in report["violations"]:
            print(f"  [FAIL] {v['category']} | {v['path']} | {v['detail']}")
        status = "PASS" if report["passed"] else "FAIL"
        print(f"Tier 0 Clean-Room Audit: {status}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
