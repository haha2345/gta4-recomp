---
name: plan-phase
description: >-
  Automated 4-step funnel workflow for planning any GTA IV Recomp Y700 implementation phase
  (e.g., Phase B through Phase F) using pure Gemini model tiering without manual model switching.
  Activate whenever the user asks to plan, design, or draft a phase implementation plan or milestone checklist.
  Don't use for executing an already-approved phase plan (use exec-phase) or diagnosing a single on-device bug (use pull-blackbox).
---

# Automated 4-Step Funnel Phase Planner (`plan-phase`)

Execute all 4 stages end-to-end in a single run without asking the user to switch models manually. All repo-relative paths and commands below assume CWD is `gta4-recomp/` (run `cd gta4-recomp` first if the workspace is opened in parent folder `gta4recomp/`).

> **Delegation Tool Note**: Use `invoke_subagent` (not `run_workflow`) whenever exact model strings (`Gemini Helium (Medium)`, `Gemini Carbon (High)`, `Gemini Neon (High)`) are required, because `run_workflow` only supports coarse model aliases (`flash_lite`/`flash`/`pro`).

## Step 1: Parallel Read-Only Reconnaissance (`Gemini Helium (Medium)`)
Launch 2–4 parallel read-only `research` subagents via `invoke_subagent` with `Model: "Gemini Helium (Medium)"` to gather ground-truth facts only (forbid drafting prose plans in Step 1):
1. Audit upstream requirements in the slim master index `docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md`, **only the 1–2 `docs/specs/*.md` files mapped to the target phase** (do not load unrelated specs), `docs/y700_gates_v2.json`, `docs/phases/phase0_mac_build_and_lift_drift.json`, and prior `docs/phases/evidence/*/phase*_decision_log.json`.
2. Inspect exact current source files, line numbers, symbols, CMake targets, and scripts in scope for the target phase.
3. Return a compact structured factual ledger (verified `file:line`, existing behaviors, missing pieces, and gate dependencies).

## Step 2: Single-Brain Architecture & Draft (`Gemini Carbon (High)`)
Using a single `Gemini Carbon (High)` pass (either directly or via one dedicated architect subagent):
1. Lock all phase engineering decisions (`D-<Phase>1..N`) with explicit rejected alternatives.
2. Order parent milestones (`M<Phase>.0..K`) as a conflict-free DAG, strictly isolating `[MAC-HOST]`, `[Y700-DEVICE]`, and `[EXIT-GATE]` tags (never mix tags within a parent milestone).
3. **Value-First Sizing (Phase B–F)**: Target **12–18 high-value atomic milestones** rather than bureaucratic 40+ item checklists; prioritize user-visible gameplay/stability wins early and include an end-of-phase real-device playable smoke check.
4. Write the draft to the conversation scratch directory (`scratch/phase_<Phase>_draft.md`).

## Step 3: Cold-Start Red-Team Audit (`Gemini Neon (High)`)
Invoke a **fresh, blank-context** `research` subagent with `Model: "Gemini Neon (High)"`:
1. Pass **only** the Step 1 factual ledger, the Step 2 draft, and the target `docs/y700_gates_v2.json` contract — omit Step 2's reasoning chain to prevent confirmation bias.
2. Prompt it as an adversarial reviewer assuming the plan will break on `TB323FU` or macOS: hunt for race conditions, deadlocks, unverified guest VAs, Bash 3.2 / BSD CLI incompatibilities, player-save clobbering, missing fault-injection controls, and fake-PASS loopholes.
3. Require a concise defect list (`BLOCKER` / `MAJOR` / `MINOR`) with concrete fixes, not a full rewrite.

## Step 4: Final Lightweight Plan & Script Extraction (`Gemini Carbon (High)`)
Integrate all valid red-team fixes and write `docs/phases/PHASE<Phase>_实施方案与里程碑清单.md`:
1. **Context-Window Hygiene**: Keep the plan markdown concise and scannable (target `< 20 KB`). Whenever a milestone requires multi-line verification or fault-injection logic, place it in a standalone pure-stdlib script under `tools/qa/` instead of giant inline `python3 -c` strings.
2. **1:1 Machine Bijection**: Ensure every `- [ ] M<Phase>.x.y [TAG]` checkbox in §0.3 has a matching entry in the `phase<Phase>-registry` JSON block, and include `M<Phase>.0.1` to register `<Phase>` in `tools/qa/verify_phase_completion.py`.
3. **Sync Player Dashboard & Pre-Flight Check**: Update the target phase row in `docs/PROGRESS_ROADMAP.md` (linking the new checklist and milestone count), then run `bash tools/qa/run_l0_ci.sh` and `python3 tools/audit/cleanroom_repo_audit.py` from `gta4-recomp/` before presenting the finished plan to the user.
