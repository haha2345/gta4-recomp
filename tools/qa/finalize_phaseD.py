#!/usr/bin/env python3
"""
tools/qa/finalize_phaseD.py

Phase D (MD.6.1) finalization script for GTA IV Recomp Y700 (v2.1 SSOT):
  1. Creates a clean `git clone --local` in a TemporaryDirectory and runs
     `bash tools/qa/run_l0_ci.sh --phase D` inside that clean clone.
  2. Runs `python3 tools/audit/cleanroom_repo_audit.py --json` and records
     `cleanroom_violations`.
  3. Computes real SHA-256 digests of Phase D evidence artifacts
     (`d01_l0.json`, `d01.json`, `d11.json`, `d12.json`, `d21.json`, `d22.json`,
     `d31.json`, `d32.json`, `d41.json`, `d42.json`, `d51.json`, `d52.json`,
     `d53.json`) and builds `phaseD_decision_log.json` (D-D1..D-D9).
  4. Verifies `docs/PROGRESS_ROADMAP.md` and the master index
     `docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md` anchors; in default mode
     (without `--check-only`), idempotently updates both to mark Phase D sealed
     (`15/15`, `v2.1-phaseD-exit`) and advance `🔜` to Phase E.
  5. Writes the `MD.6.1` report JSON (`--out`) matching `phaseD-registry`.

Pure Python 3 stdlib only. Exit 0 iff all required checks pass.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

MASTER_INDEX_REL = "docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md"
ROADMAP_REL = "docs/PROGRESS_ROADMAP.md"

EVIDENCE_FILES: Tuple[str, ...] = (
    "docs/phases/evidence/phaseD/d01_l0.json",
    "docs/phases/evidence/phaseD/d01.json",
    "docs/phases/evidence/phaseD/d11.json",
    "docs/phases/evidence/phaseD/d12.json",
    "docs/phases/evidence/phaseD/d21.json",
    "docs/phases/evidence/phaseD/d22.json",
    "docs/phases/evidence/phaseD/d31.json",
    "docs/phases/evidence/phaseD/d32.json",
    "docs/phases/evidence/phaseD/d41.json",
    "docs/phases/evidence/phaseD/d42.json",
    "docs/phases/evidence/phaseD/d51.json",
    "docs/phases/evidence/phaseD/d52.json",
    "docs/phases/evidence/phaseD/d53.json",
)

OPEN_P0_GAPS: Tuple[str, ...] = (
    "GAP-P0-09",
    "GAP-P0-12",
)

CLOSED_GAPS_IN_PHASE_D: Tuple[str, ...] = (
    "GAP-P0-08",
    "GAP-P0-10",
    "GAP-P1-05",
    "GAP-P1-11",
    "GAP-P1-12",
    "GAP-P1-13",
    "GAP-P1-14",
    "GAP-P1-16",
    "GAP-P2-06",
    "GAP-P2-07",
    "GAP-P2-08",
    "GAP-P2-09",
)

PARTIAL_GAPS_PHASE_D_SLICE: Tuple[str, ...] = (
    "GAP-P0-09",
    "GAP-P1-06",
    "GAP-P1-18",
    "GAP-P1-19",
)

ROADMAP_SEAL_REPLACEMENTS: Tuple[Tuple[str, str], ...] = (
    (
        r"^- \*\*整体阶段进度\*\*：`\[[^\]]+\] \d+ / 7 阶段已封板`.*$",
        "- **整体阶段进度**：`[■■■■■■■□□□] 5 / 7 阶段已封板`（**Phase D 掌机级交互已正式封板**，下一步进入 **Phase E 帧率起飞与压制发热**！）",
    ),
    (
        r"^- \*\*当前里程碑位置\*\*：`Phase 0 ✅` → `Phase A ✅` → .*$",
        "- **当前里程碑位置**：`Phase 0 ✅` → `Phase A ✅` → `Phase B ✅` → `Phase C ✅` → **`Phase D ✅`** → **🔜 即将进入 `Phase E`（帧率与温控定型）**",
    ),
    (
        r"^\| \*\*Phase D\*\* \|.*$",
        "| **Phase D** | ✅ 已完成 | `15/15` | `v2.1-phaseD-exit` | **掌机级手感**：3K 清晰文字/按钮 + 触控/手柄秒切 + 双马达震动 + 声音正常 + 三部曲一键切 | **操控与音画体验** |",
    ),
    (
        r"^\| \*\*Phase E\*\* \|.*$",
        "| **Phase E** | 🔜 **下一站** | `待规划` | — | **帧率与温控定型**：电池稳 60 帧不烫手，插电旁路解锁 **90 帧丝滑高刷** | **性能与发热压制** |",
    ),
    (
        r"^### (?:🔜|🔄|✅) Phase D：掌机级全套交互——3K 清晰界面、触控/手柄秒切、双马达震动、声音与一键切剧集.*$",
        "### ✅ Phase D：掌机级全套交互——3K 清晰界面、触控/手柄秒切、双马达震动、声音与一键切剧集（已完成 `15/15`）",
    ),
    (
        r"^### (?:⬜|🔜) Phase E：帧率起飞与压制发热——省电稳 60 帧、旁路供电 90 帧.*$",
        "### 🔜 Phase E：帧率起飞与压制发热——省电稳 60 帧、旁路供电 90 帧（下一步）",
    ),
)

MASTER_INDEX_SEAL_REPLACEMENTS: Tuple[Tuple[str, str], ...] = (
    (
        r"^  - `Phase D`（.*）：\[PHASED_实施方案与里程碑清单\.md\]\(phases/PHASED_实施方案与里程碑清单\.md\)$",
        "  - `Phase D`（✅ `15/15`，`v2.1-phaseD-exit`）：[PHASED_实施方案与里程碑清单.md](phases/PHASED_实施方案与里程碑清单.md)",
    ),
    (
        r"^\| \*\*Phase D\*\* \| .*? \| (\*\*3K 锐利 UI 解耦.*\|)$",
        r"| **Phase D** | ✅ `v2.1-phaseD-exit` | \1",
    ),
)

MASTER_INDEX_REQUIRED_PATTERNS: Tuple[str, ...] = (
    r"`schema_version:\s*\"2\.1\.0\"`",
    r"PROGRESS_ROADMAP\.md",
    r"PHASED_实施方案与里程碑清单\.md",
    r"^\| \*\*Phase D\*\* \|",
    r"^\| \*\*Phase E\*\* \|",
)


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_clean_clone_l0(repo_root: pathlib.Path) -> Tuple[bool, Dict[str, Any]]:
    with tempfile.TemporaryDirectory(prefix="gta4_clean_clone_pd_") as td:
        clone_dir = pathlib.Path(td) / "repo"
        clone_proc = subprocess.run(
            ["git", "clone", "--local", "--quiet", str(repo_root), str(clone_dir)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if clone_proc.returncode != 0:
            return False, {
                "step": "git_clone",
                "rc": clone_proc.returncode,
                "stderr": clone_proc.stderr[-1000:],
            }

        l0_out = pathlib.Path(td) / "clean_l0.json"
        l0_proc = subprocess.run(
            [
                "bash",
                str(clone_dir / "tools" / "qa" / "run_l0_ci.sh"),
                "--repo-root",
                str(clone_dir),
                "--phase",
                "D",
                "--json",
                str(l0_out),
            ],
            capture_output=True,
            text=True,
            timeout=120,
        )
        l0_data: Optional[Dict[str, Any]] = None
        if l0_out.is_file():
            try:
                parsed = json.loads(l0_out.read_text(encoding="utf-8"))
                if isinstance(parsed, dict):
                    l0_data = parsed
            except Exception:
                l0_data = None
        ok = (l0_proc.returncode == 0) and isinstance(l0_data, dict) and (l0_data.get("pass") is True)
        return ok, {
            "step": "run_l0_ci",
            "rc": l0_proc.returncode,
            "pass": bool(l0_data.get("pass")) if isinstance(l0_data, dict) else False,
            "stdout": l0_proc.stdout.strip(),
            "stderr": l0_proc.stderr[-1000:],
        }


def run_cleanroom_audit(repo_root: pathlib.Path) -> Tuple[int, bool, Dict[str, Any]]:
    audit_script = repo_root / "tools" / "audit" / "cleanroom_repo_audit.py"
    if not audit_script.is_file():
        return -1, False, {"error": f"missing script: {audit_script}"}
    proc = subprocess.run(
        [sys.executable, str(audit_script), "--repo-root", str(repo_root), "--json"],
        capture_output=True,
        text=True,
        timeout=120,
    )
    try:
        data = json.loads(proc.stdout)
    except Exception as exc:
        return -1, False, {
            "rc": proc.returncode,
            "error": f"invalid JSON from cleanroom_repo_audit.py: {exc}",
            "stderr": proc.stderr[-1000:],
        }
    violations = int(data.get("cleanroom_violations", -1))
    ok = (proc.returncode == 0) and (violations == 0) and (data.get("passed") is True)
    return violations, ok, {
        "rc": proc.returncode,
        "files_scanned": data.get("files_scanned"),
        "tracked_count": data.get("tracked_count"),
        "cleanroom_violations": violations,
        "passed": data.get("passed") is True,
    }


def build_decision_log(repo_root: pathlib.Path) -> Tuple[Dict[str, Any], List[str]]:
    missing: List[str] = []
    digests: Dict[str, str] = {}
    for rel in EVIDENCE_FILES:
        p = repo_root / rel
        if not p.is_file() or p.stat().st_size == 0:
            missing.append(rel)
            continue
        digests[rel] = sha256_file(p)

    def _ev(rel: str) -> Dict[str, str]:
        return {
            "evidence_file": rel,
            "evidence_sha256": digests.get(rel, ""),
        }

    closed_p0 = 10
    total_p0 = 12
    closed_p1 = 14
    total_p1 = 19
    closed_p2 = 9
    total_p2 = 11
    verified_shards = 0
    total_shards = 36
    readiness = round(
        0.50 * (closed_p0 / total_p0)
        + 0.30 * (closed_p1 / total_p1)
        + 0.20 * (verified_shards / total_shards),
        4,
    )

    decisions: Dict[str, Any] = {
        "D-D1": {
            "decision_id": "D-D1",
            "summary": (
                "GAP-P0-08/P1-11: 4-bit atomic audio pause mask (LIFECYCLE|SURFACE|FOCUS|NOISY), "
                "-12dB atomic ducking, AudioFocusRequest (USAGE_GAME), RECEIVER_NOT_EXPORTED BECOMING_NOISY (<100ms mute, "
                "explicit pill/isSink unmute), AudioDeviceCallback isSink filter, STREAM_MUSIC low-latency probe, "
                "ALC_FLOAT_SOFT chunked C1 -1.0dBTP soft limiter (0 clips, <=29204 i16), DMA pause/resume grace"
            ),
            **_ev("docs/phases/evidence/phaseD/d11.json"),
            "ui_evidence_file": "docs/phases/evidence/phaseD/d32.json",
            "ui_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d32.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseD/d51.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d51.json", ""),
        },
        "D-D2": {
            "decision_id": "D-D2",
            "summary": (
                "GAP-P0-10: gta4_android_acquire_native_window + 4-site RAII Vulkan acquire/release + "
                "bound_window/bound_gen tracking + retired window queue on timeout (zero timeout wait_idle deadlock), "
                "unlock before ApplyNativeWindowFrameRate, 50x mixed stress e2e hot resume p95 < 20ms (0 crashes/ANRs/leaks)"
            ),
            **_ev("docs/phases/evidence/phaseD/d31.json"),
            "vulkan_evidence_file": "docs/phases/evidence/phaseD/d12.json",
            "vulkan_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d12.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseD/d51.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d51.json", ""),
        },
        "D-D3": {
            "decision_id": "D-D3",
            "summary": (
                "GAP-P0-09[D]/DEC-03: dynamic 3040x1904+FIXED_SOURCE, CURRENT_NOW-only, read-only bypass sysfs/prop "
                "probe with EACCES fallback gated by 60s |I_batt|<50mA&&<0.25W, decoupled board_w_is_synthetic_est / "
                "wattage_gate_valid=false, SSOT 3-tier thermal hysteresis + ADPF HintSession thermal yield (15m Eco<6.5W deferred to E)"
            ),
            **_ev("docs/phases/evidence/phaseD/d31.json"),
            "device_evidence_file": "docs/phases/evidence/phaseD/d51.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d51.json", ""),
        },
        "D-D4": {
            "decision_id": "D-D4",
            "summary": (
                "GAP-P1-05,12..14: live AF cap override (8<->16) with generation bump, zero dead controls "
                "(gyro SSOT preserving ALWAYS_ON, customPresetBox aa/shadow live, presetMode wired, nativeSetGpuPowerMode, "
                "nativeSetDisplayConfig upscale), dual-path haptics (CombinedVibration + VibrationEffect.startComposition), "
                "GTA4_BTN_HASH_CAP=512 + 5-WTD trilogy scan"
            ),
            **_ev("docs/phases/evidence/phaseD/d32.json"),
            "audio_af_evidence_file": "docs/phases/evidence/phaseD/d11.json",
            "audio_af_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d11.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseD/d52.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d52.json", ""),
        },
        "D-D5": {
            "decision_id": "D-D5",
            "summary": (
                "GAP-P1-16/P2-07,09: WindowInsets.getRoundedCorner() >=28px inset (r=22px 0 clips), PointerIcon.TYPE_NULL, "
                "pure stdlib 3040x1904 UI ergonomics + 5-WTD audit, 8.8in 16:10 rage_font line_h_norm=(36*sy)/1080, "
                "direct 3x4 phone keypad + weapon/23-radio wheels + 6 real AES-decrypted script.img minigame .sco IDs in bits 48..51"
            ),
            **_ev("docs/phases/evidence/phaseD/d21.json"),
            "ergo_evidence_file": "docs/phases/evidence/phaseD/d22.json",
            "ergo_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d22.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseD/d52.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d52.json", ""),
        },
        "D-D6": {
            "decision_id": "D-D6",
            "summary": (
                "GAP-P2-08/DEC-05: 3-step BYOG onboarding + prewarm progress bar, isolated :switch EpisodeSwitchActivity "
                "(3 clean PIDs IV->TLAD->TBoGT <=2.5s, zeroed 4GiB .bss/heap), SAF User Music MP3 import strictly to vault, "
                "legacy /mnt/d removed from wmvcore_ffmpeg_shim.c"
            ),
            **_ev("docs/phases/evidence/phaseD/d21.json"),
            "ui_evidence_file": "docs/phases/evidence/phaseD/d32.json",
            "ui_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d32.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseD/d52.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d52.json", ""),
        },
        "D-D7": {
            "decision_id": "D-D7",
            "summary": (
                "GAP-P1-18[D]: per-thread 16KiB sigaltstack + self-pipe probe + zero-snprintf async-signal-safe crash JSON "
                "strictly under crashes/ (outside saves/) + llvm-addr2line + ApplicationExitInfo, onTrimMemory PSS<=3379MiB, "
                ">=256MiB POSIX_FADV_DONTNEED cold-read (f2fs UFS4.0 >=800MB/s, p99<0.5ms + FUSE logged), UUID self-heal, "
                "5x atomic .bak.1..5 rotation + GTA4RP6C v1/v2 backward compatibility"
            ),
            **_ev("docs/phases/evidence/phaseD/d12.json"),
            "device_evidence_file": "docs/phases/evidence/phaseD/d53.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d53.json", ""),
        },
        "D-D8": {
            "decision_id": "D-D8",
            "summary": (
                "GAP-P2-06: full Y700/Adreno 840/SM8850P debranding across d3d9/offline_trilogy/adreno_driver/misc_win32/"
                "dsound_openal/rp6_glyphs(Y700 SDF)/kernel32/crypt_wintrust_ws2/alsoft_y700.conf/README.md + top-of-onCreate "
                "gta4_recomp_y700_prefs migration with synchronous commit()"
            ),
            **_ev("docs/phases/evidence/phaseD/d12.json"),
            "device_evidence_file": "docs/phases/evidence/phaseD/d53.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d53.json", ""),
        },
        "D-D9": {
            "decision_id": "D-D9",
            "summary": (
                "Phase D gate & fault-injection promotion: vc=5 (2.1-phaseD-ux-audio-ops) dual APK/ISA audit (sve=mops=cssc=0), "
                "phase-aware verify_phase_completion/run_mac_gates/run_l0_ci/run_l1_mac/audit_android_arm64_elf, "
                "L1-Mac smoke 86/86 + >=60 negative (64) & >=10 positive (11) fault-injection controls"
            ),
            **_ev("docs/phases/evidence/phaseD/d41.json"),
            "l1_evidence_file": "docs/phases/evidence/phaseD/d42.json",
            "l1_evidence_sha256": digests.get("docs/phases/evidence/phaseD/d42.json", ""),
        },
    }

    log_doc: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "phase": "D",
        "exit_tag": "v2.1-phaseD-exit",
        "readiness_after_phaseD": readiness,
        "closed_p0_after_phaseD": closed_p0,
        "open_p0_after_phaseD": len(OPEN_P0_GAPS),
        "open_p0_gaps": list(OPEN_P0_GAPS),
        "closed_p1_after_phaseD": closed_p1,
        "total_p1": total_p1,
        "closed_p2_after_phaseD": closed_p2,
        "total_p2": total_p2,
        "verified_shards_after_phaseD": verified_shards,
        "total_shards": total_shards,
        "overall_status": "BLOCKED",
        "closed_gaps_in_phaseD": list(CLOSED_GAPS_IN_PHASE_D),
        "partial_gaps_phaseD_slice": list(PARTIAL_GAPS_PHASE_D_SLICE),
        "deferred_to_phaseE": [
            "WP-E1 PGO+BOLT",
            "WP-E2 90Hz physics/QTE audit",
            "WP-E3 15m Eco<6.5W SOP & manual bypass toggle (closes GAP-P0-09)",
        ],
        "deferred_to_phaseF": [
            "S00..S35 trilogy verification (closes GAP-P0-12)",
            "4h endurance >=99.5% crash-free soak (closes GAP-P1-18)",
        ],
        "evidence_digests": digests,
        "decisions": decisions,
    }
    return log_doc, missing


def check_or_update_master_index(repo_root: pathlib.Path, write: bool = True) -> Tuple[bool, bool, List[str]]:
    idx_path = repo_root / MASTER_INDEX_REL
    if not idx_path.is_file():
        return False, False, [f"missing master index: {MASTER_INDEX_REL}"]
    original = idx_path.read_text(encoding="utf-8")
    text = original
    missing_patterns = [
        pat for pat in MASTER_INDEX_REQUIRED_PATTERNS
        if re.search(pat, text, flags=re.MULTILINE) is None
    ]
    if missing_patterns:
        return False, False, missing_patterns

    for pattern, repl in MASTER_INDEX_SEAL_REPLACEMENTS:
        text, _ = re.subn(pattern, repl, text, count=1, flags=re.MULTILINE)

    changed = text != original
    if write and changed:
        idx_path.write_text(text, encoding="utf-8")
    return True, changed, []


def check_or_update_progress_roadmap(
    roadmap_path: pathlib.Path,
    write: bool = True,
) -> Tuple[bool, bool, List[str]]:
    if not roadmap_path.is_file():
        return False, False, [f"missing roadmap: {roadmap_path}"]

    original = roadmap_path.read_text(encoding="utf-8")
    text = original
    missing: List[str] = []

    for pattern, repl in ROADMAP_SEAL_REPLACEMENTS:
        new_text, count = re.subn(pattern, repl, text, count=1, flags=re.MULTILINE)
        if count == 0:
            missing.append(pattern)
        else:
            text = new_text

    if missing:
        return False, False, missing

    text = re.sub(
        r"\[PHASED_实施方案与里程碑清单\.md\]\(phases/PHASED_实施方案与里程碑清单\.md\)（(?:进行中|已规划) `\d+/15`）",
        "[PHASED_实施方案与里程碑清单.md](phases/PHASED_实施方案与里程碑清单.md)（已完成 `15/15`，封板标签 `v2.1-phaseD-exit`）",
        text,
    )

    changed = text != original
    if write and changed:
        roadmap_path.write_text(text, encoding="utf-8")
    return True, changed, []


def main(argv: Optional[List[str]] = None) -> int:
    default_root = pathlib.Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Finalize GTA IV Recomp Y700 Phase D (MD.6.1)")
    parser.add_argument("--repo-root", type=pathlib.Path, default=default_root)
    parser.add_argument("--out", type=pathlib.Path, help="Output path for d61.json")
    parser.add_argument("--decision-log", type=pathlib.Path, help="Output path for phaseD_decision_log.json")
    parser.add_argument("--check-only", action="store_true")
    args = parser.parse_args(argv)

    if not args.check_only and (args.out is None or args.decision_log is None):
        parser.error("--out and --decision-log are required unless --check-only is specified")

    repo_root = args.repo_root.resolve()
    roadmap_path = repo_root / ROADMAP_REL

    clean_l0_ok, clean_l0_detail = run_clean_clone_l0(repo_root)
    cr_violations, cr_ok, cr_detail = run_cleanroom_audit(repo_root)
    decision_log, missing_evidence = build_decision_log(repo_root)
    evidence_ok = len(missing_evidence) == 0

    master_index_ok, master_index_changed, master_index_missing = check_or_update_master_index(
        repo_root, write=(not args.check_only)
    )
    roadmap_ok, roadmap_changed, roadmap_missing = check_or_update_progress_roadmap(
        roadmap_path, write=(not args.check_only)
    )

    if not args.check_only and args.decision_log is not None:
        log_path = args.decision_log if args.decision_log.is_absolute() else (repo_root / args.decision_log)
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(json.dumps(decision_log, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    overall_pass = (
        clean_l0_ok
        and cr_ok
        and (cr_violations == 0)
        and evidence_ok
        and roadmap_ok
        and master_index_ok
    )

    report: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MD.6.1",
        "phase": "D",
        "check_only": bool(args.check_only),
        "clean_clone_l0_pass": clean_l0_ok,
        "clean_clone_l0": clean_l0_detail,
        "cleanroom_violations": cr_violations,
        "cleanroom_audit": cr_detail,
        "evidence_files_hashed": len(decision_log["evidence_digests"]),
        "missing_evidence_files": missing_evidence,
        "roadmap_ok": roadmap_ok,
        "roadmap_updated": roadmap_ok and (not args.check_only),
        "roadmap_changed": roadmap_changed if (not args.check_only) else False,
        "roadmap_missing_anchors": roadmap_missing,
        "master_index_ok": master_index_ok,
        "master_index_changed": master_index_changed if (not args.check_only) else False,
        "master_index_missing_anchors": master_index_missing,
        "decision_log_path": str(args.decision_log) if args.decision_log is not None else None,
        "pass": overall_pass,
    }

    if not args.check_only and args.out is not None:
        out_path = args.out if args.out.is_absolute() else (repo_root / args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"[MD.6.1] check_only={args.check_only} pass={overall_pass} clean_clone_l0={clean_l0_ok} "
        f"cleanroom_violations={cr_violations} evidence_hashed={report['evidence_files_hashed']}/{len(EVIDENCE_FILES)} "
        f"missing={len(missing_evidence)} roadmap_ok={roadmap_ok} master_index_ok={master_index_ok}"
    )
    if args.check_only:
        return 0 if (clean_l0_ok and cr_ok and (cr_violations == 0) and roadmap_ok and master_index_ok) else 1
    return 0 if overall_pass else 1


if __name__ == "__main__":
    raise SystemExit(main())
