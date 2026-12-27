---
name: exec-phase
description: >-
  End-to-end phase execution workflow with Orchestrator-compatible model pinning, real-time checkbox
  updates, single-writer ledger protection, and zero-fake-PASS verification. Activate whenever the user
  asks to execute, implement, or run a phase plan (e.g., Phase B, Phase C, Phase D, Phase E, Phase F).
  Don't use for drafting or revising a phase plan (use plan-phase) or one-off bug triage (use pull-blackbox).
---

# Automated Phase Executor (`exec-phase`)

Execute the target `docs/phases/PHASE<Phase>_实施方案与里程碑清单.md` strictly from start to `--strict` exit seal. All repo-relative paths and commands assume CWD is `gta4-recomp/` (run `cd gta4-recomp` first if opened in parent folder `gta4recomp/`).

## 1. Orchestrator-First Execution & Explicit Worker Model Pinning
- If the active session already runs under **Orchestrator** (Planner + Executor), rely on Orchestrator natively for single-stream work instead of manually emulating planner/executor splits.
- Whenever fanning out via `invoke_subagent` or `/swarm`, **always pin `model` / `Model` explicitly** (never leave routine workers on heavy default models):
  - **Core Systems / AOT Lifter / ARM64 TSO / Vulkan / JNI / Concurrency**: `Gemini Carbon (High)`
  - **Python/Bash QA Tooling, Unit Tests, Fault Injection & Glue Code**: `Gemini Helium (High)`
  - **Read-Only Log Parsing, Evidence Summarization & Asset Checks**: `Gemini Helium (Medium)`
- **Concurrency & Budget Hygiene**: Cap parallel write workers to 2–4 **disjoint file sets** (or `workspace: "share"` when editing in parallel under `/swarm`), integrate changes before retiring finished workers, and keep sessions bounded (if approaching compaction or `> 150` steps, commit cleanly so a fresh session can resume from the ledger with zero context loss).

## 2. Real-Time Ledger & Verification Loop
- **Single-Writer Rule**: Only the coordinator updates checkboxes and progress tables in `docs/phases/PHASE<Phase>_实施方案与里程碑清单.md`.
- **Verify Before Check**: For each atomic item `M<Phase>.x.y`:
  1. Run its exact verification command (`exit 0` required; never use `|| true`).
  2. Confirm its evidence file is non-empty under `docs/phases/evidence/phase<Phase>/`.
  3. Immediately flip `- [ ]` to `- [x]` and update the §0.2 progress table.
  4. Run incremental audit:
     `python3 tools/qa/verify_phase_completion.py --phase <Phase> --plan docs/phases/PHASE<Phase>_实施方案与里程碑清单.md --gates docs/y700_gates_v2.json --evidence-dir docs/phases/evidence/phase<Phase> --scope ALL`
     and assert `invalid_checked_count == 0` and `registry_bijection_ok == true`.

## 3. Device, Vault & Commit Guardrails
- Always invoke device commands via `bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" ...'`.
- Always pass `userdata_profile=qa` on automated runs so `_y700_userdata/saves/` remains untouched.
- Keep routine `[Y700-DEVICE]` runs `<= 10 minutes` (`am force-stop com.gta4recomp` afterward) and pass `tools/android/y700_hil_cooldown_wrapper.sh` before `L2/L3` runs.
- After completing each parent milestone `M<Phase>.x`, run `python3 tools/audit/cleanroom_repo_audit.py` and `bash tools/qa/run_l0_ci.sh`, update the live progress count in `docs/PROGRESS_ROADMAP.md`, and create a local commit `feat(phase<Phase>): M<Phase>.x <summary>`. **Never `git push` unless asked.**
- Seal the phase only when non-circular `sha256sums.txt` and `verify_phase_completion.py --strict` exit `0`, update `docs/PROGRESS_ROADMAP.md` (marking the phase `✅` with its exit tag and advancing `🔜` to the next phase), and tag `v2.1-phase<Phase>-exit`.
