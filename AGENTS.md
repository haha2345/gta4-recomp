# GTA IV Recomp (Y700 Gen 5 Exclusive) — Workspace Rules

## 1. Single Source of Truth (SSOT) & Scope
- **Repo Root**: The git repository root is `gta4-recomp/`. If the current workspace CWD is the parent directory `gta4recomp/`, always `cd gta4-recomp` before running repo-relative commands or `git`.
- **Purpose**: Personal BYOG single-device static recompilation port of *Grand Theft Auto IV: The Complete Edition* (`v1.2.0.59`, `GTAIV.exe` `28,225,536` bytes, SHA-256 `409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC`). Strictly forbid redistributing lifted C chunks, compiled game binaries/APKs, or committing proprietary assets, saves, or signing keys.
- **Authoritative Specs**:
  - Player Progress Dashboard: `docs/PROGRESS_ROADMAP.md` (human-facing phase progress & in-game outcomes; keep updated whenever a phase is planned or sealed)
  - Master Plan Index & Modular Specs: `docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md` (slim index + phase routing + `DEC-01..11`) and `docs/specs/01..07` (read only the 1–2 topic specs relevant to the active phase)
  - Machine-Readable Gate Contract: `docs/y700_gates_v2.json` (locked at `schema_version: "2.1.0"`)
  - Active Phase Plans & Progress: inspect `docs/phases/` and `git tag -l "v2.1*"` for current sealed milestones.
- **Legacy Quarantine**: `docs/archive_rp6_legacy/` holds retired handheld blueprints. **Never** import `RP6`, `SD8 Gen 2`, `Adreno 740`, `Turnip`, or `1920x1080` assumptions into active code or plans.

## 2. Exclusive Target Hardware & ARM64 ISA Invariants (`TB323FU`)
- **Device**: 100% exclusively tailored to **Lenovo Legion Y700 Gen 5 (`TB323FU`)** on Android 16 (`API 36`, NDK `28.2.13676358`, 4 KB kernel page with `extractNativeLibs="true"`). Ignore all other Android devices.
  - **SoC**: Snapdragon 8 Elite Gen 5 (`SM8850P`) — Oryon `2x Prime (CPU 6,7)` + `6x Perf (CPU 0..5)`, **no Silver little cores**; **`192 KiB L1I + 96 KiB L1D` per core**, `12 MiB` shared L2 per cluster.
  - **GPU**: `Adreno (TM) 840` (`vendorID=0x5143`, `deviceID=0x44050A31`, system driver `0x8034A01F`, Vulkan 1.4; **no updatable Turnip driver support**). NDK 28.2 does not bundle `libVkLayer_khronos_validation.so` (must be fetched from official Khronos GitHub Android `arm64-v8a` releases).
  - **Display**: 8.8-inch 16:10 **`3040x1904`** (`30..165 Hz`, rounded corners `r=22px`, HDR `750 nit`). Match display modes dynamically by `3040x1904` + refresh rate + `Surface.setFrameRate(FIXED_SOURCE)` — **never hardcode `modeId`**.
- **Compiler & ISA Hard Line**: All Android ARM64 targets must compile with `-ffixed-x28` and `+nosve`. **`SVE`, `MOPS`, and `CSSC` instructions are strictly forbidden** (`SIGILL` on `TB323FU`). Always verify built `.so`/binaries with `bash tools/qa/check_y700_arm64_isa.sh`.

## 3. Verified On-Device Hardware & Vault Truths (Do Not Re-Litigate)
- **Tile Memory & D3D9 Caps**: `Heap[2]` (`14.24 MiB` `TILE_MEMORY_BIT_QCOM`) fits at most **2 transient slots** at `<=1520x952` (`hybrid_2slot`), falling back cleanly to `Type[9] + FDM` at higher resolutions while keeping `[VK_TILE_DEMOTE] == 0`. `VK_QCOM_tile_shading` is supported (`True`). Guest `Occlusion Query` and `SetGammaRamp` calls are empirically `0`.
- **Canonical Userdata Vault & QA Isolation**: Player saves, `launcher_prefs.json`, and `touch_profiles/` live exclusively in `<Y700_GAME_DIR>/_y700_userdata/saves/`. **All automated tests, benchmarks, and shard runs must pass `userdata_profile=qa` (`_y700_userdata/qa_sandbox/`) so player saves are never touched.**
- **Signing Hygiene**: Release keystore lives outside the repository (`$HOME/.gta4recomp/keystore/gta4_y700_local.jks` + macOS Keychain). Always compare APK signing certificates before `install -r` (`tools/android/deploy_y700.sh`); never silently uninstall.

## 4. Pure-Mac + Real-Y700 ADB & Thermal Guardrails (`DEC-11`)
- Windows builds, WSL2, Dozen, Lavapipe, Linux `qemu-aarch64`, and `y700-sim-kit` are **permanently retired**. Use macOS native ARM64 (`build/macos_host/smoke_test`, `gta4_host --backend=metal`) for fast offline pre-checks and real `TB323FU` over ADB for device verification.
- Every on-device shell command must run under `bash` after `source tools/android/_env.sh` and invoke `"$ADB"` (never bare `adb`). Any on-device toybox `sha256sum` invocation inside `.sh` scripts must carry `# [on-device-toybox]` on the same line to satisfy `tools/qa/run_l0_ci.sh`.
- **Thermal Protection**: Routine functional/visual device runs must auto-exit within **`<= 10 minutes`** (`GTA4_MAX_RUN_SECS<=600`) and `am force-stop com.gta4recomp` upon completion. Formal `L2/L3` runs must pass `tools/android/y700_hil_cooldown_wrapper.sh` (`batt_c <= 31.0°C`, `soc_c <= 42.0°C`). Never use synthetic `est_watts` or silent `CURRENT_AVERAGE` fallback to pass power gates.

## 5. External Paths & Core UX Invariants
- **External Paths**: Host game directory defaults to `../Grand Theft Auto IV-TCE` (`$GTA4_GAME_DIR`); device game directory defaults to `/sdcard/Download/GTAIV` (`$Y700_GAME_DIR`). External 154-save trilogy corpus resides in `..` (`$GTA4_SAVE_CORPUS_DIR`; note `'GTA4夜生活之曲全金牌全任务100%存档 .7z'` has a literal trailing space before `.7z` — always extract via `/usr/bin/bsdtar` argv list or `tools/qa/index_trilogy_save_corpus.py`, never `7z` CLI).
- **UX Invariants**:
  - **Decoupled 3D & 3K UI**: Regardless of 3D internal DRS / SGSRv2 render scale, UI, HUD, and `MiSans` text must composite at native **`3040x1904`** sharpness with 1:1 normalized touch hit-testing, `>=28px` corner inset, and zero visible desktop mouse cursor.
  - **Seamless Input Switching**: Connecting a physical controller must immediately hide virtual touch overlays and switch button prompts; disconnecting must restore touch controls instantaneously.
