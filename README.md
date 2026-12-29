# gta4-recomp

> **Grand Theft Auto IV: The Complete Edition (v1.2.0.59)** — **x86-32 Static Recompilation (AOT)** project for **Android ARM64 (Lenovo Legion Y700 Gen 5 / Adreno 840 Vulkan 1.4)**, **macOS Apple Silicon (M1–M4 / Direct Metal + MetalFX)**, and **Linux x86_64**.
>
> **《侠盗猎车手 IV：完整版》(v1.2.0.59)** 的 **x86-32 静态重编译（AOT）** 工程 —— 面向 **Android ARM64（联想拯救者 Y700 五代 / Adreno 840 Vulkan 1.4）**、**macOS Apple Silicon（M1–M4 / Direct Metal + MetalFX）** 与 **Linux x86_64** 的原生高性能移植仓库。

![Platform](https://img.shields.io/badge/Platform-Android%20ARM64%20%7C%20macOS%20Apple%20Silicon%20%7C%20Linux%20x86__64-0288D1)
![Target](https://img.shields.io/badge/Target-Y700%20Gen5%20(3040x1904%2060%2F90Hz)%20%7C%20Apple%20M4%20(2560x1664%2060Hz)-2E7D32)
![Graphics](https://img.shields.io/badge/Graphics-Stock%20Adreno%20Vulkan%201.4%20%7C%20Direct%20Metal%20%2B%20MetalFX-EF6C00)
![Policy](https://img.shields.io/badge/Policy-Strict%20BYOG%20Clean--Room-546E7A)

**[简体中文](#-简体中文指南) | [English](#-english-guide)**

> [!IMPORTANT]
> **Strict BYOG & Clean-Room Compliance / 严格 BYOG 与洁净室合规声明**
>
> This repository contains **NO** original game binaries (`GTAIV.exe`), game assets (`*.rpf`, `*.img`, `*.wtd`, `*.gxt`, `*.bik`), commercial font files (`*.ttf`, `*.otf`, `MiSans*.zip`), generated lifted sources (`generated/`), build artifacts (`build/`), or signing keystores (`*.jks`). All binary analysis is strictly bounded to the legitimate PE `.text` section (`RVA 0x00001000..0x00A72EFA` / `VA 0x00D91000..0x01802EFA`, CRT entry `0x0178922B`), never touching `RVA >= 0x00A72F00`, DRM/wrappers, or `.asi` plugins. Users must provide their own legal PC copy of *Grand Theft Auto IV: The Complete Edition* (v1.2.0.59).
>
> 本仓库**不包含任何原版游戏二进制（`GTAIV.exe`）、资源包（`*.rpf` / `*.img` / `*.wtd` / `*.gxt` / `*.bik`）、商业字体（`*.ttf` / `*.otf` / `MiSans*.zip`）、重编译生成代码（`generated/`）、构建产物（`build/`）或签名私钥（`*.jks`）**。所有二进制分析严格限定于合法 PE `.text` 段（`RVA 0x00001000..0x00A72EFA` / `VA 0x00D91000..0x01802EFA`，CRT 入口 `0x0178922B`），严禁触及 `RVA >= 0x00A72F00`、任何 DRM/保护壳或 `.asi` 插件。开发者需自备合法的 PC 版《GTA IV: The Complete Edition》（v1.2.0.59）。

---

## 🇨🇳 简体中文指南

### 目录

- [1. 项目概览与三端架构](#1-项目概览与三端架构)
- [2. 实测性能与核心特性](#2-实测性能与核心特性)
- [3. 系统数据流与仓库结构](#3-系统数据流与仓库结构)
- [4. 环境准备与从零构建指南](#4-环境准备与从零构建指南)
- [5. 常用验证命令与开发规范](#5-常用验证命令与开发规范)
- [6. 设计文档导航](#6-设计文档导航)

### 1. 项目概览与三端架构

本项目将 `GTAIV.exe`（v1.2.0.59，32-bit x86 PE，`ImageBase = 0x00D90000`，`28,225,536` bytes）的用户态机器码静态提升为可优化的 C11 代码（`47,330` 函数、`2,826,979` 指令、`2,615` 跳转表、`3,727` 个 MSVC RTTI 类、`256` 个 C 分片 + 分发表，`0 RECOMP_TODO`），并与 Clean-Room C/C++ 运行时（21 个 Win32 DLL / 329 个静态导入 HLE）在 Clang ThinLTO 下静态链接，完全绕过 Box64 / Winlator / WineD3D 动态转译。

目前原生支持三大平台目标：

1. **Android ARM64 旗舰 — 联想拯救者 Y700 五代（`TB323FU`，骁龙 8 Elite Gen 5 `SM8850P` Oryon 2+6，Adreno 840 Vulkan 1.4，8.8" `3040×1904` 16:10，Android 16）**
   - **原生直连 `D3D9 → Stock Adreno Vulkan 1.4` 后端**（`vulkan_adreno_core.cpp`、`vulkan_adreno_ops.cpp`、`vulkan_shader_spv.cpp`、`sm3_ir.cpp`）：无需 Mesa Turnip / `libadrenotools` 即可直跑系统 `libvulkan.so`；保留 `DXVK-Native` 仅作按需 `dlopen("libdxvk_d3d9.so")` 调试回退（`DT_NEEDED libdxvk_d3d9.so == 0`）。
   - **Adreno 840 深度硬件管线**：
     - `Heap[2] (VK_EXT_tile_memory_heap) + Type[9] LAZILY_ALLOCATED` 混合 G-Buffer 瓦片融合（`[VK_TILE_DEMOTE] == 0`）与 `VK_EXT_fragment_density_map`（外圈 2×2 可变着色）。
     - `32 MiB` 持久化共享 `VkBuffer` Slab 零 syscall 子分配 + `64 MiB` `QF[1]` 异步 DMA 环（Timeline Semaphore + `f.pre_cmd` QFOT，`128` 项 / `8 MiB` 批处理）+ 懒建 `srv_view_srgb`。
     - 完整动态阴影与水体精度：修复 `spsc_vk_set_rt` 视口同步（恢复白天与夜间车灯动态投射阴影）、变体门控硬件先比较后过滤 PCF、豁免 `INTZ`/深度采样器 FP16 截断（消除岸边水面等深线阶梯色带）、融合 Pass 内延迟 `CmdCopyImage(INTZ_1 -> INTZ_2)`（修复 `dl54` 黑车与模糊广告牌）。
     - 真实 `VK_QUERY_TYPE_OCCLUSION` 遮挡查询、`GetRenderTargetData` 回读与 `USAGE_AUTOGENMIP` Mipmap 链（打通阳光遮挡与手机拍照任务）。
     - **2-Pass 时域 `SGSR v2` + `FSR 1.0 (FP16)` 超分**，配合原生 `3040×1904` 3K HUD 与圆形 `CRadar` 独立 UI RenderPass（0 方角暗框、0 亮边）。
   - **异构调度、PGO 与 BOLT 机器码重排**：
     - `16 MiB` 无锁 SPSC 命令环驱动独立 `GTA4_VkEnc`（`CPU 5`）与 Oryon Prime `GTA4_Main`/`GTA4_Render`（`CPU 6/7`），三线程 `pthread_getcpuclockid` 关键路径 ADPF 锁频，配合 `120 Hz` 2:1 `VK_GOOGLE_display_timing` 节拍。
     - 设备端洁净室缓存 `shaders_v1.g4spv`（节流落盘，消除 54 MB 反复重写）与 `gta4_vk_recipes_v1.g4vk` 零 Miss 预热。
     - 覆盖全三部曲 7 场纯 3D 剖面的 LLVM IR PGO + NDK `28.2.13676358` `llvm-bolt`（`ext-tsp` + `cdsort` + `split-functions` + `split-all-cold` + `icf=1`）+ `MADV_HUGEPAGE` 双可执行段，全 APK 5/5 `.so` `SVE_TOTAL == 0`。
     - 稳定性加固：有界 `wait_fence_bounded` + `g_ctx_device_lost`、`GTA4_MAX_CS` 溢出告警、`k32_GetOverlappedResult` 停机守卫与 `CLOCK_MONOTONIC` 条件变量、每缓冲独立 AudioDMA 卡死计时器与 SPSC futex 原子位修复。
   - **移动端原生化体验与运维韧性（Phase D）**：
     - 暗色横屏启动器（`GTA IV Recomp (Y700)`）内置三步 BYOG 引导与着色器预热进度条、独立 `:switch` 进程三部曲一键秒切（彻底清零 4 GiB `.bss`/堆）、双 C 口旁路供电多信号校验、`alsoft_y700.conf` 与 `PC ↔ Mac ↔ Y700` 外部保险箱存档互通（`_y700_userdata/saves/`，5 份滚动 `.bak.1..5` 原子快照 + `GTA4RP6C` v1/v2 向后兼容）。
     - Android 16 音频与生命周期合规：4 位原子暂停掩码（`LIFECYCLE/SURFACE/FOCUS/NOISY`）、`AudioFocusRequest`（`-12 dB` 压低）、`ACTION_AUDIO_BECOMING_NOISY` 断耳 `<100 ms` 静音与 `isSink` 路由热切、`-1.0 dBTP` $C^1$ 软限幅防削波；`ANativeWindow` 引用计数与退役队列防超时死锁，端到端热恢复 `< 20 ms`。
     - 上下文感知触控（`r=22px` 圆角安全内缩 `>=28px` + `PointerIcon.TYPE_NULL` 零鼠标指针）：直按 `3×4` 手机拨号盘、长按呼出 9 类武器轮盘与 23 台官方电台轮盘、三部曲 6 大真实 `.sco` 小游戏（保龄球/台球/飞镖/高尔夫/掰手腕/夜店热舞）专属触控面板、陀螺仪精细瞄准、双路线性马达震动（`CombinedVibration` / `VibrationEffect.startComposition`）与蓝牙/USB 手柄零延迟热切换；全 5 份三部曲 WTD 按键哈希扫描（`GTA4_BTN_HASH_CAP=512`）与独立 `crashes/` 异步安全崩溃采集 + `onTrimMemory()` 内存回收。
   - **PGO+BOLT 两阶段流水线、90 Hz 高刷解耦与三档能效 SOP（Phase E，`vc=6`）**：
     - 全链路 `-ffixed-x28`（`gta4_runtime` + `gta4recomp` + 256 个重编译分片，`L_*` 函数内 `x28`/`w28` 写指令 `== 0`）与链接期 IC 槽位哨兵（`gta4_abi_ic_slots_{8192,16384}`）。
     - **Stage-1 三包物理隔离构建**（`build_phaseE_stage1.sh`）：独立构建 `ic256k`（`16384` 槽 `256 KiB`）、`ic128k`（`8192` 槽 `128 KiB`，真机 `simpleperf` L1D 缓存 A/B 裁决）与 `pgo-gen`（强锚定 3 项 `__llvm_profile_*` 符号，采集全三部曲 3D `.profraw`）；**Stage-2 强制 BOLT**（`GTA4_REQUIRE_BOLT=1`，`gen_bolt_fdata_from_pgo.py` → NDK `28.2` `llvm-bolt` 产出 `y700Prod` 与 `y700VvlAudit`，并通过 `audit_android_arm64_elf.sh --phase E --require-pgo-bolt` 校验 `.note.bolt_info`、post-BOLT `L_*` `x28_writes == 0` 与 `RWE == 0`）。
     - **90 Hz 物理/过场解耦与三档运行模式 SOP**：`8` 项 `override_phaseE_*` 高帧率物理/死亡动画钩子 + EFLC `.sco` QTE 谓词（`60 vs 90 Hz` 漂移 `< 3.0%`）、`vkGetPastPresentationTimingGOOGLE` 4 批排空与 `131072` 环监控；`Eco`（50% `1520×952` + SGSR v1，拔线双库仑计 SOP `< 6.5 W`）、`Balanced`（56% `1702×1066` + SGSR v2，`<= 7.0 W`）与 `Turbo`（双 C 口 `BYPASS_ACTIVE` `|I| < 50 mA` 解锁 `90 Hz` + SGSR v2 + 热/DRS 闭环退档 `60 Hz`）。

2. **macOS Apple Silicon（M1–M4 ARM64）— Direct `D3D9 → Native Metal + MetalFX`**
   - 内置 DXBC SM3.0 → DualBank FP16 MSL 转译器（`2,354/2,354` 游戏内着色器离线零错误预编译）、4 档 MetalFX 动态分辨率缩放 + Retina HUD 分离合成。
   - `16 MiB` 无锁 SPSC `GTA4_MtlEnc`、异步冷 PSO 编译、`G4PR` 配方预热、`20` 项 ARM64 NEON 热点覆盖（`max_ulp = 0`）、ThinLTO + LLVM IR PGO，支持独立签名 `.app` 打包与离线存档互通。

3. **Linux x86_64 宿主与自动化 QA**
   - `gta4_host` 原生宿主、86 项双架构 `smoke_test`、`gta4_metal_selftest`、`gta4_neon_override_test`（27 套件 / 26,000 用例）与 18 项本地门禁总控脚本 `tools/qa/run_all_local_gates.sh`。

### 2. 实测性能与核心特性

#### 2.1 Y700 五代（Adreno 840，默认 `1520×952 → SGSR v2 → 3040×1904`，`120 Hz` 2:1 锁 `60 Hz`）

| 场景（提交 `b7917b9` 基线，`ShadowQuality=1`） | 平均 FPS | 最低 FPS | P99 (ms) | `pso_misses` | `stutters` | `[VK_TILE_DEMOTE]` / VUID | 机身 `skin_c` |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: |
| `bench_iv`（GTA IV 飞跃基准） | **60.00** | **60.00** | **16.78** | **0** | **0** | `0 / 0` | `31.1–31.9°C` |
| `bench_tlad`（TLAD 双摩托基准） | **60.00** | **60.00** | **17.11** | **0** | **0** | `0 / 0` | `31.5–32.3°C` |
| `r1_dock`（IV 夜景港口水面） | **60.00** | **60.00** | **16.77** | **0** | **0** | `0 / 0` | `37.4–38.0°C` |
| `r2_rain`（TLAD 时代广场暴雨） | **60.00** | **60.00** | **17.27** | **0** | **0** | `0 / 0` | `35.6–36.2°C` |
| `r3_heli`（IV 高架/天际线） | **60.00** | **60.00** | **17.12** | **0** | **0** | `0 / 0` | `36.4–36.8°C` |
| `r4_city`（TLAD 时代广场白昼） | **60.00** | **60.00** | **16.76** | **0** | **0** | `0 / 0` | `38.2–38.7°C` |
| `r6_eflc`（TBoGT 时代广场夜景） | **60.00** | **60.00** | **16.77** | **0** | **0** | `0 / 0` | `36.6–37.0°C` |

> **说明（Batch 1–3 提交 `5545d51` 更新）**：在 `5545d51` 彻底修复动态阴影裁剪（恢复白天车辆/人物/路灯阴影与夜间车灯剪影阴影）、消除岸边水面等深线色带并统一 Xbox 按键极性后：夜间 `star_junction_night`（`NightShadows=1`）仍保持 **`60.0 FPS / 16.7 ms P99`**；阴影质量已按三档单调统一（`Preset={0,1,2}` 默认 `ShadowQuality={1,2,3}` / `512/1024/2048`；`GTA4_HIGH_RES_SHADOWS=0` 统一强制 `{1,1,1}` `512` 稳锁 60 FPS；`GTA4_HIGH_RES_SHADOWS=1` 升为 `{2,3,3}` `1024/2048/2048`）。`Eco` 电池档功耗甜点约 `4.32–4.65 W`；锁屏/切后台交换链热恢复仅 `1.47 ms`。

#### 2.2 macOS Apple Silicon (M4 `2560×1664` Ultra，Algonquin `Benchmark.cli`)

| 优化阶段 | 平均 FPS | 关键说明 |
| :--- | :---: | :--- |
| `dxvk-native` + `MoltenVK`（基线） | `23.43 FPS` | 多层 Vulkan 转译 |
| Direct Native Metal + MetalFX + HUD 分离 | `42.34 FPS` | 直连 Apple GPU |
| Tier 1–2（`--drs=auto` 动态缩放） | `64.30 FPS` | ConstRing + DualBank FP16 + TBDR + 4 档 DRS |
| Tier 1–4 + Async SPSC + Top-20 NEON + PGO | **`65.30 FPS`** | `d3d9.avg_fps = 72.31`、`pso_misses = 0` |

### 3. 系统数据流与仓库结构

```mermaid
flowchart LR
    BYOG["BYOG Local Input (GTAIV.exe + Data + MiSans)"] --> LIFT["tools/lift (47,330 funcs to 256 C11 chunks)"]
    BYOG --> BAKE["tools/font_baker (MiSans Atlas + Metrics)"]
    LIFT --> RT["runtime (core, win32 HLE, rage_fixes, native_overrides)"]
    BAKE --> RT
    RT --> VK["Android: Stock Adreno Vulkan 1.4 (SPSC + Tile Fusion + SGSR v2)"]
    RT --> MTL["macOS: Direct Metal + MetalFX + SPSC"]
    RT --> LIN["Linux: DXVK-Native / Lavapipe"]
    RT --> MEDIA["OpenAL Soft AAudio + FFmpeg Bink/WMV + SDL2 Touch/Gamepad"]
```

| 路径 | 职责说明 |
| :--- | :--- |
| `analysis/` | Clean-Room 静态分析元数据（不含原始 PE 字节） |
| `tools/lift/` | `export_gta4_cfg.py`、`gta4_lift.py`、`optimize_chunks_p0.py`、`build_lifted.sh` |
| `tools/font_baker/` | `bake_misans.py`、`verify_misans_coverage.py` |
| `tools/asset_check/` | `verify_gta4_assets.py` |
| `tools/audit/` | `cleanroom_repo_audit.py`（Tier 0 洁净室检查） |
| `tools/android/` | 依赖构建、`build_android_arm64.sh`、`build_apk.sh`（`vc=6` + PGO + `GTA4_REQUIRE_BOLT` + ISA 校验）、`build_phaseE_stage1.sh`、`gen_bolt_fdata_from_pgo.py`、`deploy_y700.sh`、`run_y700_multiscene.sh` |
| `tools/macos/` | `setup_macos_deps.sh`、`build_macos_deps.sh`、`build_macos.sh`、`pgo_train.sh`、`precompile_metal_shaders.mm`、`package_macos_release.py` |
| `tools/qa/` | `run_all_local_gates.sh`、`ui_ergonomics_audit.py`、`run_trilogy_regression.py` |
| `runtime/core/` | 4 GiB 客户机内存窗口、PE 加载器、TLS/SafeSEH、16384-slot 间接跳转内联缓存分派 |
| `runtime/d3d9_bridge/` | `d3d9_shim.c`、`vulkan_adreno_{backend.h,core.cpp,ops.cpp}`、`vulkan_shader_spv.*`、`sm3_ir.*`、`metal_backend.mm`、`metal_shader.cpp`、`dxvk_backend.cpp`（按需加载）、`rp6_glyphs.*`（只读 WTD 按键哈希极性同步） |
| `runtime/native_overrides/` | `rage_hotspots_neon.cpp`（Top-20+ NEON）、`rage_hash_math.cpp`、`rage_font.cpp`、`zlib_ng_bridge.c`、`crt_overrides.c` |
| `runtime/rage_fixes/` | `rage_fixes.cpp`（60+ FPS 物理/QTE/镜头/手机 `state=5`/16:10 适配）、`vfs_hud_scaler.cpp` |
| `runtime/win32/`, `audio/`, `video/`, `input/`, `vcomp/` | 21 DLL HLE、OpenAL Soft AAudio/EAX、FFmpeg 6.1.2、SDL2 触控/手柄、Y700 五代 (`TB323FU`) Oryon ADPF 调度 |
| `android/` | `MainActivity.kt`、`EpisodeSwitchActivity.kt`（`:switch`）、`UserDataVault.kt`、`TouchControlConfig.kt`（v4）、`TouchOverlayView.kt`、`TouchEditorOverlay.kt`、`ControllerRemapDialog.kt`、`jni_bridge.cpp`、`CMakeLists.txt` |
| `host_pc/`, `tests/` | `main.c`、`smoke_test.c`（86 项）、`gta4_metal_selftest.cpp`、`gta4_neon_override_test.cpp`（27 套件）等 |
| `docs/` | `Y700_商业上线差距审计与超越级全内容闭环实施方案.md`、`y700_gates_v2.json`、`phases/`（旧版 RP6 蓝图已归档至 `docs/archive_rp6_legacy/`） |

### 4. 环境准备与从零构建指南

#### Step 1：自备 BYOG 游戏与字体目录、烘焙资产并静态提升

准备合法 PC 版 **GTA IV: The Complete Edition (v1.2.0.59)**（`GTAIV.exe` 大小 `28,225,536` bytes，SHA-256 `409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC`），并在游戏目录下放入 `MiSans.zip` 与 `MiSans_Latin.zip`：

```bash
git clone https://github.com/haha2345/gta4-recomp.git
cd gta4-recomp

GAME_DIR="/path/to/Grand Theft Auto IV-TCE"
python3 tools/asset_check/verify_gta4_assets.py --game-dir "$GAME_DIR"
python3 tools/font_baker/bake_misans.py --game-dir "$GAME_DIR"
python3 tools/font_baker/verify_misans_coverage.py --game-dir "$GAME_DIR" --assets-dir build/assets

export GTA4_PE_PATH="$GAME_DIR/GTAIV.exe"
bash tools/lift/build_lifted.sh
```

#### Step 2：Android ARM64（Y700 五代 / Adreno 840，NDK `28.2.13676358` + API `36`）

```bash
# 拉取并编译第三方依赖（zlib-ng, OpenAL Soft, FFmpeg, SDL2, 可选 DXVK-Native）
bash tools/android/setup_third_party.sh
bash tools/android/build_zlib_ng.sh
bash tools/android/build_openal_soft.sh
bash tools/android/build_ffmpeg.sh
bash tools/android/build_sdl2_dxvk.sh

# Phase E Stage-1：隔离构建 ic256k / ic128k / pgo-gen 三包并执行 x28 + ISA ELF 审计
bash tools/android/build_phaseE_stage1.sh --json docs/phases/evidence/phaseE/e32.json

# Stage-2：基于真机合并 profdata 构建强制 BOLT Release APK（vc=6）并执行 Post-BOLT 审计
GTA4_PGO_MODE=use \
GTA4_PGO_PROFDATA="$PWD/build/pgo/gta4_y700_full.profdata" \
GTA4_ENABLE_BOLT=1 \
GTA4_REQUIRE_BOLT=1 \
bash tools/android/build_apk.sh
bash tools/qa/audit_android_arm64_elf.sh --phase E --require-pgo-bolt build/android_arm64/gta4-recomp-y700.apk
# 产物：build/android_arm64/gta4-recomp-y700.apk

# 部署到 Y700 并执行多场景验证（支持 --fps 60|90|120、--power 0|1|2）
bash tools/android/deploy_y700.sh
bash tools/android/run_y700_multiscene.sh --scene all --fps 60 --power 1 --max-run-secs 135
```

#### Step 3：macOS Apple Silicon（ARM64 Direct Metal）

```bash
bash tools/macos/setup_macos_deps.sh
bash tools/macos/build_macos_deps.sh
bash tools/macos/build_macos.sh --pgo-use

# 可选：打包独立签名 .app 与归档（不含版权游戏资产）
python3 tools/macos/package_macos_release.py --version v1.0.0
```

#### Step 4：Linux x86_64 宿主编译与本地门禁

```bash
cmake -S . -B /tmp/gta4_host_build -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gta4_host_build --target smoke_test gta4_host -j "$(sysctl -n hw.ncpu)"
/tmp/gta4_host_build/smoke_test "$GAME_DIR"

# 或运行全部本地自动化门禁
bash tools/qa/run_all_local_gates.sh "$GAME_DIR"
```

### 5. 常用验证命令与开发规范

```bash
# Clean-Room 洁净室审计（提交前必跑，必须 0 violations）
python3 tools/audit/cleanroom_repo_audit.py

# macOS Host 三项回归单测
./build/macos_host/smoke_test "$GAME_DIR"       # 86/86 PASS
./build/macos_host/gta4_metal_selftest          # Direct Metal / MetalFX / SPSC / G4PR PASS
./build/macos_host/gta4_neon_override_test      # 27/27 PASS (26,000 cases, max_ulp=0)
```

- **ARM64 SVE 禁令**：APK 内全部 `lib/arm64-v8a/*.so` 必须保持 `SVE_TOTAL == 0`（`build_apk.sh` 自动通过 `llvm-objdump` 强制校验）。
- **新增 Native Override**：在 `runtime/native_overrides/` 添加覆盖函数后，须同步在 `tools/lift/gta4_lift.py` 注册并重跑 `bash tools/lift/build_lifted.sh`。
- **真机热安全**：单次实测建议 `<= 10 min`，结束后立即 `am force-stop com.gta4recomp` 并保持电池 `< 36.0°C` / 机身 `< 40.0°C`。

### 6. 设计文档导航

| 文档 | 内容 |
| :--- | :--- |
| [docs/PROGRESS_ROADMAP.md](docs/PROGRESS_ROADMAP.md) | **玩家视角总进度看板与每阶段游玩体验路线图（无工程黑话，日常看这份即可）** |
| [docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md](docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | **Y700 五代（`TB323FU`）精简总控索引、阶段路由与 `DEC-01..11`（详细工程细则见 `docs/specs/01..07`）** |
| [docs/y700_gates_v2.json](docs/y700_gates_v2.json) | 机器可读 4 级硬退出门禁、154 存档检查点 Benchmark 与黑匣子契约（`2.1.0`） |
| [docs/archive_rp6_legacy/IMPLEMENTATION_PLAN.md](docs/archive_rp6_legacy/IMPLEMENTATION_PLAN.md) | 【历史归档】早期 RP6 架构蓝图及附录 `archive_rp6_legacy/drafts/01..04`（仅供历史溯源） |

---

## 🇺🇸 English Guide

### Table of Contents

- [1. Overview & Native Targets](#1-overview--native-targets)
- [2. Measured Performance & Key Highlights](#2-measured-performance--key-highlights)
- [3. Architecture & Repository Layout](#3-architecture--repository-layout)
- [4. Building From Scratch & Deployment](#4-building-from-scratch--deployment)
- [5. Verification Commands & Engineering Rules](#5-verification-commands--engineering-rules)
- [6. Architecture Documentation Index](#6-architecture-documentation-index)

### 1. Overview & Native Targets

**gta4-recomp** statically recompiles the user-mode x86-32 machine code of *Grand Theft Auto IV: The Complete Edition* (`GTAIV.exe` v1.2.0.59, `ImageBase = 0x00D90000`, `28,225,536` bytes) into optimizable C11 (`47,330` functions, `2,826,979` instructions, `2,615` jump tables, `3,727` MSVC RTTI classes, `256` C chunks + dispatch table, `0 RECOMP_TODO`), linked with a Clean-Room C/C++ runtime (21 Win32 DLLs / 329 imports HLE) via Clang ThinLTO — completely bypassing Box64, Winlator, and WineD3D translation layers.

Three native targets are supported:

1. **Android ARM64 Flagship — Lenovo Legion Y700 Gen 5 (`TB323FU`, Snapdragon 8 Elite Gen 5 `SM8850P` Oryon 2+6, Adreno 840 Vulkan 1.4, 8.8" `3040×1904` 16:10, Android 16)**
   - **Direct `D3D9 → Stock Adreno Vulkan 1.4` backend** (`vulkan_adreno_core.cpp`, `vulkan_adreno_ops.cpp`, `vulkan_shader_spv.cpp`, `sm3_ir.cpp`): runs directly on stock `libvulkan.so` with zero Turnip/`libadrenotools` dependency. `DXVK-Native` is kept strictly as an on-demand `dlopen("libdxvk_d3d9.so")` fallback (`DT_NEEDED libdxvk_d3d9.so == 0`).
   - **Adreno 840 hardware pipeline**:
     - Hybrid G-Buffer tile fusion on `Heap[2] (VK_EXT_tile_memory_heap) + Type[9] LAZILY_ALLOCATED` (`[VK_TILE_DEMOTE] == 0`) plus `VK_EXT_fragment_density_map` (2×2 peripheral shading).
     - `32 MiB` persistent shared-`VkBuffer` slab suballocator (zero runtime `vkCreateBuffer` syscalls), `64 MiB` `QF[1]` async DMA ring with Timeline Semaphore + `f.pre_cmd` QFOT (`128` items / `8 MiB` batching), and lazy `srv_view_srgb` view creation.
     - Accurate dynamic shadows & water precision: fixed `spsc_vk_set_rt` viewport sync (restoring day & night headlight cast shadows), variant-gated hardware compare-before-filter PCF, FP32 exemption for `INTZ`/depth samplers (eliminating shoreline water contour banding), and deferred `CmdCopyImage(INTZ_1 -> INTZ_2)` inside fused passes (fixing `dl54` black vehicles and smeared billboards).
     - Real `VK_QUERY_TYPE_OCCLUSION` hardware queries, `GetRenderTargetData` readback, and `USAGE_AUTOGENMIP` mipmap chains (supporting sun/light occlusion and mobile phone camera missions).
     - **2-Pass temporal `SGSR v2` + `FSR 1.0 (FP16)` upscaling**, paired with a separate native `3040×1904` 3K HUD & circular `CRadar` UI RenderPass (zero rectangular corner box or seam).
   - **Heterogeneous scheduling, PGO & `llvm-bolt`**:
     - `16 MiB` lock-free SPSC ring driving `GTA4_VkEnc` (`CPU 5`) off Oryon Prime `GTA4_Main`/`GTA4_Render` (`CPU 6/7`), 3-thread `pthread_getcpuclockid` critical-path ADPF accounting, and `120 Hz` 2:1 `VK_GOOGLE_display_timing` cadence.
     - Device-local clean-room `shaders_v1.g4spv` cache (throttled atomic flushes) and `gta4_vk_recipes_v1.g4vk` zero-miss PSO prewarming.
     - Full-trilogy LLVM IR PGO + NDK `28.2.13676358` `llvm-bolt` (`ext-tsp` + `cdsort` + `split-functions` + `split-all-cold` + `icf=1`) + `MADV_HUGEPAGE` on executable segments, verified **`SVE_TOTAL == 0`** across all 5 `.so` libraries.
     - Stability hardening: bounded `wait_fence_bounded` + `g_ctx_device_lost`, `GTA4_MAX_CS` overflow warnings, stop-safe `CLOCK_MONOTONIC` `k32_GetOverlappedResult`, per-buffer AudioDMA stuck-event timers, and atomic RMW fixes for 4 SPSC futex wait sites.
   - **Mobile-native UX & Ops Resilience (Phase D)**:
     - Landscape launcher (`GTA IV Recomp (Y700)`) with 3-step BYOG onboarding & shader prewarm progress bar, isolated `:switch` process one-tap trilogy switcher (clean 4 GiB `.bss`/heap reset), multi-signal USB bypass verification, `alsoft_y700.conf`, and `PC ↔ Mac ↔ Y700` external userdata vault (`_y700_userdata/saves/`, rolling 5x `.bak.1..5` atomic snapshots + backward-compatible `GTA4RP6C` v1/v2).
     - Android 16 audio & lifecycle compliance: 4-bit atomic pause mask (`LIFECYCLE/SURFACE/FOCUS/NOISY`), `AudioFocusRequest` (`-12 dB` ducking), `ACTION_AUDIO_BECOMING_NOISY` `<100 ms` mute + `isSink`-filtered `AudioDeviceCallback`, `-1.0 dBTP` C1 soft-knee limiter, and ref-counted `ANativeWindow` retired-window queue (`< 20 ms` e2e hot-resume).
     - Context-aware 3K touch UX (`>=28px` rounded-corner inset for `r=22px`, `PointerIcon.TYPE_NULL` cursor hiding): direct `3×4` phone keypad, hold-to-open 9-category weapon wheel & 23-station radio wheel, 6 real trilogy `.sco` minigame touch profiles (bowling/pool/darts/golf/arm-wrestling/club-dance), SSOT gyro aiming, dual-path linear haptics (`CombinedVibration` / `VibrationEffect.startComposition`), instant physical gamepad hot-swap, 5-WTD button hash registry (`GTA4_BTN_HASH_CAP=512`), async-signal-safe `crashes/` recorder, and `onTrimMemory()` trimming.
   - **2-Stage PGO+BOLT Pipeline, 90 Hz Physics & 3-Tier Power SOP (Phase E, `vc=6`)**:
     - Full-stack `-ffixed-x28` across runtime, JNI, and 256 lifted chunks (`x28_writes_in_lifted == 0` verified across all `L_*` functions) plus link-time IC slot ABI sentinels (`gta4_abi_ic_slots_{8192,16384}`).
     - **Stage-1 isolated APKs** (`build_phaseE_stage1.sh`): builds `ic256k` (`16384` slots / `256 KiB`), `ic128k` (`8192` slots / `128 KiB` for on-device `simpleperf` L1D A/B), and `pgo-gen` (anchoring `__llvm_profile_{set_filename,write_file,reset_counters}` for trilogy 3D `.profraw` harvest) in disjoint work/CMake trees; **Stage-2 mandatory BOLT** (`GTA4_REQUIRE_BOLT=1`, `gen_bolt_fdata_from_pgo.py` → NDK `28.2` `llvm-bolt` producing `y700Prod` + `y700VvlAudit`, audited by `audit_android_arm64_elf.sh --phase E --require-pgo-bolt` for `.note.bolt_info`, post-BOLT `x28_writes == 0`, and `RWE == 0`).
     - **90 Hz decoupling & 3-tier operating modes SOP**: `8` `override_phaseE_*` high-FPS physics/ragdoll hooks + EFLC `.sco` QTE predicate (`< 3.0%` 60 vs 90 Hz drift), 4-batch `vkGetPastPresentationTimingGOOGLE` telemetry (`131072`-entry ring), and 3 power tiers: unplugged dual-coulomb `Eco` (50% `1520×952`, SGSR v1, `< 6.5 W`) & `Balanced` (56% `1702×1066`, SGSR v2, `<= 7.0 W`), plus USB-C `BYPASS_ACTIVE` `Turbo` (`|I| < 50 mA` unlocking `90 Hz` + SGSR v2 with automatic 60 Hz thermal/DRS step-down).

2. **macOS Apple Silicon (M1–M4 ARM64) — Direct `D3D9 → Native Metal + MetalFX`**
   - Built-in DXBC SM3.0 → DualBank FP16 MSL translator (`2,354/2,354` shaders compiled cleanly offline), 4-tier MetalFX DRS + Retina HUD split, `16 MiB` lock-free SPSC `GTA4_MtlEnc`, async PSO worker, `G4PR` recipe prewarming, Top-20 ARM64 NEON overrides (`max_ulp = 0`), ThinLTO + LLVM IR PGO, and signed standalone `.app` packaging.

3. **Linux x86_64 Host & Automated QA**
   - `gta4_host`, 86-check dual-arch `smoke_test`, `gta4_metal_selftest`, `gta4_neon_override_test` (27 suites / 26,000 cases), and the 18-gate suite `tools/qa/run_all_local_gates.sh`.

### 2. Measured Performance & Key Highlights

#### 2.1 Lenovo Legion Y700 Gen 5 (Adreno 840, default `1520×952 → SGSR v2 → 3040×1904`, `120 Hz` 2:1 `60 Hz`)

| Scene (`b7917b9` baseline, `ShadowQuality=1`) | Avg FPS | Min FPS | P99 (ms) | `pso_misses` | `stutters` | `[VK_TILE_DEMOTE]` / VUID | Skin Temp |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: |
| `bench_iv` (GTA IV Benchmark) | **60.00** | **60.00** | **16.78** | **0** | **0** | `0 / 0` | `31.1–31.9°C` |
| `bench_tlad` (TLAD Benchmark) | **60.00** | **60.00** | **17.11** | **0** | **0** | `0 / 0` | `31.5–32.3°C` |
| `r1_dock` (IV Harbor Night Water) | **60.00** | **60.00** | **16.77** | **0** | **0** | `0 / 0` | `37.4–38.0°C` |
| `r2_rain` (TLAD Star Junction Rain) | **60.00** | **60.00** | **17.27** | **0** | **0** | `0 / 0` | `35.6–36.2°C` |
| `r3_heli` (IV Overpass / Skyline) | **60.00** | **60.00** | **17.12** | **0** | **0** | `0 / 0` | `36.4–36.8°C` |
| `r4_city` (TLAD Star Junction Day) | **60.00** | **60.00** | **16.76** | **0** | **0** | `0 / 0` | `38.2–38.7°C` |
| `r6_eflc` (TBoGT Star Junction Night) | **60.00** | **60.00** | **16.77** | **0** | **0** | `0 / 0` | `36.6–37.0°C` |

> **Note (`5545d51` Batch 1–3 update)**: After restoring dynamic day/night headlight cast shadows, eliminating shoreline water banding, and fixing Xbox glyph polarity, night Star Junction (`NightShadows=1`) continues to hold **`60.0 FPS / 16.7 ms P99`**. Shadow quality is unified monotonically across all 5 runtime/JNI sites (`Preset={0,1,2}` defaults to `ShadowQuality={1,2,3}` / `512/1024/2048`; `GTA4_HIGH_RES_SHADOWS=0` forces `{1,1,1}` `512` for locked 60 FPS everywhere; `GTA4_HIGH_RES_SHADOWS=1` raises to `{2,3,3}` `1024/2048/2048`). Battery `Eco` mode targets `4.32–4.65 W`, and lockscreen/home swapchain resume takes `1.47 ms`.

#### 2.2 macOS Apple Silicon (M4 `2560×1664` Ultra, Algonquin `Benchmark.cli`)

| Optimization Stage | Avg FPS | Notes |
| :--- | :---: | :--- |
| `dxvk-native` + `MoltenVK` (baseline) | `23.43 FPS` | Multi-layer Vulkan translation |
| Direct Native Metal + MetalFX + HUD Split | `42.34 FPS` | Direct Apple GPU path |
| Tier 1–2 (`--drs=auto` Dynamic Resolution) | `64.30 FPS` | ConstRing + DualBank FP16 + TBDR + 4-tier DRS |
| Tier 1–4 + Async SPSC + Top-20 NEON + PGO | **`65.30 FPS`** | `d3d9.avg_fps = 72.31`, `pso_misses = 0` |

### 3. Architecture & Repository Layout

```mermaid
flowchart LR
    BYOG["BYOG Local Input (GTAIV.exe + Data + MiSans)"] --> LIFT["tools/lift (47,330 funcs to 256 C11 chunks)"]
    BYOG --> BAKE["tools/font_baker (MiSans Atlas + Metrics)"]
    LIFT --> RT["runtime (core, win32 HLE, rage_fixes, native_overrides)"]
    BAKE --> RT
    RT --> VK["Android: Stock Adreno Vulkan 1.4 (SPSC + Tile Fusion + SGSR v2)"]
    RT --> MTL["macOS: Direct Metal + MetalFX + SPSC"]
    RT --> LIN["Linux: DXVK-Native / Lavapipe"]
    RT --> MEDIA["OpenAL Soft AAudio + FFmpeg Bink/WMV + SDL2 Touch/Gamepad"]
```

| Path | Responsibility |
| :--- | :--- |
| `analysis/` | Clean-room static analysis metadata (zero raw PE bytes) |
| `tools/lift/` | `export_gta4_cfg.py`, `gta4_lift.py`, `optimize_chunks_p0.py`, `build_lifted.sh` |
| `tools/font_baker/` | `bake_misans.py`, `verify_misans_coverage.py` |
| `tools/asset_check/` | `verify_gta4_assets.py` |
| `tools/audit/` | `cleanroom_repo_audit.py` (Tier 0 compliance gate) |
| `tools/android/` | Dependency builders, `build_android_arm64.sh`, `build_apk.sh` (`vc=6`, PGO + `GTA4_REQUIRE_BOLT` + ISA gate), `build_phaseE_stage1.sh`, `gen_bolt_fdata_from_pgo.py`, `deploy_y700.sh`, `run_y700_multiscene.sh` |
| `tools/macos/` | `setup_macos_deps.sh`, `build_macos_deps.sh`, `build_macos.sh`, `pgo_train.sh`, `precompile_metal_shaders.mm`, `package_macos_release.py` |
| `tools/qa/` | `run_all_local_gates.sh`, `ui_ergonomics_audit.py`, `run_trilogy_regression.py` |
| `runtime/core/` | 4 GiB guest window, PE loader, TLS/SafeSEH, 16384-slot indirect-call inline-cache dispatch |
| `runtime/d3d9_bridge/` | `d3d9_shim.c`, `vulkan_adreno_{backend.h,core.cpp,ops.cpp}`, `vulkan_shader_spv.*`, `sm3_ir.*`, `metal_backend.mm`, `metal_shader.cpp`, on-demand `dxvk_backend.cpp`, read-only `rp6_glyphs.*` |
| `runtime/native_overrides/` | `rage_hotspots_neon.cpp` (Top-20+ NEON), `rage_hash_math.cpp`, `rage_font.cpp`, `zlib_ng_bridge.c`, `crt_overrides.c` |
| `runtime/rage_fixes/` | `rage_fixes.cpp` (60+ FPS physics/QTE/camera/phone `state=5`/16:10 hooks), `vfs_hud_scaler.cpp` |
| `runtime/win32/`, `audio/`, `video/`, `input/`, `vcomp/` | 21-DLL HLE, OpenAL Soft AAudio/EAX, FFmpeg 6.1.2, SDL2 touch/gamepad, Y700 Gen 5 (`TB323FU`) Oryon ADPF scheduler |
| `android/` | `MainActivity.kt`, `EpisodeSwitchActivity.kt` (`:switch`), `UserDataVault.kt`, `TouchControlConfig.kt` (v4), `TouchOverlayView.kt`, `TouchEditorOverlay.kt`, `ControllerRemapDialog.kt`, `jni_bridge.cpp`, `CMakeLists.txt` |
| `host_pc/`, `tests/` | `main.c`, `smoke_test.c` (86 checks), `gta4_metal_selftest.cpp`, `gta4_neon_override_test.cpp` (27 suites), etc. |
| `docs/` | `Y700_商业上线差距审计与超越级全内容闭环实施方案.md`, `y700_gates_v2.json`, `phases/` (legacy RP6 docs archived under `docs/archive_rp6_legacy/`) |

### 4. Building From Scratch & Deployment

#### Step 1: Prepare BYOG Files, Bake Fonts & Lift `GTAIV.exe`

Supply your own legal PC copy of *GTA IV: The Complete Edition* (v1.2.0.59, `GTAIV.exe` `28,225,536` bytes, SHA-256 `409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC`) with `MiSans.zip` and `MiSans_Latin.zip` placed inside the game directory:

```bash
git clone https://github.com/haha2345/gta4-recomp.git
cd gta4-recomp

GAME_DIR="/path/to/Grand Theft Auto IV-TCE"
python3 tools/asset_check/verify_gta4_assets.py --game-dir "$GAME_DIR"
python3 tools/font_baker/bake_misans.py --game-dir "$GAME_DIR"
python3 tools/font_baker/verify_misans_coverage.py --game-dir "$GAME_DIR" --assets-dir build/assets

export GTA4_PE_PATH="$GAME_DIR/GTAIV.exe"
bash tools/lift/build_lifted.sh
```

#### Step 2: Android ARM64 (Y700 Gen 5 / Adreno 840, NDK `28.2.13676358` + API `36`)

```bash
# Fetch and compile third-party dependencies (zlib-ng, OpenAL Soft, FFmpeg, SDL2, optional DXVK-Native)
bash tools/android/setup_third_party.sh
bash tools/android/build_zlib_ng.sh
bash tools/android/build_openal_soft.sh
bash tools/android/build_ffmpeg.sh
bash tools/android/build_sdl2_dxvk.sh

# Phase E Stage-1: build isolated ic256k / ic128k / pgo-gen APKs + run x28 & ISA ELF audits
bash tools/android/build_phaseE_stage1.sh --json docs/phases/evidence/phaseE/e32.json

# Stage-2: build mandatory-BOLT Release APK (vc=6) from merged profdata + post-BOLT ELF audit
GTA4_PGO_MODE=use \
GTA4_PGO_PROFDATA="$PWD/build/pgo/gta4_y700_full.profdata" \
GTA4_ENABLE_BOLT=1 \
GTA4_REQUIRE_BOLT=1 \
bash tools/android/build_apk.sh
bash tools/qa/audit_android_arm64_elf.sh --phase E --require-pgo-bolt build/android_arm64/gta4-recomp-y700.apk
# Output: build/android_arm64/gta4-recomp-y700.apk

# Deploy to Y700 and run multi-scene verification (--fps 60|90|120, --power 0|1|2)
bash tools/android/deploy_y700.sh
bash tools/android/run_y700_multiscene.sh --scene all --fps 60 --power 1 --max-run-secs 135
```

#### Step 3: macOS Apple Silicon (ARM64 Direct Metal)

```bash
bash tools/macos/setup_macos_deps.sh
bash tools/macos/build_macos_deps.sh
bash tools/macos/build_macos.sh --pgo-use

# Optional: package standalone signed .app archive (zero copyrighted game assets)
python3 tools/macos/package_macos_release.py --version v1.0.0
```

#### Step 4: Linux x86_64 Host & Local Gates

```bash
cmake -S . -B /tmp/gta4_host_build -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gta4_host_build --target smoke_test gta4_host -j "$(sysctl -n hw.ncpu)"
/tmp/gta4_host_build/smoke_test "$GAME_DIR"

# Or run the full local gate suite
bash tools/qa/run_all_local_gates.sh "$GAME_DIR"
```

### 5. Verification Commands & Engineering Rules

```bash
# Clean-room audit (mandatory before every commit; must report 0 violations)
python3 tools/audit/cleanroom_repo_audit.py

# macOS host regression suite
./build/macos_host/smoke_test "$GAME_DIR"       # 86/86 PASS
./build/macos_host/gta4_metal_selftest          # Direct Metal / MetalFX / SPSC / G4PR PASS
./build/macos_host/gta4_neon_override_test      # 27/27 PASS (26,000 cases, max_ulp=0)
```

- **Zero SVE on ARM64**: Every `lib/arm64-v8a/*.so` inside the APK must have `SVE_TOTAL == 0` (automatically enforced via `llvm-objdump` in `build_apk.sh`).
- **Adding Native Overrides**: Whenever you add an RVA override under `runtime/native_overrides/`, register it in `tools/lift/gta4_lift.py` and re-run `bash tools/lift/build_lifted.sh`.
- **On-Device Thermal Safety**: Keep live device runs `<= 10 min`, run `am force-stop com.gta4recomp` immediately after capture, and pause to cool whenever battery `>= 36.0°C` or `skin_c >= 40.0°C`.

### 6. Architecture Documentation Index

| Document | Summary |
| :--- | :--- |
| [docs/PROGRESS_ROADMAP.md](docs/PROGRESS_ROADMAP.md) | **Player-facing overall progress dashboard & per-phase gameplay outcomes (jargon-free)** |
| [docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md](docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | **Authoritative Y700 Gen 5 (`TB323FU`) slim master index, phase routing & `DEC-01..11` (modular specs in `docs/specs/01..07`)** |
| [docs/y700_gates_v2.json](docs/y700_gates_v2.json) | Machine-readable 4-tier hard gates, 154-save checkpoint benchmark & flight-recorder contract (`2.1.0`) |
| [docs/archive_rp6_legacy/IMPLEMENTATION_PLAN.md](docs/archive_rp6_legacy/IMPLEMENTATION_PLAN.md) | [Archived Legacy] Original RP6 blueprint and `archive_rp6_legacy/drafts/01..04` (historical reference only) |
