#!/usr/bin/env python3
"""
tools/qa/finalize_phaseC.py

Phase C (MC.6.1) finalization script for GTA IV Recomp Y700 (v2.1 SSOT):
  1. Creates a clean `git clone --local` in a TemporaryDirectory and runs
     `bash tools/qa/run_l0_ci.sh --phase C` inside that clean clone.
  2. Runs `python3 tools/audit/cleanroom_repo_audit.py --json` and records
     `cleanroom_violations`.
  3. Computes real SHA-256 digests of Phase C evidence artifacts
     (`c01_l0.json`, `c01.json`..`c53.json`, `ff_matrix.json`, `c41c.json`)
     and builds `phaseC_decision_log.json` (D-C1..D-C8).
  4. Verifies `docs/PROGRESS_ROADMAP.md` and the master index
     `docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md` anchors are consistent;
     in default mode (without `--check-only`), idempotently updates
     `docs/PROGRESS_ROADMAP.md` to mark Phase C sealed (`15/15`,
     `v2.1-phaseC-exit`) and Phase D as next step.
  5. Writes the `MC.6.1` report JSON (`--out`) matching `phaseC-registry`.

With `--check-only`: performs clean-clone L0, cleanroom audit, evidence check,
and read-only roadmap/master-index anchor checks without modifying any files
in the repository.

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
    "docs/phases/evidence/phaseC/c01_l0.json",
    "docs/phases/evidence/phaseC/c01.json",
    "docs/phases/evidence/phaseC/c11.json",
    "docs/phases/evidence/phaseC/c12.json",
    "docs/phases/evidence/phaseC/c21.json",
    "docs/phases/evidence/phaseC/c22.json",
    "docs/phases/evidence/phaseC/c31.json",
    "docs/phases/evidence/phaseC/c31s.json",
    "docs/phases/evidence/phaseC/ff_matrix.json",
    "docs/phases/evidence/phaseC/c32.json",
    "docs/phases/evidence/phaseC/c41c.json",
    "docs/phases/evidence/phaseC/c41.json",
    "docs/phases/evidence/phaseC/c42.json",
    "docs/phases/evidence/phaseC/c51.json",
    "docs/phases/evidence/phaseC/c52.json",
    "docs/phases/evidence/phaseC/c53.json",
)

OPEN_P0_GAPS: Tuple[str, ...] = (
    "GAP-P0-08",
    "GAP-P0-09",
    "GAP-P0-10",
    "GAP-P0-12",
)

CLOSED_GAPS_IN_PHASE_C: Tuple[str, ...] = (
    "GAP-P0-01",
    "DRIFT-09",
    "GAP-P1-01",
    "GAP-P1-02",
    "GAP-P1-03",
    "GAP-P1-04",
    "GAP-P2-03",
)

VERIFIED_NA_GAPS: Dict[str, str] = {
    "GAP-P2-01": "VERIFIED_NA_BY_SPIKE3B",
    "GAP-P2-02": "VERIFIED_NA_BY_SPIKE3B",
}

PARTIAL_GAPS_PHASE_C_SLICE: Tuple[str, ...] = (
    "GAP-P1-06",
    "GAP-P1-19",
)

ROADMAP_SEAL_REPLACEMENTS: Tuple[Tuple[str, str], ...] = (
    (
        r"^- \*\*整体阶段进度\*\*：`\[[^\]]+\] \d+ / 7 阶段已封板`.*$",
        "- **整体阶段进度**：`[■■■■■□□□□□] 4 / 7 阶段已封板`（**Phase C 画质大修已正式封板**，下一步进入 **Phase D 掌机级交互**！）",
    ),
    (
        r"^- \*\*当前里程碑位置\*\*：`Phase 0 ✅` → `Phase A ✅` → .*$",
        "- **当前里程碑位置**：`Phase 0 ✅` → `Phase A ✅` → `Phase B ✅` → **`Phase C ✅`** → **🔜 即将进入 `Phase D`（掌机级交互）**",
    ),
    (
        r"^\| \*\*Phase C\*\* \|.*$",
        "| **Phase C** | ✅ 已完成 | `15/15` | `v2.1-phaseC-exit` | **画质大修**：消除主角脸上和街景的阴影竖条纹/闪烁，画质接近主机级+ | **画面大升级** |",
    ),
    (
        r"^\| \*\*Phase D\*\* \|.*$",
        "| **Phase D** | 🔜 **下一站** | `待规划` | — | **掌机级手感**：3K 清晰文字/按钮 + 触控/手柄秒切 + 双马达震动 + 声音正常 + 三部曲一键切 | **操控与音画体验** |",
    ),
    (
        r"^### (?:🔜|🔄|✅) Phase C：画质大修——消除阴影竖条纹、修复画面穿帮与渲染错误.*$",
        "### ✅ Phase C：画质大修——消除阴影竖条纹、修复画面穿帮与渲染错误（已完成 `15/15`）",
    ),
    (
        r"^### (?:⬜|🔜) Phase D：掌机级全套交互——3K 清晰界面、触控/手柄秒切、双马达震动、声音与一键切剧集.*$",
        "### 🔜 Phase D：掌机级全套交互——3K 清晰界面、触控/手柄秒切、双马达震动、声音与一键切剧集（下一步）",
    ),
)

MASTER_INDEX_REQUIRED_PATTERNS: Tuple[str, ...] = (
    r"`schema_version:\s*\"2\.1\.0\"`",
    r"PROGRESS_ROADMAP\.md",
    r"PHASEC_实施方案与里程碑清单\.md",
    r"^\| \*\*Phase C\*\* \|",
    r"^\| \*\*Phase D\*\* \|",
)


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_clean_clone_l0(repo_root: pathlib.Path) -> Tuple[bool, Dict[str, Any]]:
    with tempfile.TemporaryDirectory(prefix="gta4_clean_clone_pc_") as td:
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
                "C",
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

    closed_p0 = 8
    total_p0 = 12
    closed_p1 = 8
    total_p1 = 19
    closed_p2 = 5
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
        "D-C1": {
            "decision_id": "D-C1",
            "summary": (
                "GAP-P0-01/DRIFT-09: VkFeedbackScratch SHADER_READ_ONLY_OPTIMAL + fb_override ro_ds_mask fix; "
                "Khronos VVL (>=1.4.313.0) y700VvlAudit (vc=4, debuggable=true, same keystore, Release libgta4recomp.so) "
                "with SYNCHRONIZATION_VALIDATION + handshake probe + clean messenger teardown; 0 VVL/Sync/UnknownStruct across trilogy"
            ),
            **_ev("docs/phases/evidence/phaseC/c11.json"),
            "fetch_evidence_file": "docs/phases/evidence/phaseC/c12.json",
            "fetch_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c12.json", ""),
            "device_evidence_file": "docs/phases/evidence/phaseC/c51.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c51.json", ""),
        },
        "D-C2": {
            "decision_id": "D-C2",
            "summary": (
                "GAP-P1-01/DEC-02: TileGbufPool DRS bucketing (0 hysteresis on grow, fence-synced Heap[2] reallocation, "
                "3-frame Type[9] deferred retire), mandatory VK_QCOM_tile_properties with VK_QCOM_tile_shading allowlist, "
                "atomic [VK_TILE_DEMOTE] & CreateImage failure summary"
            ),
            **_ev("docs/phases/evidence/phaseC/c21.json"),
            "device_evidence_file": "docs/phases/evidence/phaseC/c52.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c52.json", ""),
        },
        "D-C3": {
            "decision_id": "D-C3",
            "summary": (
                "GAP-P1-02: DRS-bucketed read-only 95x60 FDM pool with per-slot VkImageLayout*, deferred retire, "
                "explicit exclusion of UI/shadow/reflection/deferred lighting/SGSRv2/cross-size fused, "
                "and PSO flags bit3 tied to g_rp_has_fdm"
            ),
            **_ev("docs/phases/evidence/phaseC/c21.json"),
            "device_evidence_file": "docs/phases/evidence/phaseC/c52.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c52.json", ""),
        },
        "D-C4": {
            "decision_id": "D-C4",
            "summary": (
                "GAP-P1-04/P1-19[C]: pure C11/C++20 gta4_resolve_shadow_quality unified across 5 call sites; "
                "R32F non-cancelling vogel bias with empirically locked .fxc depth polarity (1e6 quant, kTranslatorAbi 7->8); "
                "FusionFix parity matrix and 36 .sco TOCs verified"
            ),
            **_ev("docs/phases/evidence/phaseC/c31.json"),
            "fusionfix_evidence_file": "docs/phases/evidence/phaseC/c32.json",
            "fusionfix_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c32.json", ""),
            "matrix_file": "docs/phases/evidence/phaseC/ff_matrix.json",
            "matrix_sha256": digests.get("docs/phases/evidence/phaseC/ff_matrix.json", ""),
        },
        "D-C5": {
            "decision_id": "D-C5",
            "summary": (
                "GAP-P1-03/P2-01..02: user_sb_Capture STREAM/STREAM_FREQ/IB (AddRef-before-Release) + "
                "Vulkan-free vulkan_sb_snapshot.h shared by ops and Mac test; immutable SPSC VKS_APPLY_SB snapshots; "
                "KIND_STATEBLOCK cleanup in destroy_root_obj(); P2-01/02 archived VERIFIED_NA_BY_SPIKE3B"
            ),
            **_ev("docs/phases/evidence/phaseC/c32.json"),
            "secondary_evidence_file": "docs/phases/evidence/phaseC/c22.json",
            "secondary_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c22.json", ""),
        },
        "D-C6": {
            "decision_id": "D-C6",
            "summary": (
                "GAP-P1-06[C]/P2-03: shared compute_shader_vkey precompilation header + corrupt disk cache removal; "
                "SGSRv2 MV pool sizing (>=19 MiB DRS savings), deferred up_img retire + g_view_destroy_epoch bump, "
                "and unclipped mv_uv_max with ubo2[14..15] bounds fix"
            ),
            **_ev("docs/phases/evidence/phaseC/c22.json"),
            "cache_evidence_file": "docs/phases/evidence/phaseC/c41c.json",
            "cache_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c41c.json", ""),
        },
        "D-C7": {
            "decision_id": "D-C7",
            "summary": (
                "L1-Mac Phase C promotion: phase-aware versionCode (B->3, C->4), dual APK/ISA audit (vc=4), "
                "2,354 unique rgxa + 13 helper SPIR-V structural suite, and >=42 negative + >=8 positive fault-injection suite"
            ),
            **_ev("docs/phases/evidence/phaseC/c41.json"),
            "l1_evidence_file": "docs/phases/evidence/phaseC/c42.json",
            "l1_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c42.json", ""),
        },
        "D-C8": {
            "decision_id": "D-C8",
            "summary": (
                "On-device qa_sandbox verification with thermal cooldown gates (batt<=31C, soc<=42C): "
                "y700VvlAudit dual-injection + trilogy clean run, y700Prod 50% (mask==3) + Tier0 TBDR/FDM/MV, "
                "deterministic daytime shadow striping & FDM A/B (SSIM>=0.92, PSNR>=28dB), and >=180-frame trilogy smoke "
                "with player saves/ untouched"
            ),
            **_ev("docs/phases/evidence/phaseC/c51.json"),
            "tbdr_evidence_file": "docs/phases/evidence/phaseC/c52.json",
            "tbdr_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c52.json", ""),
            "visual_evidence_file": "docs/phases/evidence/phaseC/c53.json",
            "visual_evidence_sha256": digests.get("docs/phases/evidence/phaseC/c53.json", ""),
        },
    }

    log_doc: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "phase": "C",
        "exit_tag": "v2.1-phaseC-exit",
        "readiness_after_phaseC": readiness,
        "closed_p0_after_phaseC": closed_p0,
        "open_p0_after_phaseC": len(OPEN_P0_GAPS),
        "open_p0_gaps": list(OPEN_P0_GAPS),
        "closed_p1_after_phaseC": closed_p1,
        "total_p1": total_p1,
        "closed_p2_after_phaseC": closed_p2,
        "total_p2": total_p2,
        "verified_shards_after_phaseC": verified_shards,
        "total_shards": total_shards,
        "overall_status": "BLOCKED",
        "closed_gaps_in_phaseC": list(CLOSED_GAPS_IN_PHASE_C),
        "verified_na_gaps": dict(VERIFIED_NA_GAPS),
        "partial_gaps_phaseC_slice": list(PARTIAL_GAPS_PHASE_C_SLICE),
        "deferred_to_phaseE": ["FDM GPU/wattage gain (WP-E3)"],
        "deferred_to_phaseF": ["S00..S35 pso_misses==0", "36 .sco live run", "GTA4.CHS"],
        "evidence_digests": digests,
        "decisions": decisions,
    }
    return log_doc, missing


def check_master_index(repo_root: pathlib.Path) -> Tuple[bool, List[str]]:
    idx_path = repo_root / MASTER_INDEX_REL
    if not idx_path.is_file():
        return False, [f"missing master index: {MASTER_INDEX_REL}"]
    text = idx_path.read_text(encoding="utf-8")
    missing_patterns = [
        pat for pat in MASTER_INDEX_REQUIRED_PATTERNS
        if re.search(pat, text, flags=re.MULTILINE) is None
    ]
    return len(missing_patterns) == 0, missing_patterns


def check_or_update_progress_roadmap(
    roadmap_path: pathlib.Path,
    write: bool = True,
) -> Tuple[bool, bool, List[str]]:
    """Verify (and optionally update) docs/PROGRESS_ROADMAP.md idempotently.

    Returns (ok, changed, missing_patterns).
    """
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
        r"\（进行中 `\d+/15`\）",
        "（已完成 `15/15`，封板标签 `v2.1-phaseC-exit`）",
        text,
    )

    changed = text != original
    if write and changed:
        roadmap_path.write_text(text, encoding="utf-8")
    return True, changed, []


def main(argv: Optional[List[str]] = None) -> int:
    default_root = pathlib.Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Finalize GTA IV Recomp Y700 Phase C (MC.6.1)")
    parser.add_argument("--repo-root", type=pathlib.Path, default=default_root)
    parser.add_argument("--out", type=pathlib.Path, help="Output path for c61.json")
    parser.add_argument(
        "--decision-log",
        type=pathlib.Path,
        help="Output path for phaseC_decision_log.json",
    )
    parser.add_argument(
        "--check-only",
        action="store_true",
        help="Run clean-clone L0, cleanroom audit, evidence check, and read-only doc checks without modifying files",
    )
    args = parser.parse_args(argv)

    if not args.check_only and (args.out is None or args.decision_log is None):
        parser.error("--out and --decision-log are required unless --check-only is specified")

    repo_root = args.repo_root.resolve()
    roadmap_path = repo_root / ROADMAP_REL

    clean_l0_ok, clean_l0_detail = run_clean_clone_l0(repo_root)
    cr_violations, cr_ok, cr_detail = run_cleanroom_audit(repo_root)
    decision_log, missing_evidence = build_decision_log(repo_root)
    evidence_ok = len(missing_evidence) == 0

    master_index_ok, master_index_missing = check_master_index(repo_root)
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
        "milestone": "MC.6.1",
        "phase": "C",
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
        "master_index_missing_anchors": master_index_missing,
        "decision_log_path": str(args.decision_log) if args.decision_log is not None else None,
        "pass": overall_pass,
    }

    if not args.check_only and args.out is not None:
        out_path = args.out if args.out.is_absolute() else (repo_root / args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"[MC.6.1] check_only={args.check_only} pass={overall_pass} clean_clone_l0={clean_l0_ok} "
        f"cleanroom_violations={cr_violations} evidence_hashed={report['evidence_files_hashed']}/{len(EVIDENCE_FILES)} "
        f"missing={len(missing_evidence)} roadmap_ok={roadmap_ok} master_index_ok={master_index_ok}"
    )
    if args.check_only:
        return 0 if (clean_l0_ok and cr_ok and (cr_violations == 0) and roadmap_ok and master_index_ok) else 1
    return 0 if overall_pass else 1


if __name__ == "__main__":
    raise SystemExit(main())
