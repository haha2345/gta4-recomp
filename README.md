# gta4-recomp

> **《侠盗猎车手 IV：完整版》(Grand Theft Auto IV: The Complete Edition, v1.2.0.59)** 的 **x86-32 静态重编译（Static Recompilation）** 工程 —— 面向 **macOS Apple Silicon (M4 / ARM64 Direct Metal + MetalFX)**、**Retroid Pocket 6 (Android ARM64 / Snapdragon 8 Gen 2)** 与 **Linux x86_64** 的高性能原生移植仓库。

![Platform](https://img.shields.io/badge/Platform-macOS%20Apple%20Silicon%20(arm64)%20%7C%20Android%20ARM64%20%7C%20Linux%20x86__64-0288D1)
![Target](https://img.shields.io/badge/Target-Apple%20M4%20(2560x1664@60)%20%7C%20RP6%20(1080p60)-2E7D32)
![Graphics](https://img.shields.io/badge/Graphics-Direct%20D3D9%E2%86%92Metal%20%2B%20MetalFX%20%7C%20DXVK--Native-EF6C00)
![Policy](https://img.shields.io/badge/Policy-Strict%20BYOG%20Clean--Room-546E7A)

> [!IMPORTANT]
> **严格 BYOG 与洁净室合规声明（Bring Your Own Game）**
>
> 本仓库**不包含任何原版游戏二进制文件（`GTAIV.exe`）、游戏资源包（`*.rpf` / `*.img` / `*.wtd` / `*.gxt` / `*.bik`）、商业字体二进制（`*.ttf` / `*.otf` / `MiSans*.zip`）、静态重编译生成代码（`generated/`）、编译产物（`build/`）或签名私钥（`*.jks`）**。
>
> 所有二进制分析严格限定于合法 PE `.text` 代码区间（`RVA 0x00001000..0x00A72EFA` / `VA 0x00D91000..0x01802EFA`，CRT 入口 `0x0178922B`），**严禁触及 `RVA >= 0x00A72F00` 区域及任何第三方 DRM/保护壳/启动器/外挂 DLL**，彻底移除 `.asi` 插件依赖。任何开发者均需自备合法的 PC 版《GTA IV: The Complete Edition》（v1.2.0.59）完成本地静态重编译、字体烘焙与真机部署。

---

## 目录

- [1. 项目概览与开发现状（As-Built Status）](#1-项目概览与开发现状as-built-status)
- [2. 系统架构与仓库结构](#2-系统架构与仓库结构)
- [3. 异地全新开发环境搭建](#3-异地全新开发环境搭建)
- [4. 第三方依赖版本锁定](#4-第三方依赖版本锁定)
- [5. 从零构建、本地测试与真机部署指南](#5-从零构建本地测试与真机部署指南)
- [6. 日常开发规范与常见坑位](#6-日常开发规范与常见坑位)
- [7. 设计文档导航](#7-设计文档导航)

---

## 1. 项目概览与开发现状（As-Built Status）

本项目将 `GTAIV.exe`（v1.2.0.59, 32-bit x86 PE, `ImageBase = 0x00D90000`）的完整用户态机器码静态提升（Lift）为可读、可优化的 C11 代码，并与原生 C/C++ 运行时子系统（`runtime/`）在 Clang ThinLTO 下静态链接，在 Android ARM64 上直接通过 `libadrenotools` 加载 Mesa Turnip + DXVK-Native 渲染，绕过 Box64/Winlator 动态转译与传统 `WineD3D` 开销。

### 1.1 静态重编译与质量门禁现状（已实测）

| 维度 | 实测数据 / 状态 |
| :--- | :--- |
| **PE 代码范围** | `GTAIV.exe` v1.2.0.59（`28,225,536` bytes），`.text` `0x00D91000..0x01802EFA`，`21` DLL / `329` IAT 槽位 |
| **CFG 与 RTTI 分析** | `47,330` 函数、`2,826,979` 指令（`265` 种助记符）、`2,615` 跳转表、`3,727` MSVC RTTI 类（`2,483` RAGE 类、`12,522` 虚方法） |
| **重编译产出规模** | `256` 加权 C 分片 + `gta4_lifted_table.c` = `257` 个目标文件（`0 RECOMP_TODO`），双架构 ThinLTO 静态归档 |
| **本地自动化 QA 门禁** | `tools/qa/run_all_local_gates.sh` **18 / 18 通过（100%）**（Clean-Room、资源、MiSans 覆盖、Lifter、84 项双架构 `smoke_test`、`zlib-ng`、RAGE 数学、DXVK Lavapipe、OpenAL、Bink/FFmpeg、存档加解密、UI 人体工学、三部曲干跑） |
| **ARM64 ISA 与洁净室** | `cleanroom_repo_audit.py` **0 违规**；ARM64 APK 全量 9 个 `.so` **0 条 SVE 指令（`SVE_TOTAL = 0`）** |

### 1.2 RP6 真机实测进度（严格原生 `1920x1080`）

> 所有 Preset 严格锁定原生 `1920x1080` 分辨率，禁止降分辨率换帧率。目标验收阈值（`tools/qa/rp6_hw_bench.py`）：`Avg >= 59.5 FPS`、`1% Low >= 55.0 FPS`、`P99 < 18.0 ms`、`板级功耗 <= 5.0 W`、`60m SoC <= 78.0°C`、`CPU 7 驻留 >= 95%`。

| 阶段 | 预设（`1920x1080`） | Star Junction `-benchmark` | 实机驾驶帧率 & 功耗 | 关键进展与当前状态 |
| :--- | :--- | :---: | :---: | :--- |
| **Stage 6C**（已测） | Preset 0 (`Console+`) | `40.54 FPS`（36.93s） | `24.73 FPS @ 4.997W` | 解决中文断行错位、ABXY 映射、`OpenAL AAudio` 音频流畅播放 |
| **Stage 6C**（已测） | Preset 1 (`Endurance`) | `45.06 FPS`（37.75s） | `35.86 FPS @ 6.125W` | 定位到 `Stop Game` 时 `EIP=0x0` 崩溃及指令缓冲/状态过滤/ADPF 问题 |
| **Stage 6D**（待连机验收） | Preset 0 & Preset 1 | *待真机复测* | *待真机复测* | **代码、单测、18/18 门禁与 APK 构建全部完成**（详情见下） |

### 1.3 Stage 6D 已落地改动 & 异地继续开发的 Immediate Next Steps

**Stage 6D 已提交代码改动（均已在本地编译与单元测试验证）：**
1. **D3D9 桥接快路径与脏常量合并（`runtime/d3d9_bridge/d3d9_shim.c`）**：
   - 新增 `gta4_d3d9_try_fast_set_vertex_declaration`、`gta4_d3d9_try_fast_set_stream_source_freq`、`gta4_d3d9_try_fast_draw_primitive`，并统一使用 `d3d9_sb_is_recording_userland()` 保护 StateBlock 录制语义。
   - 重写 `flush_dirty_float_bank()`，支持跨 64-bit 位图字界（如 `c63 -> c64`）与有效位过滤的连续脏区间合并（`gap <= 12`）。
2. **`grcCommandBuffer` 原生 C 回放与无虚表解包（`runtime/native_overrides/rage_hash_math.cpp`、`tools/lift/gta4_lift.py`）**：
   - 实现 `unwrap_immediate_d3d9_dev()`（验证设备对象、同步 guest shadow cache `0x02183DE8` / `0x02182DE8` / `0x0217D9A8` 并直呼 Fast-Path）。
   - 新增单/多指令缓冲原生回放覆盖 `gta4_native_grc_replay_cmdbuf_single`（`0x00DB55C0`）与 `gta4_native_grc_replay_cmdbuf_multi`（`0x010334F0`），完整覆盖 opcode `0x00..0x11`（单元测试 `tests/grc_cmdbuf_fastpath_test.cpp` 13 项全过）。
3. **Snapdragon 8 Gen 2 ADPF 调度与安全退栈（`runtime/vcomp/sched_rp6.c`、`runtime/win32/kernel32_shim.c`、`android/app/src/main/cpp/jni_bridge.cpp`）**：
   - 维护持久化关键线程 TID 表（最多 8 个），针对 Android 13（`APerformanceHint_setThreads == NULL`）自动执行 `close_session + create_session` 重建，并通过 `/sys/devices/system/cpu/cpu%d/core_ctl/active_cpus` 检测 Prime 核 `CPU 7` 在线状态。
   - 新增工作线程 `g_tls_worker_exit_jmpbuf` 安全退栈机制（互斥锁/句柄释放后跳转清理），消除 `Stop Game` 时 guest 栈撕裂导致的 `EIP=0x00000000` 崩溃（`tests/win32_worker_shutdown_test.c` 实测 20ms 内安全收敛）。
4. **严格 `1920x1080` 预设对齐（`runtime/rage_fixes/rage_fixes.cpp`、`jni_bridge.cpp`）**：
   - Preset 0 (`Console+`) 对齐 `AF=4`、低阴影、适中视距；Preset 1 (`Endurance`) 对齐 `AF=1`、关闭阴影与反射。

**异地接手后建议立即执行：**
1. 按照第 5 节在新机器复现环境并构建 `build/android_arm64/gta4-recomp-rp6.apk`；
2. 连接 RP6 真机，运行 `Preset 0` 与 `Preset 1` 的 Star Junction `-benchmark` 及 `>= 60s` 自由驾驶测试，验证 **Stage 6D 帧率/功耗提升** 以及 **`Stop Game` 零崩溃**；
3. 基于真机 logcat 中的 `[d3d9] Stats`、`cpu7_mhz`、`kgsl_mhz`、`kgsl_busy`、`board_power_w` 剖析剩余 CPU/GPU 瓶颈，向 `1080p@60 FPS` 与 `< 5W` 继续优化。

### 1.4 macOS Apple Silicon (M4) 原生 Metal 移植与实测表现

在 macOS ARM64 端实现了绕过 `WineD3D` / `DXVK` / `MoltenVK` 多层转译的 **D3D9 直译 Apple Metal 原生后端**、免登录离线存档互通，以及多阶段 CPU/GPU 深度优化：

- **Direct `D3D9 -> Native Apple Metal` + MetalFX 分离管线**（`runtime/d3d9_bridge/metal_backend.mm`、`metal_shader.cpp`）：内置 DXBC SM3.0 -> DualBank FP16 MSL 转译器（`2,354/2,354` 游戏内着色器零错误离线预编译）、MetalFX 空间超分 + 4 档动态分辨率缩放（`--drs=auto`）+ 原生视网膜 HUD 独立合成层，以及 48 MiB WriteCombined Host-Only 常量环与 TBDR Pre-Pass 合并。
- **零分配异步编码与 PSO 热缓存**：16 MiB 无锁 SPSC 命令环驱动独立 `GTA4_MtlEnc` 编码线程（`--async-encode=on`）、`GTA4_PsoWorker` 异步冷 PSO 编译（`--async-pso=on`）与落盘 `G4PR` 配方预热（热启动 18.45 ms 预热 627 条 PSO，`pso_misses = 0`）。
- **ARM64 NEON 热点覆盖 + LLVM IR PGO & ThinLTO**：`runtime/native_overrides/rage_hotspots_neon.cpp` 覆盖 20 个 RAGE 骨骼/物理/音频热点（`tests/gta4_neon_override_test.cpp` `20/20 × 1,000` `max_ulp = 0`），配合 257 分片 `-mcpu=apple-m4 -flto=thin` 与 LLVM IR PGO 构建。
- **免登录离线存档与跨平台互通**：屏蔽 Social Club / GFWL 登录拦截，原生支持自动存档与手动存档（`~/Library/Application Support/gta4-recomp/OfflineSave/` 或 `--save-dir`），生成标准 `SGTA400`–`SGTA415` 槽位，可与 PC / Android 跨平台直接共享。

| 优化阶段（Apple M4 Retina `2560x1664` Ultra，Algonquin `Benchmark.cli`） | 平均帧率 | 说明 |
| :--- | :---: | :--- |
| `dxvk-native` + `MoltenVK`（优化前基线） | `23.43 FPS` | 多层 Vulkan 转译路径 |
| **Direct Native Metal + MetalFX + HUD 分离** | `42.34 FPS` | 直连 Apple GPU，消除 MoltenVK 中间层 |
| **Tier 1 + Tier 2（`--drs=off` 固定分辨率）** | `46.91 FPS` | ConstRing + Two-Level PSO + DualBank FP16 + TBDR |
| **Tier 1 + Tier 2（`--drs=auto` 动态缩放）** | `64.30 FPS` | 4 档物理 MetalFX DRS + Self-Aliasing Scratch 修复 |
| **Tier 1–4 + Async Encoder + Top-20 NEON + LLVM PGO** | **`65.30 FPS`** | `d3d9.avg_fps = 72.31`、`bench_avg_cpu_frame_ms = 5.804 ms`、`pso_misses = 0`；5,610 帧 3D 实机 `avg_cpu_frame_ms = 1.394 ms` |

---

## 2. 系统架构与仓库结构

### 2.1 架构数据流

```mermaid
flowchart LR
    BYOG["BYOG 本地输入<br/>GTAIV.exe (v1.2.0.59) + 数据包 + MiSans*.zip"] --> LIFT["tools/lift/<br/>export_gta4_cfg.py + gta4_lift.py<br/>(47,330 函数 -> 256 分片 C11)"]
    BYOG --> BAKE["tools/font_baker/bake_misans.py<br/>-> rp6_fonts.pak / metrics / rp6_buttons.pak"]
    LIFT --> RUNTIME["runtime/<br/>core (4GiB mem / tls_seh / pe_loader / dispatch)<br/>native_overrides (rage_hash_math / rage_font / zlib-ng)<br/>rage_fixes (Console+ / 60FPS 修复 / VFS HUD)<br/>win32 (21 DLL HLE) + vcomp (SD8G2 ADPF)"]
    BAKE --> RUNTIME
    RUNTIME --> GFX["d3d9_bridge -> DXVK-Native 3.2.0<br/>(Linux: Lavapipe/GPU | RP6: Turnip + libadrenotools)"]
    RUNTIME --> MEDIA["audio (DSOUND/WINMM -> OpenAL Soft AAudio)<br/>video (binkw32/WMVCore -> FFmpeg 6.1.2)<br/>input (SDL2 + RP6 Retro/Xbox ABXY + Rumble)"]
    GFX --> TARGET["宿主壳层<br/>host_pc/ (Linux x86_64) | android/ (ARM64 APK)"]
    MEDIA --> TARGET
```

### 2.2 仓库目录说明

| 路径 | 职责与核心文件 |
| :--- | :--- |
| **`analysis/`** | Clean-Room 静态分析元数据（不含任何 PE 原始字节）：`GTAIV_cfg.json`、`GTAIV_funcs.txt`、`GTAIV_jumptables.json`、`rtti_seeds.json`、`gta4_cfg_summary.json` |
| **`tools/lift/`** | `export_gta4_cfg.py`（递归下降 CFG/RTTI/跳转表导出）、`gta4_lift.py`（x86-32→C11 静态重编译器）、`build_lifted.sh`（生成 C 分片并并行编译 x86_64 & ARM64 静态库） |
| **`tools/font_baker/`** | `bake_misans.py`（烘焙 4096x4096 `MiSans` + `MiSans_Latin` 无损图集、`CFont` 度量与 Retro/Xbox 按键包）、`verify_misans_coverage.py`（校验全部 GXT 字符覆盖率） |
| **`tools/asset_check/`** | `verify_gta4_assets.py`（校验自备 `GTAIV.exe` SHA-256、RPF/IMG/WTD/BIK 数量、三部曲 GXT 与 MiSans ZIP） |
| **`tools/audit/`** | `cleanroom_repo_audit.py`（Tier 0 洁净室审计：检查追踪文件扩展名、DRM/ASI 引用、非法 RVA 区域与 `.gitignore`） |
| **`tools/android/`** | `setup_third_party.sh`、`build_zlib_ng.sh`、`build_openal_soft.sh`、`build_ffmpeg.sh`、`build_sdl2_dxvk.sh`、`apply_dxvk_android_patch.py`、`fetch_turnip_drivers.sh`、`build_android_arm64.sh`、`build_apk.sh`、`run_arm64_qemu_test.sh`、`deploy_rp6.ps1` |
| **`tools/qa/`** | `run_all_local_gates.sh`（18 项本地门禁总控）、`ui_ergonomics_audit.py`、`run_trilogy_regression.py`、`rp6_hw_bench.py`、`run_official_benchmark.sh`、`setup_wsl_rtx4090_vulkan.sh`（位于 `tools/android/`，用于 WSL2 Vulkan 测试） |
| **`tools/macos/`** | macOS 依赖与发布工具链：`setup_macos_deps.sh`、`build_macos_deps.sh`、`build_macos.sh`（ThinLTO + LLVM PGO）、`pgo_train.sh`、`wire_native_overrides.py`、`precompile_metal_shaders.mm`、`package_macos_release.py`（`.app` 打包与 dylib 签名重定位） |
| **`runtime/core/`** | `mem.c`（4 GiB LAA 窗口 + 768 MiB 流式隔离池）、`pe_loader.c`、`tls_seh.c`（`0x8F0` TLS + SafeSEH）、`dispatch.c`（4096-slot IC 间接跳转）、`cpu.h`、`runtime_glue.c` |
| **`runtime/native_overrides/`** | 原生高精度/高性能覆盖实现：`rage_hash_math.cpp`、`rage_hotspots_neon.cpp`（20 项 ARM64 NEON 热点覆盖）、`rage_font.cpp`、`zlib_ng_bridge.c`、`crt_overrides.c` |
| **`runtime/d3d9_bridge/`** | `d3d9_shim.c`（D3D9 StateCache + Fast-Path）、`d3d9_backend.h`、`metal_backend.mm` + `metal_shader.cpp`（Direct Metal + DualBank FP16 MSL + MetalFX + Async SPSC + `G4PR` 配方预热）、`dxvk_backend.cpp`、`d3d9_ctab.c`、`d3dx9_math.cpp`、`rp6_glyphs.c` |
| **`runtime/rage_fixes/`** | `rage_fixes.cpp`（60 FPS 物理/过场 FOV/直升机 QTE/加载防死锁/预设对齐）、`vfs_hud_scaler.cpp`（5.5" 1080p `hud.dat` 非破坏性注入缩放） |
| **`runtime/win32/`** | 21 个 Win32 DLL（329 导入）Clean-Room HLE：`kernel32_shim.c`（含安全退栈）、`user32_gdi32_shim.c`、`crypt_wintrust_ws2_shim.c`、`offline_trilogy_shim.c`、`misc_win32_shim.c` |
| **`runtime/audio/` & `video/`** | `dsound_openal_shim.c` + `winmm_audio_shim.c`（OpenAL Soft AAudio/EAX）、`binkw32_ffmpeg_shim.c` + `wmvcore_ffmpeg_shim.c`（FFmpeg 6.1.2） |
| **`runtime/input/` & `vcomp/`** | `sdl_rp6_input.c` + `dinput8_xinput_shim.c`（Retro/Xbox ABXY 自适应与震动隔离）、`sched_rp6.c`（SD8 Gen 2 三丛集 ADPF + Prime 自愈） |
| **`host_pc/`** | `main.c`（Linux x86_64 与 macOS Apple Silicon 宿主入口，支持 `.app` 资源发现与免登录离线存档）、`smoke_test.c`（86 项核心自检）、`run_rp6_sim_test.sh` |
| **`android/`** | Kotlin 启动器（`MainActivity.kt`）、JNI/Turnip 桥接（`jni_bridge.cpp`、`adreno_driver.cpp`、`CMakeLists.txt`）与 Gradle 配置 |
| **`tests/`** | 15 个专项测试：包含上述基础门禁与 `gta4_metal_selftest.cpp`（22+ 项 Direct Metal / MetalFX / SPSC / G4PR 自检）、`gta4_neon_override_test.cpp`（Top-20 NEON `max_ulp = 0` 验证）、`grc_cmdbuf_fastpath_test.cpp`、`win32_worker_shutdown_test.c` 等 |
| **`docs/`** | 全套架构蓝图 `IMPLEMENTATION_PLAN.md` 与四大设计附录 `drafts/01..04` |

---

## 3. 异地全新开发环境搭建

推荐使用 **Ubuntu 22.04 / 24.04（原生 Linux 或 Windows WSL2）** 作为编译宿主。  
> [!TIP]
> 在 WSL2 环境下，源码可位于 Windows 盘（如 `/mnt/d/...`），但**第三方源码、对象文件、CMake/Ninja/d8 中间目录务必保留在 WSL2 原生 ext4 文件系统（默认 `/tmp/gta4_*`）**，否则 NTFS/9P 跨盘 I/O 会使编译慢 5–10 倍。

### 3.1 系统软件包与编译器（Host x86_64 + 交叉测试）

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential clang lld llvm cmake ninja-build meson pkg-config git curl unzip xz-utils \
  python3 python3-pip python3-venv \
  libsdl2-dev libvulkan-dev mesa-vulkan-drivers xvfb \
  qemu-user gcc-aarch64-linux-gnu g++-aarch64-linux-gnu
```

### 3.2 Python 虚拟环境（建议固定或通过 `GTA4_PYTHON` 指定）

脚本默认优先查找 `/opt/dw8-venv/bin/python`；如果在其他机器使用其他 venv（例如 `~/gta4-venv`），请创建环境并设置 `export GTA4_PYTHON=~/gta4-venv/bin/python`：

```bash
python3 -m venv ~/gta4-venv
~/gta4-venv/bin/pip install --upgrade pip
~/gta4-venv/bin/pip install pefile capstone pillow
export GTA4_PYTHON="$HOME/gta4-venv/bin/python"
```

### 3.3 Android 工具链（NDK r27c + SDK API 34 + Gradle 8.7 + JDK 21）

| 组件 | 默认路径 / 变量 | 用途与要求 |
| :--- | :--- | :--- |
| **OpenJDK 21** | `JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64` | `sudo apt-get install -y openjdk-21-jdk` |
| **Android NDK r27c** | `ANDROID_NDK_HOME=/opt/android-ndk/current` | 需含 `toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang` |
| **Android SDK** | `ANDROID_HOME=$HOME/android-sdk` | 需安装 `platforms;android-34` 与 `build-tools;34.0.0` |
| **Gradle 8.7** | `GRADLE_HOME=$HOME/gradle-8.7` | `build_apk.sh` 直接使用 `$GRADLE_HOME/lib/kotlin-compiler-embeddable-*.jar` 与 `kotlin-stdlib-*.jar` 离线编译 Kotlin |
| **ADB** | `adb` 或 `tools/android/deploy_rp6.ps1 -AdbPath` | 真机安装、推送 BYOG 游戏文件及抓取性能日志 |

常用环境变量（可写入 `~/.bashrc`）：

```bash
export ANDROID_NDK_HOME=/opt/android-ndk/current
export ANDROID_HOME=$HOME/android-sdk
export GRADLE_HOME=$HOME/gradle-8.7
export GTA4_PYTHON=$HOME/gta4-venv/bin/python
export GTA4_PE_PATH="/path/to/Grand Theft Auto IV-TCE/GTAIV.exe"
export GTA4_JOBS=$(nproc)
```

### 3.4 自备 BYOG 游戏与字体目录清单

在运行字体烘焙、QA 门禁或重编译之前，请准备只读的合法 PC 版 **GTA IV: The Complete Edition (v1.2.0.59)** 目录，同时将 `MiSans.zip` 与 `MiSans_Latin.zip` 放在该游戏目录下（不要解压到本仓库内）：

```text
<GAME_DIR>/
├── GTAIV.exe                       # Size: 28,225,536 bytes, SHA-256: 409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC
├── common/text/american.gxt
├── update/common/text/american.gxt
├── TLAD/common/text/american.gxt
├── update/TLAD/common/text/american.gxt
├── TBoGT/common/text/american.gxt
├── update/TBoGT/common/text/american.gxt
├── MiSans.zip                      # 需含 MiSans/ttf/MiSans-Medium.ttf 与 MiSans-Demibold.ttf
└── MiSans_Latin.zip                # 需含 MiSans Latin/ttf/MiSansLatin-Medium.ttf 与 MiSansLatin-Bold.ttf
```

可使用工具校验 BYOG 目录是否完整合规：

```bash
"$GTA4_PYTHON" tools/asset_check/verify_gta4_assets.py --game-dir "/path/to/Grand Theft Auto IV-TCE"
```

---

## 4. 第三方依赖版本锁定

`tools/android/setup_third_party.sh` 已支持**本地缓存优先 + 异地自动拉取上游锁定版本**：若检测到本地只读缓存目录（`GTA4_DW8_THIRD_PARTY`）不存在，会自动从上游 Git 仓库检出对应 commit 或下载官方源码包到 `/tmp/gta4_deps_build`。

| 依赖库 | 锁定版本 / Commit | 获取脚本 | 产物输出位置（gitignored） |
| :--- | :--- | :--- | :--- |
| **DirectXMath** | `microsoft/DirectXMath` @ `df93130` | `setup_third_party.sh` + `build_sdl2_dxvk.sh` | `build/{deps_x64,android_arm64/deps}/DirectXMath` |
| **libadrenotools** | `bylaws/libadrenotools` @ `8fae8ce` | `setup_third_party.sh` + `build_sdl2_dxvk.sh` | `build/android_arm64/deps/libadrenotools` |
| **pcrecomp** | `sp00nznet/pcrecomp` @ `e3a44f0` | `setup_third_party.sh` | `/tmp/gta4_deps_build/pcrecomp` |
| **SDL2** | `libsdl-org/SDL` @ `release-2.30.11` | `setup_third_party.sh` + `build_sdl2_dxvk.sh` | `build/android_arm64/deps/sdl2` |
| **dxvk-native** | `doitsujin/dxvk` @ `19ed75f` (+ Android 补丁) | `setup_third_party.sh` + `build_sdl2_dxvk.sh` | `build/{deps_x64,android_arm64/deps}/dxvk` |
| **FFmpeg** | `6.1.2`（LGPL v2.1+ 静态裁剪编译） | `setup_third_party.sh` + `build_ffmpeg.sh` | `build/{deps_x64,android_arm64/deps}/ffmpeg` |
| **zlib-ng** | `2.2.4`（`ZLIB_COMPAT=ON`, NEON+CRC32） | `setup_third_party.sh` + `build_zlib_ng.sh` | `build/{deps_x64,android_arm64/deps}/zlib-ng` |
| **OpenAL Soft** | `1.24.3`（x64 Null/Loopback + ARM64 Oboe/AAudio） | `setup_third_party.sh` + `build_openal_soft.sh` | `build/{deps_x64,android_arm64/deps}/openal-soft` |
| **Oboe** | `1.9.3`（编译期链接入 ARM64 OpenAL） | `setup_third_party.sh` + `build_openal_soft.sh` | `/tmp/gta4_deps_build/oboe` |
| **Mesa Turnip** | `Turnip_v25.3.0_R11.zip` & `Turnip_v26.0.0_R8.zip` | `fetch_turnip_drivers.sh` | `build/android_arm64/drivers/` |

---

## 5. 从零构建、本地测试与真机部署指南

在新机器克隆本仓库后，请按以下步骤顺序执行：

```bash
git clone https://github.com/haha2345/gta4-recomp.git
cd gta4-recomp
```

### Step 1：拉取并编译全部第三方依赖（x86_64 + ARM64）

```bash
bash tools/android/setup_third_party.sh
bash tools/android/build_zlib_ng.sh
bash tools/android/build_openal_soft.sh
bash tools/android/build_ffmpeg.sh
bash tools/android/build_sdl2_dxvk.sh
bash tools/android/fetch_turnip_drivers.sh
```

### Step 2：烘焙 `MiSans` 字体图集与 RP6 按键资源

此步骤将临时在 `/tmp/gta4_misans_work` 解压所需 4 个 TTF 文件（不会污染仓库），并生成 `build/assets/` 下 3 个合规资产：

```bash
GAME_DIR="/path/to/Grand Theft Auto IV-TCE"
"$GTA4_PYTHON" tools/font_baker/bake_misans.py --game-dir "$GAME_DIR"
"$GTA4_PYTHON" tools/font_baker/verify_misans_coverage.py --game-dir "$GAME_DIR" --assets-dir build/assets
```

### Step 3：静态提升 `GTAIV.exe` 并编译双架构 Lifted 归档

首次完整生成 `generated/chunks/` 并编译 `libgta4_lifted_x64.a` 与 `libgta4_lifted_arm64.a`：

```bash
export GTA4_PE_PATH="$GAME_DIR/GTAIV.exe"
bash tools/lift/build_lifted.sh
```

> **常用增量编译选项**：
> - 修改了运行时或只更新过少数文件、希望跳过 Python 重新生成 C 文件：`bash tools/lift/build_lifted.sh --skip-relift`
> - 只编桌面测试库：`bash tools/lift/build_lifted.sh --skip-relift --x64-only`
> - 只编真机 ARM64 ThinLTO 库：`bash tools/lift/build_lifted.sh --skip-relift --arm64-only`（或直接 `bash tools/android/build_android_arm64.sh`）

### Step 4：Linux Host 编译与 18 项本地 QA 门禁验证

运行完整 Tier 0–Tier 4-dryrun 18 项质量门禁（自动编译 `smoke_test`、`gta4_host`、ARM64 QEMU 测试、DXVK/OpenAL/FFmpeg/Crypt32/Lifter 差分测试，并生成 `build/qa/local_gates_report.json`）：

```bash
bash tools/qa/run_all_local_gates.sh "$GAME_DIR"
```

单独快速编译并运行 Linux Host：

```bash
cmake -S . -B /tmp/gta4_host_build -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gta4_host_build --target smoke_test gta4_host -j "$(nproc)"
/tmp/gta4_host_build/smoke_test "$GAME_DIR"
```

Stage 6D 新增的两项关键单元测试也可直接用 `clang`/`clang++` 编译运行（对应源码：`tests/grc_cmdbuf_fastpath_test.cpp` 与 `tests/win32_worker_shutdown_test.c`）。

### Step 5：打包 Android ARM64 APK、审计 SVE 并部署到 RP6

1. **构建并签名 Release APK**（首次会自动在 `android/keystore/gta4_rp6_release.jks` 生成本地发布签名密钥，已加入 `.gitignore`）：

```bash
bash tools/android/build_apk.sh
```

产物路径：`build/android_arm64/gta4-recomp-rp6.apk`

2. **验证 APK 内全部 `.so` 不含 SVE 指令**（防止骁龙 8 Gen 2 用户态触发 `SIGILL`）：

```bash
mkdir -p /tmp/apk_sve_check && unzip -qo build/android_arm64/gta4-recomp-rp6.apk "lib/arm64-v8a/*.so" -d /tmp/apk_sve_check
for so in /tmp/apk_sve_check/lib/arm64-v8a/*.so; do
  cnt=$("$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump" -d "$so" | grep -cE '\b(z[0-9]+|p[0-9]+|whilel|ptrue|cnt[bhwd]|ld1[bhwd]|st1[bhwd])\b' || true)
  echo "$(basename "$so"): SVE_OPS=$cnt"
done
```

3. **部署到 Retroid Pocket 6（Windows PowerShell / ADB）**：

```powershell
# 仅安装 APK 并自动授予 MANAGE_EXTERNAL_STORAGE 权限、检查手机端 BYOG 游戏文件：
.\tools\android\deploy_rp6.ps1

# 首次部署时同时推送 PC 版 BYOG 游戏文件与烘焙资产到 /sdcard/Download/GTAIV-RP6：
.\tools\android\deploy_rp6.ps1 -GameDir "D:\BaiduNetdiskDownload\Grand Theft Auto IV-TCE" -PushBakedAssets -PushByogGameFiles
```

### Step 6：macOS Apple Silicon (ARM64) 构建、PGO 与独立包发布

适用于搭载 Apple M 系列芯片的 macOS（建议 macOS 14+，提前通过 Homebrew 安装 `cmake`、`ninja`、`meson`、`sdl2-compat`、`openal-soft`、`ffmpeg`、`vulkan-loader`、`molten-vk`、`pkg-config`）：

1. **构建 macOS 第三方依赖（如 DirectXMath / dxvk-native 对比后端）**：
```bash
bash tools/macos/setup_macos_deps.sh
bash tools/macos/build_macos_deps.sh
```

2. **编译 Apple M4 ThinLTO + LLVM IR PGO 可执行文件**：
```bash
# (可选) 若需重跑 PGO 采集：
bash tools/macos/build_macos.sh --pgo-gen
bash tools/macos/pgo_train.sh "/path/to/Grand Theft Auto IV-TCE"

# 使用 PGO profile 构建 build/macos_host/gta4_host、precompile_metal_shaders 与全套测试：
bash tools/macos/build_macos.sh --pgo-use
```

3. **打包独立可分发 `.app` 与归档（自动打包全部 `.dylib` 依赖与字体资产并签名）**：
```bash
python3 tools/macos/package_macos_release.py --version v1.0.0
```
输出产物：`build/macos_release/GTA4Recomp-macOS-arm64-v1.0.0.zip` 与对应 `.sha256`（零 Homebrew 绝对路径依赖、零版权游戏资产，支持直接解压运行）。

4. **离线运行测试（非侵入式自检与着色器预热）**：
```bash
ALSOFT_DRIVERS=null ./build/macos_host/smoke_test --backend=metal "/path/to/Grand Theft Auto IV-TCE"
./build/macos_host/gta4_metal_selftest
./build/macos_host/gta4_neon_override_test "/path/to/Grand Theft Auto IV-TCE"
```

---

## 6. 日常开发规范与常见坑位

1. **严禁提交任何私有/受版权保护文件**：提交 Git 前务必运行洁净室审计：
   ```bash
   python3 tools/audit/cleanroom_repo_audit.py
   ```
   确认输出 `Clean-room violations: 0` 与 `Tier 0 Clean-Room Audit: PASS`。
2. **禁止 ARM64 SVE 指令**：骁龙 8 Gen 2 的 Kryo/Android 内核不保证用户态 SVE 安全；所有 ARM64 目标必须保持：
   `-march=armv8.5-a+crypto+fp16+dotprod+rcpc+i8mm+bf16 -mtune=cortex-x3`（已在 `build_android_arm64.sh` 与 `android/app/src/main/cpp/CMakeLists.txt` 中锁定）。
3. **新增 Native Override 的同步流程**：
   当你在 `runtime/native_overrides/` 中添加新的 RVA 原生覆盖时，必须在 `tools/lift/gta4_lift.py` 的跳板/覆盖映射表中同步注册，并重新运行 `bash tools/lift/build_lifted.sh` 更新 `gta4_lifted_table.c` 与双架构 `.a` 归档，再编译 APK。
4. **严格保持原生 `1920x1080`**：所有画质 Preset（包括 `Endurance`）均不得通过降低渲染分辨率虚标帧率；性能优化围绕 RAGE `grcCommandBuffer` 消除虚表、D3D9 桥接快路径、Turnip/DXVK 管线预热与 ADPF 三丛集核调度推进。
5. **RP6 自动化测试避坑**：
   - 真机保持亮屏测试请使用 `adb shell cmd battery reset` + `adb shell svc power stayon true` + `KEYCODE_WAKEUP`，**不要使用 `cmd battery unplug`**（会令 `stayon true` 失效导致 15s 息屏触发 `nativePause(1)`）。
   - 在 Windows PowerShell 中截取真机画面，请先 `adb shell screencap -p /sdcard/tmp.png` 再 `adb pull`（避免 `exec-out` 重定向被 PS 转为 UTF-16 破坏 PNG 文件头）。

---

## 7. 设计文档导航

本仓库包含完整的中架构设计蓝图与四份子系统工程附录，适合在离线或新设备接手时快速对齐设计细节：

| 文档 | 内容摘要 |
| :--- | :--- |
| **[docs/IMPLEMENTATION_PLAN.md](docs/IMPLEMENTATION_PLAN.md)** | 全栈总架构蓝图：PE 基线、静态重编译与 Native Overrides、4 GiB 内存池与调度、RAGE D3D9/HLE/PC 修复、5.5" UI 规划与 5-Tier 验收总表 |
| **[docs/drafts/01_recomp_and_perf.md](docs/drafts/01_recomp_and_perf.md)** | 附录一：PE 节区指纹、`0x8F0` TLS 与 SafeSEH、`gta4_lift.py` 指令优化 Pass、ThinLTO 预算、`zlib-ng`/Math 原生覆盖与 SD8 Gen 2 三丛集调度 |
| **[docs/drafts/02_gfx_media_and_fixes.md](docs/drafts/02_gfx_media_and_fixes.md)** | 附录二：RAGE D3D9 SwapChain/MRT/`INTZ`/VTF、StateCache/常量合并、Adreno 740 Turnip/KGSL、21 DLL HLE、OpenAL+EAX、FFmpeg Bink/WMV、`CRYPT32` 互通与 `rage_fixes` |
| **[docs/drafts/03_rp6_55inch_ui_ux.md](docs/drafts/03_rp6_55inch_ui_ux.md)** | 附录三：401 PPI 物理光学模型、`hud.dat` VFS 缩放、`MiSans` 图集、Retro/Xbox 动态图标、Hall/IMU/Rumble 与 Kotlin 启动器 |
| **[docs/drafts/04_test_and_acceptance.md](docs/drafts/04_test_and_acceptance.md)** | 附录四：Tier 0–Tier 4 门禁、84 项双架构 `smoke_test`、子系统差分测试、三部曲回归路由与真机烤机验收规范 |
