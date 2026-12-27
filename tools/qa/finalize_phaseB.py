#!/usr/bin/env python3
"""
tools/qa/finalize_phaseB.py

Phase B (MB.7.1) finalization script for GTA IV Recomp Y700 (v2.1 SSOT):
  1. Creates a clean `git clone --local` in a TemporaryDirectory and runs
     `bash tools/qa/run_l0_ci.sh --phase B` inside that clean clone.
  2. Runs `python3 tools/audit/cleanroom_repo_audit.py --json` and records
     `cleanroom_violations`.
  3. Computes real SHA-256 digests of Phase B evidence artifacts
     (`mb_0_1_l0.json`, `mb_0_1.json`..`mb_6_3.json`) and writes
     `phaseB_decision_log.json`.
  4. Idempotently updates `docs/PROGRESS_ROADMAP.md` to mark Phase B sealed
     (`15/15`, `v2.1-phaseB-exit`) and Phase C as next step.
  5. Writes the `MB.7.1` report JSON (`--out`) matching `phaseB-registry`.

Pure Python 3 stdlib only. Exit 0 iff clean-clone L0 passes and cleanroom == 0.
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

EVIDENCE_FILES: Tuple[str, ...] = (
    "docs/phases/evidence/phaseB/mb_0_1_l0.json",
    "docs/phases/evidence/phaseB/mb_0_1.json",
    "docs/phases/evidence/phaseB/mb_1_1.json",
    "docs/phases/evidence/phaseB/mb_1_2.json",
    "docs/phases/evidence/phaseB/mb_2_1.json",
    "docs/phases/evidence/phaseB/mb_3_1.json",
    "docs/phases/evidence/phaseB/mb_3_2.json",
    "docs/phases/evidence/phaseB/mb_4_1.json",
    "docs/phases/evidence/phaseB/mb_5_1.json",
    "docs/phases/evidence/phaseB/mb_5_2.json",
    "docs/phases/evidence/phaseB/mb_6_1.json",
    "docs/phases/evidence/phaseB/mb_6_2.json",
    "docs/phases/evidence/phaseB/mb_6_3.json",
)

OPEN_P0_GAPS: Tuple[str, ...] = (
    "GAP-P0-01",
    "GAP-P0-08",
    "GAP-P0-09",
    "GAP-P0-10",
    "GAP-P0-12",
)

CLOSED_GAPS: Tuple[str, ...] = (
    "GAP-P0-03",
    "GAP-P0-04",
    "GAP-P0-05",
    "GAP-P0-06",
    "GAP-P0-13",
    "GAP-P0-14",
    "GAP-P1-07",
    "GAP-P1-08",
    "GAP-P1-09",
    "GAP-P1-10",
    "GAP-P2-05",
)

PARTIAL_GAPS: Tuple[str, ...] = (
    "GAP-P1-18",
    "GAP-P2-06",
)


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_clean_clone_l0(repo_root: pathlib.Path) -> Tuple[bool, Dict[str, Any]]:
    with tempfile.TemporaryDirectory(prefix="gta4_clean_clone_pb_") as td:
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
                "B",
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

    closed_p0 = 7
    total_p0 = 12
    closed_p1 = 4
    total_p1 = 19
    verified_shards = 0
    total_shards = 36
    readiness = round(
        0.50 * (closed_p0 / total_p0)
        + 0.30 * (closed_p1 / total_p1)
        + 0.20 * (verified_shards / total_shards),
        4,
    )

    decisions: Dict[str, Any] = {
        "D-B1": {
            "decision_id": "D-B1",
            "summary": "gta4_lift.py 120 direct overrides, 16384-slot IC, 12 real mxcsr sites, Top-200 diff test, README Y700 refresh",
            **_ev("docs/phases/evidence/phaseB/mb_1_2.json"),
        },
        "D-B2": {
            "decision_id": "D-B2",
            "summary": "android-35 unified toolchain, Y700 ARM64 ISA (+nosve -ffixed-x28), versionCode=3, strong 120 _orig symbol anchoring, dual ELF audit + matching build-id symbols",
            **_ev("docs/phases/evidence/phaseB/mb_5_1.json"),
        },
        "D-B3": {
            "decision_id": "D-B3",
            "summary": "Layered ARM64 TSO (default rcpc3 LDAPR/STLR + compiler barriers, GTA4_STRICT_TSO=1 seq_cst) verified on Mac and 8-core Oryon TB323FU",
            **_ev("docs/phases/evidence/phaseB/mb_2_1.json"),
            "device_evidence_file": "docs/phases/evidence/phaseB/mb_6_1.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseB/mb_6_1.json", ""),
        },
        "D-B4": {
            "decision_id": "D-B4",
            "summary": "mem.c TSan freelist/CAS/MADV_DONTNEED reclamation, atomic save staging/recovery, and safe shutdown UAF fix",
            **_ev("docs/phases/evidence/phaseB/mb_3_1.json"),
            "secondary_evidence_file": "docs/phases/evidence/phaseB/mb_3_2.json",
            "secondary_evidence_sha256": digests.get("docs/phases/evidence/phaseB/mb_3_2.json", ""),
        },
        "D-B5": {
            "decision_id": "D-B5",
            "summary": "Shared scoped FPCR (zero host leak, AFP disabled), fcw-aware wri*_c rounding, real tls_seh.c XMM/x87 CONTEXT, Phase-2 RtlUnwind, strict SafeSEH rejection",
            **_ev("docs/phases/evidence/phaseB/mb_1_1.json"),
        },
        "D-B6": {
            "decision_id": "D-B6",
            "summary": "Lock-free async-signal-safe SIGUSR2 flight recorder with 2s present / 30s startup watchdog, >33ms 5-bucket jank JSONL, verified via llvm-addr2line on TB323FU",
            **_ev("docs/phases/evidence/phaseB/mb_4_1.json"),
            "device_evidence_file": "docs/phases/evidence/phaseB/mb_6_2.json",
            "device_evidence_sha256": digests.get("docs/phases/evidence/phaseB/mb_6_2.json", ""),
        },
        "D-B7": {
            "decision_id": "D-B7",
            "summary": "L1-Mac Phase B gates promoted (pending_b_count=0), run_l1_mac.sh wrapper, 36 fault-injection cases + 7 positive controls",
            **_ev("docs/phases/evidence/phaseB/mb_5_2.json"),
        },
        "D-B8": {
            "decision_id": "D-B8",
            "summary": "On-device qa_sandbox playable smoke across S00 (IV clean new game), R2 (TLAD), and R5 (TBoGT) with 42/42 player vault files untouched",
            **_ev("docs/phases/evidence/phaseB/mb_6_3.json"),
        },
    }

    log_doc: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "phase": "B",
        "exit_tag": "v2.1-phaseB-exit",
        "readiness_after_phaseB": readiness,
        "closed_p0_after_phaseB": closed_p0,
        "open_p0_after_phaseB": len(OPEN_P0_GAPS),
        "open_p0_gaps": list(OPEN_P0_GAPS),
        "closed_p1_after_phaseB": closed_p1,
        "verified_shards_after_phaseB": verified_shards,
        "overall_status": "BLOCKED",
        "closed_gaps": list(CLOSED_GAPS),
        "partial_gaps": list(PARTIAL_GAPS),
        "evidence_digests": digests,
        "decisions": decisions,
    }
    return log_doc, missing


def update_progress_roadmap(roadmap_path: pathlib.Path) -> Tuple[bool, bool]:
    """Update docs/PROGRESS_ROADMAP.md idempotently. Returns (ok, changed)."""
    if not roadmap_path.is_file():
        return False, False

    original = roadmap_path.read_text(encoding="utf-8")
    text = original

    replacements: Tuple[Tuple[str, str], ...] = (
        (
            r"^- \*\*整体阶段进度\*\*：`\[[^\]]+\] \d+ / 7 阶段已封板`.*$",
            "- **整体阶段进度**：`[■■■■□□□□□□] 3 / 7 阶段已封板`（**Phase B 稳定性与黑匣子已正式封板**，下一步进入 **Phase C 画质大修**！）",
        ),
        (
            r"^- \*\*当前里程碑位置\*\*：`Phase 0 ✅` → `Phase A ✅` → .*$",
            "- **当前里程碑位置**：`Phase 0 ✅` → `Phase A ✅` → **`Phase B ✅`** → **🔜 即将进入 `Phase C`（画质大修）**",
        ),
        (
            r"^\| \*\*Phase B\*\* \|.*$",
            "| **Phase B** | ✅ 已完成 | `15/15` | `v2.1-phaseB-exit` | **彻底治好“玩着玩着画面卡死/闪退”**，并内置“2 秒卡死自动黑匣子” | 稳定性大跨越 |",
        ),
        (
            r"^\| \*\*Phase C\*\* \|.*$",
            "| **Phase C** | 🔜 **下一站** | `待规划` | — | **画质大修**：消除主角脸上和街景的阴影竖条纹/闪烁，画质接近主机级+ | **画面大升级** |",
        ),
        (
            r"^### (?:🔜|✅) Phase B：根治“玩着玩着突然卡死” \+ 装上自动黑匣子.*$",
            "### ✅ Phase B：根治“玩着玩着突然卡死” + 装上自动黑匣子（已完成 `15/15`）",
        ),
        (
            r"^### (?:⬜|🔜) Phase C：画质大修——消除阴影竖条纹、修复画面穿帮与渲染错误.*$",
            "### 🔜 Phase C：画质大修——消除阴影竖条纹、修复画面穿帮与渲染错误（下一步）",
        ),
    )

    for pattern, repl in replacements:
        new_text, count = re.subn(pattern, repl, text, count=1, flags=re.MULTILINE)
        if count == 0:
            return False, False
        text = new_text

    text = text.replace(
        "（共 `15` 个原子里程碑，待执行）",
        "（已完成 `15/15`，封板标签 `v2.1-phaseB-exit`）",
    )

    changed = text != original
    if changed:
        roadmap_path.write_text(text, encoding="utf-8")
    return True, changed


def main(argv: Optional[List[str]] = None) -> int:
    default_root = pathlib.Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Finalize GTA IV Recomp Y700 Phase B (MB.7.1)")
    parser.add_argument("--repo-root", type=pathlib.Path, default=default_root)
    parser.add_argument("--out", type=pathlib.Path, required=True, help="Output path for mb_7_1.json")
    parser.add_argument(
        "--decision-log",
        type=pathlib.Path,
        required=True,
        help="Output path for phaseB_decision_log.json",
    )
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    out_path = args.out if args.out.is_absolute() else (repo_root / args.out)
    log_path = args.decision_log if args.decision_log.is_absolute() else (repo_root / args.decision_log)
    roadmap_path = repo_root / "docs" / "PROGRESS_ROADMAP.md"

    clean_l0_ok, clean_l0_detail = run_clean_clone_l0(repo_root)
    cr_violations, cr_ok, cr_detail = run_cleanroom_audit(repo_root)
    decision_log, missing_evidence = build_decision_log(repo_root)

    evidence_ok = len(missing_evidence) == 0
    roadmap_ok, roadmap_changed = update_progress_roadmap(roadmap_path)

    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text(json.dumps(decision_log, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    overall_pass = clean_l0_ok and cr_ok and (cr_violations == 0) and evidence_ok and roadmap_ok
    report: Dict[str, Any] = {
        "schema_version": "2.1.0",
        "milestone": "MB.7.1",
        "phase": "B",
        "clean_clone_l0_pass": clean_l0_ok,
        "clean_clone_l0": clean_l0_detail,
        "cleanroom_violations": cr_violations,
        "cleanroom_audit": cr_detail,
        "evidence_files_hashed": len(decision_log["evidence_digests"]),
        "missing_evidence_files": missing_evidence,
        "roadmap_updated": roadmap_ok,
        "roadmap_changed": roadmap_changed,
        "decision_log_path": str(args.decision_log),
        "pass": overall_pass,
    }

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"[MB.7.1] pass={overall_pass} clean_clone_l0={clean_l0_ok} "
        f"cleanroom_violations={cr_violations} evidence_hashed={report['evidence_files_hashed']} "
        f"missing={len(missing_evidence)} roadmap_ok={roadmap_ok}"
    )
    return 0 if overall_pass else 1


if __name__ == "__main__":
    raise SystemExit(main())
