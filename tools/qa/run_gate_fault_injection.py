#!/usr/bin/env python3
"""
tools/qa/run_gate_fault_injection.py

Bidirectional zero-fake-PASS gate verification harness:
  - >=60 real sandboxed fault-injection cases (L0:8, L1:4, L1_B:9, FR:3, L2:7,
    Trilogy:2, Vault:3, L1_C:6, PHASE_C:8, L1_D:4, PHASE_D:10)
  - >=10 clean positive-control cases (1 per gate family)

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

import audit_audio_haptics as aah  # noqa: E402
import audit_fusionfix_parity as aff  # noqa: E402
import audit_g4vk_cache as agc  # noqa: E402
import audit_ops_resilience as aor  # noqa: E402
import audit_shadow_striping as ass  # noqa: E402
import audit_surface_power as asp  # noqa: E402
import audit_tbdr_fdm_contract as atf  # noqa: E402
import audit_touch_debrand as atd  # noqa: E402
import audit_ui_wiring as auw  # noqa: E402
import img_compare as ic  # noqa: E402
import mac_y700_shard_runner as sr  # noqa: E402
import ui_ergonomics_audit as uea  # noqa: E402
import userdata_vault_manifest as uvm  # noqa: E402
import verify_phase_completion as vpc  # noqa: E402

REAL_GATES = REPO_ROOT / "docs" / "y700_gates_v2.json"
REAL_PHASE_C_PLAN = REPO_ROOT / "docs" / "phases" / "PHASEC_实施方案与里程碑清单.md"
REAL_PHASE_D_PLAN = REPO_ROOT / "docs" / "phases" / "PHASED_实施方案与里程碑清单.md"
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


def run_suite(phase: str = "D") -> Dict[str, Any]:
    phase_norm = phase.strip().upper()
    if phase_norm not in ("B", "C", "D"):
        raise ValueError(f"Unsupported phase {phase!r}; expected 'B', 'C', or 'D'")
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

    if phase_norm in ("C", "D"):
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

    if phase_norm == "D":
        # === 10. L1-Mac Phase D & Plan Verifier Positive + 4 Faults ===
        with tempfile.TemporaryDirectory(prefix="fi_l1d_") as td:
            d = pathlib.Path(td)

            def _wjd(name: str, obj: Dict[str, Any]) -> pathlib.Path:
                p = d / name
                p.write_text(json.dumps(obj), encoding="utf-8")
                return p

            smoke_ok_d = d / "smoke_86.log"
            _make_smoke_log(smoke_ok_d, 86, 86)
            base_elf_d: Dict[str, Any] = {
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
            base_tso_d: Dict[str, Any] = {
                "pass": True,
                "mac_litmus_pass": True,
                "spin_hoist_pass": True,
                "strict_tso_sb_iriw_pass": True,
            }
            base_fpcr_d: Dict[str, Any] = {
                "pass": True,
                "fpcr_host_leak_count": 0,
                "fpcr_nested_hle_pass": True,
                "wri_rounding_pass": True,
                "seh_unwind_pass": True,
                "xmm_context_roundtrip_pass": True,
                "safeseh_invalid_rejected": True,
            }
            base_neon_d: Dict[str, Any] = {"pass": True, "rc": 0}
            base_metal_d: Dict[str, Any] = {"pass": True, "rc": 0}
            base_bolt_d: Dict[str, Any] = {"pass": True, "ndk_llvm_bolt_present": True}
            base_apk_d: Dict[str, Any] = {
                "pass": True,
                "apk_packaging_ready": True,
                "signature_verified": True,
                "version_code": 5,
            }

            def _run_l1d(tag: str, apk_obj: Dict[str, Any]) -> tuple[int, Optional[Dict[str, Any]]]:
                out = d / f"{tag}.json"
                proc = subprocess.run(
                    [
                        sys.executable, str(MAC_GATES_SCRIPT),
                        "--levels", "L1", "--phase", "D",
                        "--gates", str(REAL_GATES),
                        "--smoke-log", str(smoke_ok_d), "--smoke-rc", "0",
                        "--elf-json", str(_wjd(f"{tag}_elf.json", base_elf_d)),
                        "--tso-json", str(_wjd(f"{tag}_tso.json", base_tso_d)),
                        "--fpcr-json", str(_wjd(f"{tag}_fpcr.json", base_fpcr_d)),
                        "--neon-json", str(_wjd(f"{tag}_neon.json", base_neon_d)),
                        "--metal-boot-json", str(_wjd(f"{tag}_metal.json", base_metal_d)),
                        "--bolt-json", str(_wjd(f"{tag}_bolt.json", base_bolt_d)),
                        "--apk-json", str(_wjd(f"{tag}_apk.json", apk_obj)),
                        "--json", str(out),
                    ],
                    capture_output=True,
                    text=True,
                )
                data = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else None
                return proc.returncode, data

            rc_l1d, data_l1d = _run_l1d("pos", base_apk_d)
            real_pd_rc, real_pd_rep = vpc.run_audit(
                plan_path=REAL_PHASE_D_PLAN,
                gates_path=REAL_GATES,
                evidence_dir=REPO_ROOT / "docs" / "phases" / "evidence" / "phaseD",
                repo_root=REPO_ROOT,
                scope="ALL",
                strict=False,
                phase="D",
            )
            rec_pos(
                "L1D_POS_CLEAN",
                "L1_D",
                rc_l1d == 0
                and bool(data_l1d and data_l1d["l1"]["status"] == "PASS")
                and real_pd_rc == 0
                and real_pd_rep.get("total_checkboxes") == 15
                and bool(real_pd_rep.get("registry_bijection_ok")),
                f"rc={rc_l1d} pd_rc={real_pd_rc} total={real_pd_rep.get('total_checkboxes')}",
            )

            # L1D_F1: Phase D requires APK version_code == 5
            rc_vc4, data_vc4 = _run_l1d("f1_vc4", {**base_apk_d, "version_code": 4})
            rec_fault(
                "L1D_F1_APK_VERSION_CODE_4",
                "L1_D",
                rc_vc4 != 0 and bool(data_vc4 and data_vc4["l1"]["status"] == "FAIL"),
                f"rc={rc_vc4}",
            )

            # L1D_F2: Phase D registry bijection mismatch
            ev_dir_d = d / "ev_d"
            ev_dir_d.mkdir()
            g_tmp_d = d / "gates_d.json"
            g_tmp_d.write_text(REAL_GATES.read_text(encoding="utf-8"), encoding="utf-8")
            bad_bij_d = d / "PHASED_BIJ.md"
            bad_bij_d.write_text(
                "- [ ] `MD.0.1` [MAC-HOST] item\n\n"
                "```json phaseD-registry\n"
                + json.dumps(
                    {
                        "MD.0.1": {"tag": "MAC-HOST", "required_files": [], "json_assertions": []},
                        "MD.9.9": {"tag": "EXIT-GATE", "required_files": [], "json_assertions": []},
                    }
                )
                + "\n```\n",
                encoding="utf-8",
            )
            rc_bij_d, rep_bij_d = vpc.run_audit(
                plan_path=bad_bij_d, gates_path=g_tmp_d, evidence_dir=ev_dir_d, repo_root=d, phase="D"
            )
            rec_fault(
                "L1D_F2_PHASE_D_BIJECTION_MISMATCH",
                "L1_D",
                rc_bij_d == 1 and not rep_bij_d["registry_bijection_ok"],
                f"rc={rc_bij_d}",
            )

            # L1D_F3: MD.6.2 sha256sums.txt tampering
            proof_d = ev_dir_d / "d01.json"
            proof_d.write_text('{"total_checkboxes": 15}\n', encoding="utf-8")
            good_hash_d = vpc.hashlib.sha256(proof_d.read_bytes()).hexdigest()
            (ev_dir_d / "sha256sums.txt").write_text(f"{good_hash_d}  ev_d/d01.json\n", encoding="utf-8")
            proof_d.write_text('{"total_checkboxes": 14}\n', encoding="utf-8")
            plan_sha_d = d / "PHASED_SHA.md"
            plan_sha_d.write_text(
                "- [x] `MD.6.2` [EXIT-GATE] sums\n\n"
                "```json phaseD-registry\n"
                + json.dumps({"MD.6.2": {"tag": "EXIT-GATE", "required_files": ["ev_d/sha256sums.txt"], "json_assertions": []}})
                + "\n```\n",
                encoding="utf-8",
            )
            rc_sha_d, rep_sha_d = vpc.run_audit(
                plan_path=plan_sha_d, gates_path=g_tmp_d, evidence_dir=ev_dir_d, repo_root=d, scope="ALL", strict=True, phase="D"
            )
            rec_fault(
                "L1D_F3_PHASE_D_SHA256_TAMPER",
                "L1_D",
                rc_sha_d == 1 and len(rep_sha_d["sha256_mismatches"]) == 1,
                f"rc={rc_sha_d}",
            )

            # L1D_F4: --strict with unchecked MD.6.3 MUST exit 2
            plan_unc_d = d / "PHASED_UNC.md"
            plan_unc_d.write_text(
                "- [ ] `MD.6.3` [EXIT-GATE] strict\n\n"
                "```json phaseD-registry\n"
                + json.dumps({"MD.6.3": {"tag": "EXIT-GATE", "required_files": [], "json_assertions": []}})
                + "\n```\n",
                encoding="utf-8",
            )
            rc_unc_d, rep_unc_d = vpc.run_audit(
                plan_path=plan_unc_d, gates_path=g_tmp_d, evidence_dir=ev_dir_d, repo_root=d, scope="ALL", strict=True, phase="D"
            )
            rec_fault(
                "L1D_F4_PHASE_D_STRICT_UNCHECKED",
                "L1_D",
                rc_unc_d == 2 and bool(rep_unc_d.get("registry_bijection_ok")),
                f"rc={rc_unc_d}",
            )

        # === 11. Phase D Domain Auditors Positive + 10 Faults ===
        with tempfile.TemporaryDirectory(prefix="fi_pd_") as td:
            d = pathlib.Path(td)
            dsound_src = (REPO_ROOT / "runtime" / "audio" / "dsound_openal_shim.c").read_text(encoding="utf-8")
            fr_c_src = (REPO_ROOT / "runtime" / "core" / "flight_recorder.c").read_text(encoding="utf-8")
            k32_src = (REPO_ROOT / "runtime" / "win32" / "kernel32_shim.c").read_text(encoding="utf-8")
            cry_src = (REPO_ROOT / "runtime" / "win32" / "crypt_wintrust_ws2_shim.c").read_text(encoding="utf-8")
            off_src = (REPO_ROOT / "runtime" / "win32" / "offline_trilogy_shim.c").read_text(encoding="utf-8")
            msc_src = (REPO_ROOT / "runtime" / "win32" / "misc_win32_shim.c").read_text(encoding="utf-8")
            drv_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "cpp" / "adreno_driver.cpp").read_text(encoding="utf-8")
            jni_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp").read_text(encoding="utf-8")
            cfg_kt_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp" / "TouchControlConfig.kt").read_text(encoding="utf-8")
            ov_kt_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp" / "TouchOverlayView.kt").read_text(encoding="utf-8")
            main_kt_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp" / "MainActivity.kt").read_text(encoding="utf-8")
            kt_dir = REPO_ROOT / "android" / "app" / "src" / "main" / "java" / "com" / "gta4recomp"
            all_kt_src = {p.name: p.read_text(encoding="utf-8") for p in kt_dir.glob("*.kt")}
            ui_ergo_path = REPO_ROOT / "tools" / "qa" / "ui_ergonomics_audit.py"

            brand_files = {
                "runtime/win32/kernel32_shim.c": k32_src,
                "runtime/win32/crypt_wintrust_ws2_shim.c": cry_src,
                "runtime/win32/offline_trilogy_shim.c": off_src,
                "runtime/win32/misc_win32_shim.c": msc_src,
                "android/app/src/main/cpp/adreno_driver.cpp": drv_src,
            }
            drv_files = {
                "android/app/src/main/cpp/adreno_driver.cpp": drv_src,
                "android/app/src/main/cpp/jni_bridge.cpp": jni_src,
            }

            dsound_clean = aah.strip_c_comments(dsound_src)
            c11_ok_d, _ = aah.check_pure_c11_headers(REPO_ROOT)
            audio_clean_ok = (
                c11_ok_d
                and ("setBufferCapacityInFrames" not in dsound_clean)
                and (("ASSISTANCE_" + "SONIFICATION") not in dsound_src)
            )
            crash_out_ok, _ = aor.eval_crashes_outside_saves_static(fr_c_src)
            brand_ok, _ = aor.eval_brand_hits_0_static(brand_files)
            bak5_ok, _ = aor.eval_bak5_atomic_static(k32_src)
            inset_ok, _ = atd.audit_inset_ge_28px(cfg_kt_src, ov_kt_src)
            stdlib_ok = bool(uea.audit_self_stdlib_only(ui_ergo_path).get("stdlib_only_ok"))
            wait_idle_ok, _ = asp.eval_no_timeout_wait_idle_static(jni_src)
            drv840_ok, _ = asp.eval_adreno840_driver_static(drv_files)
            cur_avg_ok, _ = auw.audit_current_avg_0(main_kt_src, all_kt_src)
            recv_ok, _ = auw.audit_receiver_not_exported(main_kt_src, all_kt_src)
            byog_ok, _ = auw.audit_byog_switch_saf_trim(main_kt_src)

            rec_pos(
                "PD_POS_CLEAN",
                "PHASE_D",
                all(
                    (
                        audio_clean_ok,
                        crash_out_ok,
                        brand_ok,
                        bak5_ok,
                        inset_ok,
                        stdlib_ok,
                        wait_idle_ok,
                        drv840_ok,
                        cur_avg_ok,
                        recv_ok,
                        byog_ok,
                    )
                ),
                (
                    f"aud={audio_clean_ok} crash={crash_out_ok} brand={brand_ok} bak5={bak5_ok} "
                    f"inset={inset_ok} stdlib={stdlib_ok} win={wait_idle_ok} drv={drv840_ok} "
                    f"cur={cur_avg_ok} recv={recv_ok} byog={byog_ok}"
                ),
            )

            # PD_F1: ASSISTANCE_SONIFICATION introduced in MainActivity.kt audio focus attributes
            bad_usage = "AudioAttributes.USAGE_" + "ASSISTANCE_" + "SONIFICATION"
            mut_main_f1 = main_kt_src.replace("AudioAttributes.USAGE_GAME", bad_usage, 1)
            mut_all_f1 = {**all_kt_src, "MainActivity.kt": mut_main_f1}
            recv_mut_ok, _ = auw.audit_receiver_not_exported(mut_main_f1, mut_all_f1)
            rec_fault(
                "PD_F1_AUDIO_ASSISTANCE_SONIFICATION",
                "PHASE_D",
                (mut_main_f1 != main_kt_src) and (not recv_mut_ok),
                f"mut_ok={recv_mut_ok}",
            )

            # PD_F2: Hardcoded setBufferCapacityInFrames(768) re-introduced in dsound_openal_shim.c
            # Verified via real audit_audio_haptics.evaluate_all_gates() in an isolated repo copy.
            mut_audio_repo = d / "mut_audio_repo"
            audio_copy_rels = (
                "runtime/audio/audio_backend.h",
                "runtime/audio/dsound_openal_shim.c",
                "runtime/audio/wmvcore_ffmpeg_shim.c",
                "runtime/input/sdl_rp6_input.c",
                "runtime/vcomp/sched_rp6.h",
                "runtime/vcomp/sched_rp6.c",
                "runtime/d3d9_bridge/d3d9_shim.c",
                "runtime/d3d9_bridge/rp6_glyphs.h",
                "runtime/d3d9_bridge/rp6_glyphs.c",
                "tests/audio_limiter_af_test.c",
            )
            for rel_copy in audio_copy_rels:
                dst_f = mut_audio_repo / rel_copy
                dst_f.parent.mkdir(parents=True, exist_ok=True)
                dst_f.write_text((REPO_ROOT / rel_copy).read_text(encoding="utf-8"), encoding="utf-8")
            dsound_dst = mut_audio_repo / "runtime/audio/dsound_openal_shim.c"
            cap_inj = "AAudioStreamBuilder_setChannelCount(builder, 2); AAudioStreamBuilder_" + "setBufferCapacityInFrames(builder, 768);"
            mut_dsound = dsound_src.replace("AAudioStreamBuilder_setChannelCount(builder, 2);", cap_inj, 1)
            dsound_dst.write_text(mut_dsound, encoding="utf-8")
            aah_mut_res = aah.evaluate_all_gates(mut_audio_repo)
            rec_fault(
                "PD_F2_AUDIO_HARDCODED_CAP_768",
                "PHASE_D",
                (mut_dsound != dsound_src)
                and (aah_mut_res.get("pass") is False)
                and ("stream_music" not in aah_mut_res.get("gates", [])),
                f"pass={aah_mut_res.get('pass')}",
            )

            # PD_F3: Crash dump directory mutated to write inside saves/
            mut_fr_f3 = fr_c_src.replace('"%s/crashes"', '"%s/sav' + 'es/crashes"', 1)
            crash_mut_ok, _ = aor.eval_crashes_outside_saves_static(mut_fr_f3)
            rec_fault(
                "PD_F3_OPS_CRASH_INSIDE_SAVES",
                "PHASE_D",
                (mut_fr_f3 != fr_c_src) and (not crash_mut_ok),
                f"mut_ok={crash_mut_ok}",
            )

            # PD_F4: Legacy Adreno 740 brand string leaked in offline_trilogy_shim.c & adreno_driver.cpp
            legacy_a740 = "Adreno " + "740"
            mut_off_f4 = off_src.replace('"Adreno (TM) 840"', f'"{legacy_a740}"', 1)
            mut_brand_f4 = {**brand_files, "runtime/win32/offline_trilogy_shim.c": mut_off_f4}
            brand_mut_ok, _ = aor.eval_brand_hits_0_static(mut_brand_f4)
            mut_drv_f4 = drv_src.replace("Adreno (TM) 840", legacy_a740, 1)
            drv_mut_ok, _ = asp.eval_adreno840_driver_static({**drv_files, "android/app/src/main/cpp/adreno_driver.cpp": mut_drv_f4})
            rec_fault(
                "PD_F4_OPS_BRAND_ADRENO740_LEAK",
                "PHASE_D",
                (mut_off_f4 != off_src) and (mut_drv_f4 != drv_src) and (not brand_mut_ok) and (not drv_mut_ok),
                f"brand_ok={brand_mut_ok} drv_ok={drv_mut_ok}",
            )

            # PD_F5: kernel32_shim.c renames target_path directly to .bak.1 instead of atomic copy
            mut_k32_f5 = k32_src.replace(
                "copy_file_atomic_under_wrlock(target_path, bak1_path)",
                "rename(target_path, bak1_path)",
                1,
            )
            bak5_mut_ok, _ = aor.eval_bak5_atomic_static(mut_k32_f5)
            rec_fault(
                "PD_F5_OPS_BAK1_RENAME_TARGET",
                "PHASE_D",
                (mut_k32_f5 != k32_src) and (not bak5_mut_ok),
                f"mut_ok={bak5_mut_ok}",
            )

            # PD_F6: TouchControlConfig.kt safe corner inset dropped below 28px
            mut_cfg_f6 = cfg_kt_src.replace(
                "const val MIN_SAFE_CORNER_INSET_PX = 28",
                "const val MIN_SAFE_CORNER_INSET_PX = 16",
                1,
            )
            inset_mut_ok, _ = atd.audit_inset_ge_28px(mut_cfg_f6, ov_kt_src)
            rec_fault(
                "PD_F6_TOUCH_INSET_UNDER_28PX",
                "PHASE_D",
                (mut_cfg_f6 != cfg_kt_src) and (not inset_mut_ok),
                f"mut_ok={inset_mut_ok}",
            )

            # PD_F7: Non-stdlib import injected into ui_ergonomics_audit.py sandbox copy
            mut_ui_ergo = d / "ui_ergonomics_audit_mut.py"
            mut_ui_ergo.write_text(
                ui_ergo_path.read_text(encoding="utf-8") + "\nimport " + "num" + "py\n",
                encoding="utf-8",
            )
            stdlib_mut_ok = bool(uea.audit_self_stdlib_only(mut_ui_ergo).get("stdlib_only_ok"))
            rec_fault(
                "PD_F7_UI_ERGO_STDLIB_VIOLATION",
                "PHASE_D",
                not stdlib_mut_ok,
                f"stdlib_ok={stdlib_mut_ok}",
            )

            # PD_F8: jni_bridge.cpp calls wait_idle_for_surface_loss() unconditionally even on timeout
            mut_jni_f8 = jni_src.replace(
                "if (!defer_old_win_cleanup && old_win)",
                "if (old_win)",
                1,
            )
            wait_idle_mut_ok, _ = asp.eval_no_timeout_wait_idle_static(mut_jni_f8)
            rec_fault(
                "PD_F8_SURFACE_TIMEOUT_WAIT_IDLE",
                "PHASE_D",
                (mut_jni_f8 != jni_src) and (not wait_idle_mut_ok),
                f"mut_ok={wait_idle_mut_ok}",
            )

            # PD_F9: MainActivity.kt falls back to BATTERY_PROPERTY_CURRENT_AVERAGE
            bad_cur_prop = "BatteryManager.BATTERY_PROPERTY_" + "CURRENT_" + "AVERAGE"
            mut_main_f9 = main_kt_src.replace("BatteryManager.BATTERY_PROPERTY_CURRENT_NOW", bad_cur_prop, 1)
            mut_all_f9 = {**all_kt_src, "MainActivity.kt": mut_main_f9}
            cur_avg_mut_ok, _ = auw.audit_current_avg_0(mut_main_f9, mut_all_f9)
            rec_fault(
                "PD_F9_POWER_CURRENT_AVERAGE_FALLBACK",
                "PHASE_D",
                (mut_main_f9 != main_kt_src) and (not cur_avg_mut_ok),
                f"mut_ok={cur_avg_mut_ok}",
            )

            # PD_F10: migrateLegacyRp6PrefsIfNeeded moved after handleVaultIntentAndSetup in onCreate()
            mig_line = "UserDataVault.migrateLegacyRp6PrefsIfNeeded(this)"
            vault_line = "if (handleVaultIntentAndSetup(intent, isNewIntent = false)) return"
            mut_main_f10 = main_kt_src.replace(
                f"        {mig_line}\n        {vault_line}",
                f"        {vault_line}\n        {mig_line}",
                1,
            )
            byog_mut_ok, _ = auw.audit_byog_switch_saf_trim(mut_main_f10)
            rec_fault(
                "PD_F10_PREFS_MIGRATE_AFTER_VAULT_SETUP",
                "PHASE_D",
                (mut_main_f10 != main_kt_src) and (not byog_mut_ok),
                f"mut_ok={byog_mut_ok}",
            )

    min_faults = 60 if phase_norm == "D" else (42 if phase_norm == "C" else 34)
    min_pos = 10 if phase_norm == "D" else (8 if phase_norm == "C" else 7)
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
    parser = argparse.ArgumentParser(
        description="Run phase-aware fault-injection gate suite (B:>=34/7, C:>=42/8, D:>=60/10)"
    )
    parser.add_argument("--phase", default="D", choices=("B", "C", "D"))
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
