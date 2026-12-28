#!/usr/bin/env python3
"""
tools/qa/run_gate_fault_injection.py

Bidirectional zero-fake-PASS gate verification harness:
  - >=48 real sandboxed fault-injection cases (L0:8, L1:4, L1_B:9, FR:3, L2:7,
    Trilogy:2, Vault:3, L1_C:6, PHASE_C:8)
  - >=9 clean positive-control cases (1 per gate family)

Calls the REAL repository gate scripts inside isolated TemporaryDirectory()
sandboxes. Builds all test hazard strings from short fragments so tracked
source never triggers L0 self-matches.

Pure Python 3 stdlib only. Exit 0 iff all faults caught & all positive controls PASS.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import audit_fusionfix_parity as aff  # noqa: E402
import audit_g4vk_cache as agc  # noqa: E402
import audit_shadow_striping as ass  # noqa: E402
import audit_tbdr_fdm_contract as atf  # noqa: E402
import img_compare as ic  # noqa: E402
import mac_y700_shard_runner as sr  # noqa: E402
import userdata_vault_manifest as uvm  # noqa: E402
import verify_phase_completion as vpc  # noqa: E402

REAL_GATES = REPO_ROOT / "docs" / "y700_gates_v2.json"
REAL_PHASE_C_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEC_实施方案与里程碑清单.md"
L0_SCRIPT = REPO_ROOT / "tools" / "qa" / "run_l0_ci.sh"
MAC_GATES_SCRIPT = REPO_ROOT / "tools" / "qa" / "run_mac_gates.py"
SHARD_SCRIPT = REPO_ROOT / "tools" / "qa" / "mac_y700_shard_runner.py"
TRILOGY_SCRIPT = REPO_ROOT / "tools" / "qa" / "run_trilogy_regression.py"
VAULT_SCRIPT = REPO_ROOT / "tools" / "qa" / "userdata_vault_manifest.py"
MIGRATE_SCRIPT = REPO_ROOT / "tools" / "android" / "migrate_y700_userdata.sh"
FLIGHT_REC_SCRIPT = REPO_ROOT / "tools" / "qa" / "verify_flight_recorder.py"


def _init_clean_l0_sandbox(root: pathlib.Path, gates_version: str = "2.1.0") -> None:
    (root / "docs").mkdir(parents=True, exist_ok=True)
    (root / "tools" / "android").mkdir(parents=True, exist_ok=True)
    (root / "tools" / "qa").mkdir(parents=True, exist_ok=True)
    (root / "docs" / "y700_gates_v2.json").write_text(
        json.dumps(
            {
                "schema_version": gates_version,
                "environments": {
                    "l0_mac_static_corpus": {},
                    "l1_mac_native_and_ndk": {},
                    "l2_y700_device_audit": {},
                    "l3_y700_device_perf": {},
                },
            }
        ),
        encoding="utf-8",
    )
    (root / "THIRD_PARTY_NOTICES.md").write_text("# Third Party Notices\nClean sandbox.\n", encoding="utf-8")
    (root / "tools" / "android" / "_env.sh").write_text("export ADB=adb\n", encoding="utf-8")
    (root / "tools" / "android" / "build_ffmpeg.sh").write_text(
        "#!/usr/bin/env bash\nCOMMON_FLAGS=(--enable-static --disable-shared)\n",
        encoding="utf-8",
    )
    (root / "tools" / "qa" / "clean.sh").write_text("#!/usr/bin/env bash\necho ok\n", encoding="utf-8")
    (root / "tools" / "qa" / "clean_runner.py").write_text("def ok(): return True\n", encoding="utf-8")


def _commit_sandbox_git(root: pathlib.Path) -> None:
    subprocess.run(["git", "-C", str(root), "init", "-q"], check=True)
    subprocess.run(["git", "-C", str(root), "config", "user.email", "fi@local"], check=True)
    subprocess.run(["git", "-C", str(root), "config", "user.name", "fi"], check=True)
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", "sandbox"], check=True)


def _run_l0(root: pathlib.Path) -> tuple[int, Optional[Dict[str, Any]]]:
    _commit_sandbox_git(root)
    out = root / "_l0_out.json"
    proc = subprocess.run(
        ["bash", str(L0_SCRIPT), "--repo-root", str(root), "--phase", "A", "--json", str(out)],
        capture_output=True,
        text=True,
    )
    data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
    return proc.returncode, data


def _make_smoke_log(path: pathlib.Path, count: int, summary_n: int) -> None:
    lines = [f"[PASS] [{i}/{summary_n}] check_{i}" for i in range(1, count + 1)]
    lines.append(f"ALL {summary_n} SMOKE TESTS PASSED")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _make_elf_json(path: pathlib.Path, sve: int = 0) -> None:
    path.write_text(
        json.dumps(
            {
                "sve": sve,
                "mops": 0,
                "cssc": 0,
                "bionic_collisions": 0,
                "pass": (sve == 0),
            }
        ),
        encoding="utf-8",
    )


def _make_textured_rgb(w: int, h: int) -> bytes:
    buf = bytearray(w * h * 3)
    for y in range(h):
        for x in range(w):
            i = (y * w + x) * 3
            buf[i] = (x * 7 + y * 3 + 40) & 0xFF
            buf[i + 1] = (x * 5 + y * 11 + 60) & 0xFF
            buf[i + 2] = (x * 3 + y * 13 + 80) & 0xFF
    return bytes(buf)


def _make_clipped_png(w: int, h: int) -> bytes:
    buf = bytearray(w * h * 3)
    for y in range(h // 2):
        for x in range(w // 2):
            i = (y * w + x) * 3
            buf[i] = 200
            buf[i + 1] = 150
            buf[i + 2] = 90
    return ic.encode_png_rgb(w, h, bytes(buf))


def _make_fake_tce_save(path: pathlib.Path, unk8: int) -> None:
    hdr = bytearray(32)
    struct.pack_into("<I", hdr, 0, 57)
    struct.pack_into("<I", hdr, 4, len(hdr))
    struct.pack_into("<I", hdr, 8, unk8)
    hdr[12:16] = b"SAVE"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(hdr))


def run_suite(phase: str = "C") -> Dict[str, Any]:
    phase_norm = phase.strip().upper()
    if phase_norm not in ("B", "C"):
        raise ValueError(f"Unsupported phase {phase!r}; expected 'B' or 'C'")
    faults: List[Dict[str, Any]] = []
    positives: List[Dict[str, Any]] = []

    def rec_fault(cid: str, family: str, caught: bool, detail: str) -> None:
        faults.append({"id": cid, "family": family, "caught": bool(caught), "detail": detail})

    def rec_pos(cid: str, family: str, passed: bool, detail: str) -> None:
        positives.append({"id": cid, "family": family, "pass": bool(passed), "detail": detail})

    # === 1. L0 Positive + 8 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_l0_pos_") as td:
        root = pathlib.Path(td)
        _init_clean_l0_sandbox(root)
        rc, data = _run_l0(root)
        rec_pos("L0_POS_CLEAN", "L0", rc == 0 and bool(data and data.get("pass")), f"rc={rc}")

    l0_cases = [
        ("L0_F1_SECRET_LITERAL", lambda r: (r / "leak.txt").write_text("k=" + "gta4recomp" + "_rp6_release\n", encoding="utf-8")),
        ("L0_F2_TRACKED_JKS", lambda r: (r / "bad.jks").write_bytes(b"fake-jks")),
        ("L0_F3_BASH4_SYNTAX", lambda r: (r / "tools" / "qa" / "bad.sh").write_text("echo ${x" + ",,}\n", encoding="utf-8")),
        ("L0_F4_DARWIN_LINUXISM", lambda r: (r / "tools" / "qa" / "bad.sh").write_text("readlink" + " -f foo\n", encoding="utf-8")),
        ("L0_F5_HARDCODED_PASS", lambda r: (r / "tools" / "qa" / "bad_runner.py").write_text('r = {"overall' + '_passed": True}\n', encoding="utf-8")),
        ("L0_F6_SCHEMA_2_0_0", lambda r: (r / "docs" / "y700_gates_v2.json").write_text(json.dumps({"schema_version": "2.0.0", "environments": {}}), encoding="utf-8")),
        ("L0_F7_MISSING_NOTICES", lambda r: (r / "THIRD_PARTY_NOTICES.md").unlink()),
        ("L0_F8_FFMPEG_GPL_FLAG", lambda r: (r / "tools" / "android" / "build_ffmpeg.sh").write_text("FLAGS=(--enable-" + "gpl)\n", encoding="utf-8")),
    ]
    for cid, mutate in l0_cases:
        with tempfile.TemporaryDirectory(prefix=f"fi_{cid}_") as td:
            root = pathlib.Path(td)
            _init_clean_l0_sandbox(root)
            mutate(root)
            rc, data = _run_l0(root)
            rec_fault(cid, "L0", rc != 0 and data is not None and data.get("pass") is False, f"rc={rc}")

    # === 2. L1 Positive + 4 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_l1_") as td:
        d = pathlib.Path(td)
        ok_log = d / "smoke_86.log"
        bad_85_log = d / "smoke_85.log"
        ok_elf = d / "elf_ok.json"
        bad_elf = d / "elf_sve.json"
        _make_smoke_log(ok_log, 86, 86)
        _make_smoke_log(bad_85_log, 85, 85)
        _make_elf_json(ok_elf, sve=0)
        _make_elf_json(bad_elf, sve=1)

        def _run_l1(log_p: pathlib.Path, rc_val: int, elf_p: pathlib.Path, tag: str) -> tuple[int, Optional[Dict[str, Any]]]:
            out = d / f"{tag}.json"
            proc = subprocess.run(
                [
                    sys.executable, str(MAC_GATES_SCRIPT),
                    "--levels", "L1", "--phase", "A",
                    "--gates", str(REAL_GATES),
                    "--smoke-log", str(log_p),
                    "--smoke-rc", str(rc_val),
                    "--elf-json", str(elf_p),
                    "--json", str(out),
                ],
                capture_output=True,
                text=True,
            )
            data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
            return proc.returncode, data

        rc, data = _run_l1(ok_log, 0, ok_elf, "pos")
        rec_pos("L1_POS_CLEAN", "L1", rc == 0 and bool(data and data["l1"]["status"] == "PASS"), f"rc={rc}")

        rc, data = _run_l1(bad_85_log, 0, ok_elf, "f1")
        rec_fault("L1_F1_ALL_85_RC0", "L1", rc != 0 and bool(data and data["l1"]["smoke_status"] == "FAIL"), f"rc={rc}")

        rc, data = _run_l1(ok_log, 1, ok_elf, "f2")
        rec_fault("L1_F2_ALL_86_RC1", "L1", rc != 0 and bool(data and data["l1"]["smoke_status"] == "FAIL"), f"rc={rc}")

        rc, data = _run_l1(d / "nonexistent.log", 0, ok_elf, "f3")
        rec_fault("L1_F3_MISSING_SMOKE_LOG", "L1", rc != 0 and bool(data and data["l1"]["smoke_status"] == "FAIL"), f"rc={rc}")

        rc, data = _run_l1(ok_log, 0, bad_elf, "f4")
        rec_fault("L1_F4_SVE_NONZERO", "L1", rc != 0 and bool(data and data["l1"]["elf_status"] == "FAIL"), f"rc={rc}")

    # === 3. L2 Shard Runner Positive + 7 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_l2_") as td:
        d = pathlib.Path(td)
        w, h = 160, 100
        tex = _make_textured_rgb(w, h)
        inv = bytes(255 - b for b in tex)
        ok_png = d / "ok.png"
        golden_png = d / "golden.png"
        clip_png = d / "clip.png"
        distort_png = d / "distort.png"
        ok_png.write_bytes(ic.encode_png_rgb(w, h, tex))
        golden_png.write_bytes(ic.encode_png_rgb(w, h, tex))
        clip_png.write_bytes(_make_clipped_png(w, h))
        distort_png.write_bytes(ic.encode_png_rgb(w, h, inv))

        clean_log = d / "clean.log"
        clean_log.write_text("[INFO] S00 clean frame\n", encoding="utf-8")
        cimg_log = d / "cimg.log"
        cimg_log.write_text("[ERR] CreateImage(tex) failed rc=-2\n", encoding="utf-8")
        segv_log = d / "segv.log"
        segv_log.write_text("Fatal signal 11 (SIGSEGV)\n", encoding="utf-8")
        watts_log = d / "watts.log"
        watts_log.write_text("[TELEM] " + "est" + "_watts=4.2\n", encoding="utf-8")

        def _run_l2(tag: str, extra: List[str]) -> tuple[int, Optional[Dict[str, Any]]]:
            out = d / f"{tag}.json"
            proc = subprocess.run(
                [sys.executable, str(SHARD_SCRIPT), "--shard", "S00", "--evaluate-only", "--gates", str(REAL_GATES), "--out", str(out), *extra],
                capture_output=True,
                text=True,
            )
            data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
            return proc.returncode, data

        rc, data = _run_l2("pos", ["--log", str(clean_log), "--png", str(ok_png), "--golden", str(golden_png)])
        rec_pos("L2_POS_CLEAN", "L2", rc == 0 and bool(data and data["status"] == "PASS"), f"rc={rc}")

        l2_faults = [
            ("L2_F1_CREATE_IMAGE_FAIL", ["--log", str(cimg_log), "--png", str(ok_png)]),
            ("L2_F2_SIGSEGV", ["--log", str(segv_log), "--png", str(ok_png)]),
            ("L2_F3_SUBRECT_CLIP", ["--log", str(clean_log), "--png", str(clip_png)]),
            ("L2_F4_LOW_SSIM", ["--log", str(clean_log), "--png", str(distort_png), "--golden", str(golden_png)]),
            ("L2_F5_EST_WATTS", ["--log", str(watts_log), "--png", str(ok_png)]),
            ("L2_F6_TIMED_OUT", ["--log", str(clean_log), "--png", str(ok_png), "--timed-out"]),
            ("L2_F7_NONZERO_RC", ["--log", str(clean_log), "--png", str(ok_png), "--rc", "1"]),
        ]
        for cid, extra in l2_faults:
            rc, data = _run_l2(cid, extra)
            rec_fault(cid, "L2", rc != 0 and bool(data and data["status"] == "FAIL"), f"rc={rc}")

    # === 4. Trilogy Positive + 2 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_tri_") as td:
        d = pathlib.Path(td)
        gdir = d / "game"
        (gdir / "TLAD" / "common" / "text").mkdir(parents=True)
        (gdir / "TLAD" / "pc" / "data").mkdir(parents=True)
        (gdir / "TLAD" / "common" / "text" / "american.gxt").write_bytes(b"gxt")
        (gdir / "TLAD" / "pc" / "data" / "timecyc.dat").write_bytes(b"tc")

        ok_saves = d / "saves_ok"
        bad_saves = d / "saves_bad"
        _make_fake_tce_save(ok_saves / "SGTA411", 0x996F)   # TLAD matches R2
        _make_fake_tce_save(bad_saves / "SGTA411", 0xFE1F)  # IV mismatches R2

        def _run_tri(tag: str, saves_p: pathlib.Path) -> tuple[int, Optional[Dict[str, Any]]]:
            out = d / f"{tag}.json"
            proc = subprocess.run(
                [sys.executable, str(TRILOGY_SCRIPT), "--target", "dry-run", "--routes", "R2", "--game-dir", str(gdir), "--saves-dir", str(saves_p), "--out", str(out)],
                capture_output=True,
                text=True,
            )
            data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
            return proc.returncode, data

        rc, data = _run_tri("pos", ok_saves)
        rec_pos("TRILOGY_POS_CLEAN", "TRILOGY", rc == 0 and bool(data and data["all_routes_passed"]), f"rc={rc}")

        rc, data = _run_tri("f1", bad_saves)
        rec_fault("TRILOGY_F1_EP_MISMATCH", "TRILOGY", rc != 0 and bool(data and not data["all_routes_passed"]), f"rc={rc}")

        rc, data = _run_tri("f2", d / "missing_saves_dir")
        rec_fault("TRILOGY_F2_MISSING_SAVES", "TRILOGY", rc != 0 and bool(data and not data["all_routes_passed"]), f"rc={rc}")

    # === 5. Vault Positive + 3 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_vault_") as td:
        d = pathlib.Path(td)
        vault = d / "vault"
        vault.mkdir()
        save_f = vault / "SGTA400"
        save_f.write_bytes(b"original-save")
        manifest = uvm.build_manifest(vault, profile="player", cert_sha256="a" * 64)
        mf_path = vault / "VAULT_MANIFEST.json"
        mf_path.write_text(json.dumps(manifest), encoding="utf-8")

        def _run_vault() -> int:
            proc = subprocess.run(
                [sys.executable, str(VAULT_SCRIPT), "verify", "--dir", str(vault), "--manifest", str(mf_path)],
                capture_output=True,
                text=True,
            )
            return proc.returncode

        rc = _run_vault()
        rec_pos("VAULT_POS_CLEAN", "VAULT", rc == 0, f"rc={rc}")

        save_f.write_bytes(b"tampered-save")
        rc = _run_vault()
        rec_fault("VAULT_F1_HASH_MISMATCH", "VAULT", rc != 0, f"rc={rc}")

        save_f.unlink()
        rc = _run_vault()
        rec_fault("VAULT_F2_MISSING_FILE", "VAULT", rc != 0, f"rc={rc}")

        proc_rot = subprocess.run(
            ["bash", str(MIGRATE_SCRIPT), "--rotate-signing", "--dry-run", "--profile", "player"],
            capture_output=True,
            text=True,
        )
        rec_fault("VAULT_F3_ROTATE_DRYRUN_NO_EVIDENCE", "VAULT", proc_rot.returncode != 0, f"rc={proc_rot.returncode}")

    # === 6. L1-Mac Phase B Positive + 9 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_l1b_") as td:
        d = pathlib.Path(td)

        def _write_json(name: str, obj: Dict[str, Any]) -> pathlib.Path:
            p = d / name
            p.write_text(json.dumps(obj), encoding="utf-8")
            return p

        smoke_ok = d / "smoke_86.log"
        _make_smoke_log(smoke_ok, 86, 86)

        base_elf: Dict[str, Any] = {
            "sve": 0,
            "mops": 0,
            "cssc": 0,
            "bionic_collisions": 0,
            "unresolved_weak_L_syms": 0,
            "aot_orig_count": 120,
            "crt_runtime_overrides": 5,
            "rage_fixes_hooks": 18,
            "build_id_present": True,
            "build_id_match": True,
            "pass": True,
        }
        base_tso: Dict[str, Any] = {
            "pass": True,
            "mac_litmus_pass": True,
            "spin_hoist_pass": True,
            "strict_tso_sb_iriw_pass": True,
        }
        base_fpcr: Dict[str, Any] = {
            "pass": True,
            "fpcr_host_leak_count": 0,
            "fpcr_nested_hle_pass": True,
            "wri_rounding_pass": True,
            "seh_unwind_pass": True,
            "xmm_context_roundtrip_pass": True,
            "safeseh_invalid_rejected": True,
        }
        base_neon: Dict[str, Any] = {"pass": True, "rc": 0}
        base_metal: Dict[str, Any] = {"pass": True, "rc": 0}
        base_bolt: Dict[str, Any] = {"pass": True, "ndk_llvm_bolt_present": True}
        base_apk: Dict[str, Any] = {
            "pass": True,
            "apk_packaging_ready": True,
            "signature_verified": True,
            "version_code": 3,
        }

        def _run_l1b(
            tag: str,
            elf_obj: Optional[Dict[str, Any]] = None,
            tso_obj: Optional[Dict[str, Any]] = None,
            fpcr_obj: Optional[Dict[str, Any]] = None,
            neon_obj: Optional[Dict[str, Any]] = None,
            metal_obj: Optional[Dict[str, Any]] = None,
            bolt_obj: Optional[Dict[str, Any]] = None,
            apk_obj: Optional[Dict[str, Any]] = None,
        ) -> tuple[int, Optional[Dict[str, Any]]]:
            out = d / f"{tag}.json"
            proc = subprocess.run(
                [
                    sys.executable, str(MAC_GATES_SCRIPT),
                    "--levels", "L1", "--phase", "B",
                    "--gates", str(REAL_GATES),
                    "--smoke-log", str(smoke_ok), "--smoke-rc", "0",
                    "--elf-json", str(_write_json(f"{tag}_elf.json", elf_obj or base_elf)),
                    "--tso-json", str(_write_json(f"{tag}_tso.json", tso_obj or base_tso)),
                    "--fpcr-json", str(_write_json(f"{tag}_fpcr.json", fpcr_obj or base_fpcr)),
                    "--neon-json", str(_write_json(f"{tag}_neon.json", neon_obj or base_neon)),
                    "--metal-boot-json", str(_write_json(f"{tag}_metal.json", metal_obj or base_metal)),
                    "--bolt-json", str(_write_json(f"{tag}_bolt.json", bolt_obj or base_bolt)),
                    "--apk-json", str(_write_json(f"{tag}_apk.json", apk_obj or base_apk)),
                    "--json", str(out),
                ],
                capture_output=True,
                text=True,
            )
            data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
            return proc.returncode, data

        rc, data = _run_l1b("pos")
        rec_pos(
            "L1B_POS_CLEAN",
            "L1_B",
            rc == 0 and bool(data and data["l1"]["status"] == "PASS" and data["l1"]["pending_b_count"] == 0),
            f"rc={rc}",
        )

        l1b_faults = [
            ("L1B_F1_UNRESOLVED_WEAK_L_SYMS", {"elf_obj": {**base_elf, "unresolved_weak_L_syms": 2}}),
            ("L1B_F2_AOT_ORIG_NOT_120", {"elf_obj": {**base_elf, "aot_orig_count": 119}}),
            ("L1B_F3_BUILD_ID_MISMATCH", {"elf_obj": {**base_elf, "build_id_match": False}}),
            ("L1B_F4_TSO_LITMUS_FAIL", {"tso_obj": {**base_tso, "strict_tso_sb_iriw_pass": False}}),
            ("L1B_F5_FPCR_HOST_LEAK", {"fpcr_obj": {**base_fpcr, "fpcr_host_leak_count": 1}}),
            ("L1B_F6_NEON_OVERRIDE_FAIL", {"neon_obj": {**base_neon, "pass": False}}),
            ("L1B_F7_METAL_BOOT_FAIL", {"metal_obj": {**base_metal, "pass": False}}),
            ("L1B_F8_BOLT_MISSING", {"bolt_obj": {**base_bolt, "ndk_llvm_bolt_present": False}}),
            ("L1B_F9_APK_VERSION_CODE_2", {"apk_obj": {**base_apk, "version_code": 2}}),
        ]
        for cid, kwargs in l1b_faults:
            rc, data = _run_l1b(cid, **kwargs)
            rec_fault(cid, "L1_B", rc != 0 and bool(data and data["l1"]["status"] == "FAIL"), f"rc={rc}")

    # === 7. Flight Recorder Schema Positive + 3 Faults ===
    with tempfile.TemporaryDirectory(prefix="fi_fr_") as td:
        d = pathlib.Path(td)
        base_hang: Dict[str, Any] = {
            "watchdog_kind": "present_stall",
            "stalled_duration_ms": 2050,
            "present_frame": 42,
            "build_id": "a493fcf4e4f53c10f2d88b2097dd395aa20187f8",
            "lib_base_hex": "0x7000000000",
            "guest_eip_va": "0x01290780",
            "sample_wait_us": 420,
            "threads_arm64_pc_lr_x28": [
                {
                    "name": "GTA4_Main",
                    "ktid": 1234,
                    "is_lifted": True,
                    "pc": "0x7000100000",
                    "lr": "0x7000100040",
                    "x28": "0x7100000000",
                    "pc_rel": "0x100000",
                    "lr_rel": "0x100040",
                    "guest_eip_va": "0x01290780",
                    "sampled_ok": True,
                }
            ],
            "last_d3d9_vk_breadcrumbs": [
                {"tag": "vk_draw_indexed", "arg0": 1, "arg1": 2}
            ],
        }
        base_jank: Dict[str, Any] = {
            "frame_ms": 44.5,
            "present_frame": 17,
            "timestamp_ms": 1735300000000,
            "pso_compile_ms": 12.0,
            "stream_io_decompress_ms": 8.0,
            "cpu_logic_ms": 16.5,
            "gpu_present_ms": 8.0,
            "therm_stage": 0,
        }

        def _run_fr(tag: str, hang_obj: Dict[str, Any], jank_obj: Dict[str, Any]) -> tuple[int, Optional[Dict[str, Any]]]:
            hp = d / f"{tag}_hang.json"
            jp = d / f"{tag}_jank.jsonl"
            out = d / f"{tag}_out.json"
            hp.write_text(json.dumps(hang_obj), encoding="utf-8")
            jp.write_text(json.dumps(jank_obj) + "\n", encoding="utf-8")
            proc = subprocess.run(
                [
                    sys.executable, str(FLIGHT_REC_SCRIPT),
                    "--gates", str(REAL_GATES),
                    "--no-static-scan",
                    "--hang-json", str(hp),
                    "--jank-jsonl", str(jp),
                    "--json", str(out),
                ],
                capture_output=True,
                text=True,
            )
            data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
            return proc.returncode, data

        rc, data = _run_fr("pos", base_hang, base_jank)
        rec_pos("FR_POS_CLEAN", "FR", rc == 0 and bool(data and data.get("pass") is True), f"rc={rc}")

        hang_no_bid = dict(base_hang)
        del hang_no_bid["build_id"]
        rc, data = _run_fr("f1", hang_no_bid, base_jank)
        rec_fault("FR_F1_HANG_MISSING_BUILD_ID", "FR", rc != 0 and bool(data and data.get("pass") is False), f"rc={rc}")

        hang_short_stall = {**base_hang, "stalled_duration_ms": 1500}
        rc, data = _run_fr("f2", hang_short_stall, base_jank)
        rec_fault("FR_F2_HANG_STALL_BELOW_2000MS", "FR", rc != 0 and bool(data and data.get("pass") is False), f"rc={rc}")

        jank_missing_bucket = dict(base_jank)
        del jank_missing_bucket["pso_compile_ms"]
        rc, data = _run_fr("f3", base_hang, jank_missing_bucket)
        rec_fault("FR_F3_JANK_MISSING_BUCKET", "FR", rc != 0 and bool(data and data.get("pass") is False), f"rc={rc}")

    if phase_norm == "C":
        gates_doc = json.loads(REAL_GATES.read_text(encoding="utf-8"))
        s00_spec = gates_doc["shards"][0]

        # === 8. L1-Mac Phase C & VVL Shard Parser Positive + 6 Faults ===
        with tempfile.TemporaryDirectory(prefix="fi_l1c_") as td:
            d = pathlib.Path(td)

            def _wj(name: str, obj: Dict[str, Any]) -> pathlib.Path:
                p = d / name
                p.write_text(json.dumps(obj), encoding="utf-8")
                return p

            smoke_ok = d / "smoke_86.log"
            _make_smoke_log(smoke_ok, 86, 86)
            base_elf_c: Dict[str, Any] = {
                "sve": 0,
                "mops": 0,
                "cssc": 0,
                "bionic_collisions": 0,
                "unresolved_weak_L_syms": 0,
                "aot_orig_count": 120,
                "crt_runtime_overrides": 5,
                "rage_fixes_hooks": 18,
                "build_id_present": True,
                "build_id_match": True,
                "pass": True,
            }
            base_tso_c: Dict[str, Any] = {
                "pass": True,
                "mac_litmus_pass": True,
                "spin_hoist_pass": True,
                "strict_tso_sb_iriw_pass": True,
            }
            base_fpcr_c: Dict[str, Any] = {
                "pass": True,
                "fpcr_host_leak_count": 0,
                "fpcr_nested_hle_pass": True,
                "wri_rounding_pass": True,
                "seh_unwind_pass": True,
                "xmm_context_roundtrip_pass": True,
                "safeseh_invalid_rejected": True,
            }
            base_neon_c: Dict[str, Any] = {"pass": True, "rc": 0}
            base_metal_c: Dict[str, Any] = {"pass": True, "rc": 0}
            base_bolt_c: Dict[str, Any] = {"pass": True, "ndk_llvm_bolt_present": True}
            base_apk_c: Dict[str, Any] = {
                "pass": True,
                "apk_packaging_ready": True,
                "signature_verified": True,
                "version_code": 4,
            }

            def _run_l1c(tag: str, apk_obj: Dict[str, Any]) -> tuple[int, Optional[Dict[str, Any]]]:
                out = d / f"{tag}.json"
                proc = subprocess.run(
                    [
                        sys.executable, str(MAC_GATES_SCRIPT),
                        "--levels", "L1", "--phase", "C",
                        "--gates", str(REAL_GATES),
                        "--smoke-log", str(smoke_ok), "--smoke-rc", "0",
                        "--elf-json", str(_wj(f"{tag}_elf.json", base_elf_c)),
                        "--tso-json", str(_wj(f"{tag}_tso.json", base_tso_c)),
                        "--fpcr-json", str(_wj(f"{tag}_fpcr.json", base_fpcr_c)),
                        "--neon-json", str(_wj(f"{tag}_neon.json", base_neon_c)),
                        "--metal-boot-json", str(_wj(f"{tag}_metal.json", base_metal_c)),
                        "--bolt-json", str(_wj(f"{tag}_bolt.json", base_bolt_c)),
                        "--apk-json", str(_wj(f"{tag}_apk.json", apk_obj)),
                        "--json", str(out),
                    ],
                    capture_output=True,
                    text=True,
                )
                data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
                return proc.returncode, data

            def _eval_vvl(tag: str, text: str) -> Dict[str, Any]:
                lp = d / f"{tag}.log"
                lp.write_text(text, encoding="utf-8")
                return sr.evaluate_y700_shard(shard_spec=s00_spec, gates=gates_doc, log_path=lp, vvl_variant=True)

            rc, data = _run_l1c("pos", base_apk_c)
            vvl_pos = _eval_vvl(
                "vvl_pos",
                "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
                "DEBUG_UTILS_CALLBACK_COUNT=2 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=0\n",
            )
            rec_pos(
                "L1C_POS_CLEAN",
                "L1_C",
                rc == 0
                and bool(data and data["l1"]["status"] == "PASS")
                and vvl_pos["status"] == "PASS"
                and vvl_pos["vvl_status"] == "PASS",
                f"rc={rc} vvl={vvl_pos['vvl_status']}",
            )

            rc, data = _run_l1c("f1_vc3", {**base_apk_c, "version_code": 3})
            rec_fault(
                "L1C_F1_APK_VERSION_CODE_3",
                "L1_C",
                rc != 0 and bool(data and data["l1"]["status"] == "FAIL"),
                f"rc={rc}",
            )

            vvl_fault_logs = [
                (
                    "L1C_F2_VVL_MISSING_SYNC_FIELD",
                    "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
                    "DEBUG_UTILS_CALLBACK_COUNT=2 VVL_ERRORS=0 VVL_UNKNOWN_STRUCTS=0\n",
                ),
                (
                    "L1C_F3_VVL_SYNC_ACTIVE_ZERO",
                    "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=0 "
                    "DEBUG_UTILS_CALLBACK_COUNT=2 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=0\n",
                ),
                (
                    "L1C_F4_VVL_ZERO_CALLBACKS",
                    "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
                    "DEBUG_UTILS_CALLBACK_COUNT=0 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=0\n",
                ),
                (
                    "L1C_F5_VVL_ERROR_NONZERO",
                    "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
                    "DEBUG_UTILS_CALLBACK_COUNT=3 VVL_ERRORS=1 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=0\n",
                ),
                (
                    "L1C_F6_VVL_UNKNOWN_STRUCT_NONZERO",
                    "[VK_VVL_AUDIT] phase=shutdown VVL_LAYER_ACTIVE=1 VVL_SYNC_ACTIVE=1 "
                    "DEBUG_UTILS_CALLBACK_COUNT=3 VVL_ERRORS=0 VVL_SYNC_HAZARDS=0 VVL_UNKNOWN_STRUCTS=1\n",
                ),
            ]
            for cid, log_txt in vvl_fault_logs:
                vr = _eval_vvl(cid, log_txt)
                rec_fault(cid, "L1_C", vr["status"] == "FAIL" and vr["vvl_status"] == "FAIL", f"vvl={vr['vvl_status']}")

        # === 9. Phase C Domain Auditors & Plan Verifier Positive + 8 Faults ===
        with tempfile.TemporaryDirectory(prefix="fi_pc_") as td:
            d = pathlib.Path(td)
            hdr_src = (REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_backend.h").read_text(encoding="utf-8")
            core_src = (REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_core.cpp").read_text(encoding="utf-8")
            ops_src = (REPO_ROOT / "runtime" / "d3d9_bridge" / "vulkan_adreno_ops.cpp").read_text(encoding="utf-8")
            shim_src = (REPO_ROOT / "runtime" / "d3d9_bridge" / "d3d9_shim.c").read_text(encoding="utf-8")

            tp_ok, _ = atf.audit_tile_properties_dep(hdr_src, core_src)
            fdm_ok, _ = atf.audit_fdm_pool(ops_src)
            bit3_ok, _ = atf.audit_fdm_pso_bit3(ops_src, core_src)
            mv_saved, mv_bounds, _, _ = agc.audit_mv_budget_and_bounds(ops_src)
            sb_spsc_ok, _ = agc.audit_spsc_stateblock_code(ops_src, core_src)
            sh_res = ass.audit_shadow_sources(REPO_ROOT)
            shim_ok, _ = aff.audit_d3d9_shim_stateblock(shim_src)
            real_pc_rc, real_pc_rep = vpc.run_audit(
                plan_path=REAL_PHASE_C_PLAN,
                gates_path=REAL_GATES,
                evidence_dir=REPO_ROOT / "docs" / "phases" / "evidence" / "phaseC",
                repo_root=REPO_ROOT,
                scope="ALL",
                strict=False,
                phase="C",
            )
            rec_pos(
                "PC_POS_CLEAN",
                "PHASE_C",
                tp_ok
                and fdm_ok
                and bit3_ok
                and mv_saved >= 19922944
                and mv_bounds
                and sb_spsc_ok
                and sh_res.get("ok") is True
                and shim_ok
                and real_pc_rc == 0
                and bool(real_pc_rep.get("registry_bijection_ok")),
                f"tp={tp_ok} fdm={fdm_ok} bit3={bit3_ok} mv_saved={mv_saved} sh={sh_res.get('ok')} shim={shim_ok}",
            )

            # PC_F1: Phase C registry bijection mismatch
            ev_dir = d / "ev"
            ev_dir.mkdir()
            g_tmp = d / "gates.json"
            g_tmp.write_text(REAL_GATES.read_text(encoding="utf-8"), encoding="utf-8")
            bad_bij = d / "PHASEC_BIJ.md"
            bad_bij.write_text(
                "- [ ] `MC.0.1` [MAC-HOST] item\n\n"
                "```json phaseC-registry\n"
                + json.dumps(
                    {
                        "MC.0.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                        "MC.9.9": {"tag": "EXIT-GATE", "required_files": [], "json_assertions": []},
                    }
                )
                + "\n```\n",
                encoding="utf-8",
            )
            rc_bij, rep_bij = vpc.run_audit(
                plan_path=bad_bij, gates_path=g_tmp, evidence_dir=ev_dir, repo_root=d, phase="C"
            )
            rec_fault("PC_F1_PLAN_BIJECTION_MISMATCH", "PHASE_C", rc_bij == 1 and not rep_bij["registry_bijection_ok"], f"rc={rc_bij}")

            # PC_F2: MC.6.2 sha256sums.txt tampering
            proof = ev_dir / "c01.json"
            proof.write_text('{"total_checkboxes": 15}\n', encoding="utf-8")
            good_hash = vpc.hashlib.sha256(proof.read_bytes()).hexdigest()
            (ev_dir / "sha256sums.txt").write_text(f"{good_hash}  ev/c01.json\n", encoding="utf-8")
            proof.write_text('{"total_checkboxes": 14}\n', encoding="utf-8")
            plan_sha = d / "PHASEC_SHA.md"
            plan_sha.write_text(
                "- [x] `MC.6.2` [EXIT-GATE] sums\n\n"
                "```json phaseC-registry\n"
                + json.dumps({"MC.6.2": {"tag": "EXIT-GATE", "required_files": ["ev/sha256sums.txt"], "json_assertions": []}})
                + "\n```\n",
                encoding="utf-8",
            )
            rc_sha, rep_sha = vpc.run_audit(
                plan_path=plan_sha, gates_path=g_tmp, evidence_dir=ev_dir, repo_root=d, scope="ALL", strict=True, phase="C"
            )
            rec_fault("PC_F2_MC62_SHA256_TAMPER", "PHASE_C", rc_sha == 1 and len(rep_sha["sha256_mismatches"]) == 1, f"rc={rc_sha}")

            # PC_F3: Missing VK_QCOM_tile_properties dependency
            mut_core_tp = core_src.replace(
                "avail_ts = avail_tp &&",
                "avail_ts = true &&",
                1,
            )
            tp_mut_ok, _ = atf.audit_tile_properties_dep(hdr_src, mut_core_tp)
            rec_fault("PC_F3_TBDR_MISSING_TILE_PROPERTIES", "PHASE_C", (mut_core_tp != core_src) and (not tp_mut_ok), f"mut_ok={tp_mut_ok}")

            # PC_F4: Broken FDM PSO bit3 invariant
            mut_ops_bit3 = ops_src.replace("(g_rp_has_fdm ? 8u : 0u)", "8u", 1)
            bit3_mut_ok, _ = atf.audit_fdm_pso_bit3(mut_ops_bit3, core_src)
            rec_fault("PC_F4_FDM_PSO_BIT3_MISMATCH", "PHASE_C", (mut_ops_bit3 != ops_src) and (not bit3_mut_ok), f"mut_ok={bit3_mut_ok}")

            # PC_F5: SGSRv2 MV budget regression (drop max(tier_cap_w, b3_src_w))
            mut_ops_mv = ops_src.replace(
                "const uint32_t mv_w = std::max(tier_cap_w, b3_src_w);",
                "const uint32_t mv_w = g_alloc_w;",
                1,
            )
            mv_mut_saved, mv_mut_bounds, _, _ = agc.audit_mv_budget_and_bounds(mut_ops_mv)
            rec_fault(
                "PC_F5_G4VK_MV_BUDGET_REGRESSION",
                "PHASE_C",
                (mut_ops_mv != ops_src) and (mv_mut_saved < 19922944 or not mv_mut_bounds),
                f"saved={mv_mut_saved} bounds={mv_mut_bounds}",
            )

            # PC_F6: Raw StateBlock pointer pushed over SPSC
            mut_ops_sb = ops_src.replace(
                "spsc_push_pod(VKS_APPLY_SB, 0u, &clone, sizeof(clone));",
                "spsc_push_pod(VKS_APPLY_SB, 0u, &sb->snap, sizeof(sb->snap));",
                1,
            )
            sb_mut_ok, _ = agc.audit_spsc_stateblock_code(mut_ops_sb, core_src)
            rec_fault("PC_F6_G4VK_RAW_SPSC_SB_PTR", "PHASE_C", (mut_ops_sb != ops_src) and (not sb_mut_ok), f"mut_ok={sb_mut_ok}")

            # PC_F7: Shadow quality monotonicity broken in temporary repo copy
            mut_repo = d / "mut_shadow_repo"
            for rel_copy in (
                "runtime/rage_fixes/rage_fixes.h",
                "runtime/rage_fixes/rage_fixes.cpp",
                "android/app/src/main/cpp/jni_bridge.cpp",
                "runtime/native_overrides/rage_hotspots_neon.cpp",
                "runtime/d3d9_bridge/vulkan_shader_spv.h",
                "runtime/d3d9_bridge/vulkan_shader_spv.cpp",
                "README.md",
            ):
                dst_f = mut_repo / rel_copy
                dst_f.parent.mkdir(parents=True, exist_ok=True)
                dst_f.write_text((REPO_ROOT / rel_copy).read_text(encoding="utf-8"), encoding="utf-8")
            rf_cpp = mut_repo / "runtime/rage_fixes/rage_fixes.cpp"
            rf_txt = rf_cpp.read_text(encoding="utf-8")
            rf_mut = rf_txt.replace("gta4_resolve_shadow_quality(", "0 /* dropped */ + (", 1)
            rf_cpp.write_text(rf_mut, encoding="utf-8")
            sh_mut_res = ass.audit_shadow_sources(mut_repo)
            rec_fault(
                "PC_F7_SHADOW_BROKEN_MONOTONICITY",
                "PHASE_C",
                (rf_mut != rf_txt) and (sh_mut_res.get("ok") is False),
                f"ok={sh_mut_res.get('ok')}",
            )

            # PC_F8: d3d9_shim.c StateBlock STREAM_FREQ capture regression
            mut_shim = shim_src.replace("case GTA4_SB_OP_STREAM_FREQ:", "case 0xDEADBEEFu:")
            shim_mut_ok, _ = aff.audit_d3d9_shim_stateblock(mut_shim)
            rec_fault(
                "PC_F8_FUSIONFIX_D3D9_SB_REGRESSION",
                "PHASE_C",
                (mut_shim != shim_src) and (not shim_mut_ok),
                f"mut_ok={shim_mut_ok}",
            )

    min_faults = 42 if phase_norm == "C" else 34
    min_pos = 8 if phase_norm == "C" else 7
    caught = sum(1 for f in faults if f["caught"])
    pos_passed = sum(1 for p in positives if p["pass"])
    all_caught = (caught == len(faults)) and (len(faults) >= min_faults)
    all_pos = (pos_passed == len(positives)) and (len(positives) >= min_pos)

    return {
        "schema_version": "2.1.0",
        "phase": phase_norm,
        "total": len(faults),
        "caught": caught,
        "min_faults_required": min_faults,
        "all_caught": all_caught,
        "positive_controls_total": len(positives),
        "positive_controls_passed": pos_passed,
        "min_positive_controls_required": min_pos,
        "all_positive_controls_passed": all_pos,
        "pass": all_caught and all_pos,
        "faults": faults,
        "positive_controls": positives,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Run phase-aware fault-injection gate suite (B:>=34/7, C:>=42/8)")
    parser.add_argument("--phase", default="C", choices=("B", "C"))
    parser.add_argument("--json", dest="json_out", type=pathlib.Path)
    args = parser.parse_args(argv)

    report = run_suite(phase=args.phase)
    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(rendered + "\n", encoding="utf-8")

    print(
        f"[FAULT-INJECTION] caught={report['caught']}/{report['total']} (all_caught={report['all_caught']}) "
        f"pos={report['positive_controls_passed']}/{report['positive_controls_total']} "
        f"(all_pos={report['all_positive_controls_passed']})"
    )
    if not report["pass"]:
        print(rendered, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
