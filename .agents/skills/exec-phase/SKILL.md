---
name: exec-phase
description: >-
  End-to-end phase execution workflow with strict Gemini model routing, real-time checkbox updates,
  single-writer ledger protection, and zero-fake-PASS verification. Activate whenever the user asks
  to execute, implement, or run a phase plan (e.g., Phase B, Phase C, Phase D, Phase E, Phase F).
---

# Automated Phase Executor (`exec-phase`)

Execute the target `docs/phases/PHASE<Phase>_实施方案与里程碑清单.md` strictly from start to `--strict` exit seal.

## 1. Subagent Model Routing
- **Core Systems / AOT Lifter / ARM64 TSO / Vulkan / JNI / Concurrency**: `invoke_subagent` with `Model: "Gemini Carbon (High)"`
- **Python/Bash QA Tooling, Unit Tests, Fault Injection & Glue Code**: `invoke_subagent` with `Model: "Gemini Helium (High)"`
- **Read-Only Log Parsing, Evidence Summarization & Asset Checks**: `invoke_subagent` with `Model: "Gemini Helium (Medium)"`
- Ensure parallel write workers operate on **disjoint file sets** (or isolated workspaces) so two workers never edit the same source file simultaneously.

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
- After completing each parent milestone `M<Phase>.x`, run `python3 tools/audit/cleanroom_repo_audit.py` and `bash tools/qa/run_l0_ci.sh`, then create a local commit `feat(phase<Phase>): M<Phase>.x <summary>`. **Never `git push` unless asked.**
- Seal the phase only when non-circular `sha256sums.txt` and `verify_phase_completion.py --strict` exit `0`, then tag `v2.1-phase<Phase>-exit`.
