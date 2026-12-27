#!/usr/bin/env python3
"""
tools/qa/run_gate_fault_injection.py

Bidirectional zero-fake-PASS gate verification harness:
  - 36 real sandboxed fault-injection cases (L0:8, L1:4, L1_B:9, FR:3, L2:7, Trilogy:2, Vault:3)
  - 7 clean positive-control cases (1 per gate family)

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

import img_compare as ic  # noqa: E402
import userdata_vault_manifest as uvm  # noqa: E402

REAL_GATES = REPO_ROOT / "docs" / "y700_gates_v2.json"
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


def run_suite() -> Dict[str, Any]:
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

    caught = sum(1 for f in faults if f["caught"])
    pos_passed = sum(1 for p in positives if p["pass"])
    all_caught = (caught == len(faults)) and (len(faults) >= 34)
    all_pos = (pos_passed == len(positives)) and (len(positives) >= 7)

    return {
        "schema_version": "2.1.0",
        "total": len(faults),
        "caught": caught,
        "all_caught": all_caught,
        "positive_controls_total": len(positives),
        "positive_controls_passed": pos_passed,
        "all_positive_controls_passed": all_pos,
        "pass": all_caught and all_pos,
        "faults": faults,
        "positive_controls": positives,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Run >=34-fault + >=7-positive-control gate injection suite")
    parser.add_argument("--json", dest="json_out", type=pathlib.Path)
    args = parser.parse_args(argv)

    report = run_suite()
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
