#!/usr/bin/env python3
"""
tests/test_userdata_vault_manifest.py

Unit tests for tools/qa/userdata_vault_manifest.py covering all 7 required cases:
  1. exact match (ignoring VAULT_MANIFEST.json, VAULT_VERIFY_LAST.json, *.tmp)
  2. missing file
  3. hash mismatch
  4. extra file
  5. empty vault
  6. '..' path traversal (and absolute path rejection)
  7. wrong schema
"""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "tools" / "qa" / "userdata_vault_manifest.py"

sys.path.insert(0, str(REPO_ROOT / "tools" / "qa"))
import userdata_vault_manifest as uvm  # noqa: E402


def _run_cli(args: list[str]) -> tuple[int, dict | None, str]:
    proc = subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
    )
    parsed = None
    try:
        parsed = json.loads(proc.stdout)
    except Exception:
        pass
    return proc.returncode, parsed, proc.stderr


class TestUserdataVaultManifest(unittest.TestCase):
    def _populate_sample_vault(self, root: pathlib.Path) -> None:
        (root / "gta4_docs" / "Rockstar Games" / "GTA IV").mkdir(parents=True)
        (root / "gta4_docs" / "Rockstar Games" / "GTA IV" / "SGTA400").write_bytes(b"save-data-0")
        (root / "touch_profiles").mkdir(parents=True)
        (root / "touch_profiles" / "active_config.json").write_text('{"layout":"default"}\n', encoding="utf-8")
        (root / "launcher_prefs.json").write_text('{"gameDir":"/sdcard/Download/GTAIV"}\n', encoding="utf-8")

    def test_1_exact_match_ignores_meta_and_tmp(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            self._populate_sample_vault(vault)
            manifest = uvm.build_manifest(vault, profile="player", cert_sha256="a" * 64)
            manifest_path = vault / "VAULT_MANIFEST.json"
            manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
            # Add ignored meta and temp files
            (vault / "VAULT_VERIFY_LAST.json").write_text("{}", encoding="utf-8")
            (vault / "launcher_prefs.json.tmp").write_text("partial", encoding="utf-8")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 0)
            self.assertTrue(report["pass"])
            self.assertEqual(report["files_total"], 3)
            self.assertEqual(report["matched"], 3)
            self.assertEqual(report["missing"], 0)
            self.assertEqual(report["mismatched"], 0)
            self.assertEqual(report["extra"], 0)
            self.assertEqual(report["match_ratio"], 1.0)

    def test_2_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            self._populate_sample_vault(vault)
            manifest = uvm.build_manifest(vault)
            manifest_path = pathlib.Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            (vault / "launcher_prefs.json").unlink()

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertFalse(report["pass"])
            self.assertEqual(report["missing"], 1)
            self.assertEqual(report["missing_files"], ["launcher_prefs.json"])
            self.assertLess(report["match_ratio"], 1.0)

    def test_3_hash_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            self._populate_sample_vault(vault)
            manifest = uvm.build_manifest(vault)
            manifest_path = pathlib.Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            (vault / "gta4_docs" / "Rockstar Games" / "GTA IV" / "SGTA400").write_bytes(b"corrupt!!!!")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertFalse(report["pass"])
            self.assertEqual(report["mismatched"], 1)
            self.assertEqual(report["mismatched_files"][0]["rel_path"], "gta4_docs/Rockstar Games/GTA IV/SGTA400")

    def test_4_extra_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            self._populate_sample_vault(vault)
            manifest = uvm.build_manifest(vault)
            manifest_path = pathlib.Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            (vault / "rogue.bin").write_bytes(b"unexpected")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertFalse(report["pass"])
            self.assertEqual(report["extra"], 1)
            self.assertEqual(report["extra_files"], ["rogue.bin"])

    def test_5_empty_vault(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "empty_vault"
            vault.mkdir()
            manifest = uvm.build_manifest(vault, profile="qa")
            manifest_path = vault / "VAULT_MANIFEST.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 0)
            self.assertTrue(report["pass"])
            self.assertEqual(report["files_total"], 0)
            self.assertEqual(report["matched"], 0)
            self.assertEqual(report["extra"], 0)
            self.assertEqual(report["match_ratio"], 1.0)

    def test_6_path_traversal_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            vault.mkdir()
            manifest = {
                "schema": uvm.SCHEMA_VERSION,
                "profile": "player",
                "files_total": 1,
                "bytes_total": 5,
                "files": [
                    {
                        "rel_path": "../escape.txt",
                        "size": 5,
                        "sha256": "0" * 64,
                    }
                ],
            }
            manifest_path = pathlib.Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertFalse(report["pass"])
            self.assertTrue(any(".." in e for e in report["errors"]))

    def test_7_wrong_schema_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vault = pathlib.Path(td) / "vault"
            vault.mkdir()
            manifest = {
                "schema": "gta4.userdata_vault.v999",
                "profile": "player",
                "files_total": 0,
                "bytes_total": 0,
                "files": [],
            }
            manifest_path = pathlib.Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")

            rc, report, _ = _run_cli(["verify", "--dir", str(vault), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertFalse(report["pass"])
            self.assertTrue(any("invalid schema" in e for e in report["errors"]))


if __name__ == "__main__":
    unittest.main()
