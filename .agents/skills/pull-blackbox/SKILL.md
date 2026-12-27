---
name: pull-blackbox
description: >-
  Hands-free on-device freeze, frame-drop (jank), and visual bug diagnosis workflow for Y700 (TB323FU).
  Activate whenever the user casually reports a hang, freeze, stutter, crash, high wattage, or rendering
  glitch after playing on the tablet, without requiring technical jargon from the user.
  Don't use for full phase planning (use plan-phase) or multi-milestone phase execution (use exec-phase).
---

# Y700 Flight-Recorder Blackbox Pull & Surgical Repair (`pull-blackbox`)

When the user reports an on-device issue (e.g., "刚玩的时候卡死了", "开车掉帧", "画面不对"), diagnose from hardware telemetry and blackbox dumps automatically—never guess or ask the user for technical terms. All repo-relative paths and commands assume CWD is `gta4-recomp/` (run `cd gta4-recomp` first if opened in parent folder `gta4recomp/`).

## Step 1: Harvest Device Blackbox & Telemetry (`Gemini Helium (Medium)` or Direct Bash)
Run a single read-only harvest script under `bash` after `cd gta4-recomp && source tools/android/_env.sh` using `"$ADB"`:
1. Check `${Y700_GAME_DIR:-/sdcard/Download/GTAIV}/_y700_userdata/telemetry/` and pull any available blackbox artifacts into `/tmp/gta4_blackbox_pull/` (`hang_dump_*.json`, `jank_spike_*.jsonl`, `crash_dump_*.json`, and power/frame `.jsonl` rings).
2. Always capture baseline Android runtime evidence (works even before Phase B WP-B4 flight recorder is installed):
   - `dumpsys activity exit-info com.gta4recomp` and `dumpsys meminfo com.gta4recomp`
   - `logcat -d` filtered for `GTA4Native`, `GTA4JNI`, `GTA4Vault`, `GTA4_Telemetry`, `RP6_TELEM`, `Adreno`, `DEBUG`, and `ANR in com.gta4recomp`
3. If the user mentioned a visual glitch, list `/sdcard/Pictures/Screenshots/` and `/sdcard/Movies/` (sorted by mtime) and pull the latest screenshot/clip into the conversation scratch folder for visual inspection via `read_file`.

## Step 2: Symbolicate & Pinpoint Root Cause (`Gemini Carbon (High)`)
1. **For Hangs / Freezes**: Inspect `hang_dump_*.json` / backtraces (or ANR/exit-info stacks) to identify which thread stalled (Main/Guest, Render/Vulkan, `pgStreamer`, or Audio), symbolize ARM64 `PC/LR` via `$NDK_TOOLCHAIN_BIN/llvm-addr2line` against unstripped build artifacts, and check guest `EIP`/`VA`, held locks, or stalled Vulkan fences/semaphores.
2. **For Frame Drops / Jank**: Attribute `>33ms` spikes across `pso_misses`, streaming `pread`/`zlib-ng` stalls, CPU hotspot contention, `therm_stage` throttling, or unintended DRS/refresh-rate oscillation.
3. **For Visual Glitches**: Cross-check active shader hash, RT format/barrier layout, viewport/UI scale decoupling (`3040x1904` UI vs 3D DRS), and shadow cascade bias.

## Step 3: Minimal Fix & On-Device Verification
1. Apply a targeted fix with minimal blast radius (never work around bugs by degrading core visuals or silently disabling features).
2. Build and verify `SVE=0 MOPS=0 CSSC=0` via `bash tools/qa/check_y700_arm64_isa.sh`.
3. Deploy via `bash tools/android/deploy_y700.sh` (verifying signing certificate match so player saves are preserved) and run a short (`<= 3 min`) `userdata_profile=qa` verification pass to confirm the hang/spike/glitch is eliminated.
