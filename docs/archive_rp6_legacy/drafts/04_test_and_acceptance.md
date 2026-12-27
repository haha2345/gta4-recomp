# GTA IV: The Complete Edition（RP6 原生静态重编译版）5-Tier 端到端自动化测试、性能基准与发布验收架构规范

> **文档归属与适用范围**：本文档为 `gta4-recomp` 项目（将 *Grand Theft Auto IV: The Complete Edition* v1.2.0.59 静态重编译并原生移植至 **Retroid Pocket 6** / Qualcomm Snapdragon 8 Gen 2 / Adreno 740 / 5.5 英寸 1920×1080@60Hz AMOLED）的**验证、自动化测试、性能基准与发布验收架构总规范**。
> **洁净室边界声明**：本规范全流程遵循严格 Clean-Room 原则，不依赖任何第三方闭源 `.asi` 插件，不引用任何 DRM 模块（`1911.dll`、`launc.dll`、`MTLX.dll`、`socialclub.dll`、`orig_socialclub.dll`）或 `GTAIV.exe` 中 `RVA >= 0x00A72F00` 的尾随数据区。

---

## 1. 既有验证基础设施调研与基线对比

在制定 `gta4-recomp` 的 5-Tier 质量门禁前，已对复用基座 `dw8-recomp` 与目标机前置调研工程 `Grand Theft Auto IV-TCE/tools` 完成只读深度审计，形成如下工程复用矩阵与痛点基线。

### 1.1 `dw8-recomp` 既有测试基础设施可复用资产

| 既有资产 | 路径 | 已验证能力 | 在 `gta4-recomp` 中的演进方向 |
| :--- | :--- | :--- | :--- |
| 独立运行时冒烟测试 | [smoke_test.c](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) | 952 行代码覆盖 17 组核心测试（4 GiB 映射、PE 加载与 201/201 IAT 解析、O(1) 边界标签堆合并与 `MADV_DONTNEED`、CTAB 与 D3D9 状态过滤器、DirectXMath 矩阵/四元数、VCOMP 多线程、`CRITICAL_SECTION` ABA 防护、SIMD NaN 语义与 `rep_movs` 重叠规则、路径缓存） | 扩展为 **80+ 项强制校验**：增加 `0x8F0` B 静态 TLS 生命周期、SafeSEH/`fs:[0]` 异常展开、329 个导入符号解析、RAGE NEON/`zlib-ng` 原生覆盖校验、MRT/INTZ/FP16 与离线 HLE 检验 |
| AArch64 QEMU 端到端验证 | [run_arm64_qemu_test.sh](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/run_arm64_qemu_test.sh) | 5 阶段自动化脚本：ELF64 AArch64 机器码校验、`nm` 零 Bionic 符号污染审计、无头运行时交叉编译、`qemu-aarch64` 运行 `smoke_test_arm64` 及 30 帧真实启动 | 升级验证 `libgta4_lifted_arm64.a` 与 `libgta4recomp.so`，接入 256 分片 ThinLTO 产物检查与 30 帧 RAGE 引擎初始化无头验证 |
| BYOG 资产校验器 | [verify_dw8_assets.py](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/asset_check/verify_dw8_assets.py) | SHA-256 基准校验、核心二进制与分包完整性检查、存储占用分层估算 | 演化为 `verify_gta4_assets.py`，增加三部曲 6 份 `american.gxt`、49 个 `.rpf`、260 个 `.img`、192 个 `.wtd` 与 MiSans 100% 字形覆盖校验 |
| D3D9/Vulkan 独立自检 | [dxvk_selftest.cpp](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/dxvk_selftest.cpp) | SDL2 WSI + `libdxvk_d3d9.so` + Lavapipe 绘制 RGB 三角形、回读 `GetRenderTargetData` 并导出 PPM 校验像素 | 升级为 `gta4_dxvk_selftest`，覆盖 4 路 G-Buffer MRT、FP16 HDR、`INTZ` 硬件深度采样、SM 3.0 VTF 及 `4×4` 黑块扫描器 |
| 音频与输入独立自检 | [faudio_sdl_selftest.c](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_sdl_selftest.c) | 完整测试音频 COM 管线、回调计数、播放采样推进及 SDL2 窗口/手柄输入回读 | 演化为 `gta4_openal_selftest` 与 `gta4_media_selftest`，覆盖 OpenAL Soft + AAudio 环形缓冲延迟、FFmpeg Bink 16-API 与 WMV 电台流 |
| 桌面端脚本化实机回归 | [run_menu_battle_test.sh](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/run_menu_battle_test.sh) & [run_vulkan_capture.sh](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/run_vulkan_capture.sh) | `--input-script` 确定性输入时间轴 + `--dump-frame` 抓帧 + 非黑像素占比断言（参见 [phase5_milestone_report.md](file:///D:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/phase5_milestone_report.md) 的 2,450 帧实机经验） | 移植为三部曲自动化回放驱动器（支持存档注入、脚本回放、无损 PNG 导出与 Tier 3 OCR/包围盒审计） |

### 1.2 `Grand Theft Auto IV-TCE/tools` 与 Winlator/Box64 实测痛苦基线

通过对 `Grand Theft Auto IV-TCE/tools` 中既有工具链与 RP6 实测日志的只读分析，提取出必须被原生静态重编译彻底超越的实测基线：

1. **配置与资源校验机制**：[rp6_quality_gate.py](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/rp6_quality_gate.py) 验证了 `RSC05`（`0x05435352`, ver=8）WTD zlib 解压长度一致性、`american.gxt` v4（`\x04\x00\x10\x00TABL`）头校验及 `char_table.dat`（14,072 B，3,517 个 UTF-32 码点）字库一致性；[deploy_to_rp6.py](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/deploy_to_rp6.py) 证明了小文件打包 tar 批推策略对规避 Android `/dev/fuse` 性能开销的必要性。
2. **Winlator/Box64 720p 实测瓶颈（待超越基线）**：
   - **极高热负荷**：在 [rp6_hw_720p.json](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/rp6_hw_720p.json)（13 轮连续硬件采样）中，仅运行 **1280×720** 分辨率即测得 SoC 热点温度均值 **89.5°C**、峰值高达 **93.9°C**（`cpu-1-9` 持续在 86.4–93.1°C 区间），触发严重热边缘风险；
   - **高转译 CPU 开销**：`GTAIV.exe` 单进程平均 CPU 占用率达 **108.1%**（峰值 **115.0%**），叠加 `com.winlator`（~16.5%）、`wine`（~6.8–15.7%）与 `wineserver`（~7.5%）后存在大量动态转译与跨进程 IPC 损耗；
   - **流式加载卡顿与内存突增**：在 [RP6_PerfLog_720p_check.csv](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/RP6_PerfLog_720p_check.csv) 中，尽管均帧维持 ~60 FPS（参考 [RP6_Status_720p_bench.json](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/RP6_Status_720p_bench.json)），但场景流式加载阶段 `P99` 帧时间剧烈飙升至 **32.48–36.12 ms**（瞬时掉至 55.85 FPS），Working Set 从 1,012 MB 突增至 1,533 MB，且进程线程数在 37–44 间波动；
   - **大小核调度漂移**：[sample_rp6_hw.py](file:///d:/BaiduNetdiskDownload/Grand%20Theft%20Auto%20IV-TCE/tools/sample_rp6_hw.py) 的 `affinity_dump` 在 40 个线程中检出 `little_violators = 1`（存在线程突破 `0xF8` 掩码漂移至 A510 小核）。
   - **原生架构验收定位**：`gta4-recomp` 必须在 **1920×1080 Enhanced High** 预设下，达成比 Winlator 720p 更低的整机功耗与温度（**`< 78°C`**）、更低的 P99 延迟（**`< 18.0 ms`**）及 **0 小核违规**。

---

## 2. 5-Tier 端到端自动化验证与质量门禁总览

整个质量保障体系分为 5 个递进层级（Tier 0 ～ Tier 4），遵循“越靠左越快、越靠右越贴近 RP6 真机全栈”的漏斗原则。任何层级出现 `FAIL` 即触发对应阶段的**硬阻断（Hard Gate）**。

```mermaid
flowchart LR
    T0["Tier 0: 洁净室与 BYOG 资产门禁<br/>(Host Python / < 30s)"] --> T1["Tier 1: 静态提升与 Host/QEMU 单测<br/>(x86_64 + qemu-aarch64 / < 8m)"]
    T1 --> T2["Tier 2: 子系统与 Native Override 差分<br/>(Lavapipe + NEON 基准 / < 5m)"]
    T2 --> T3["Tier 3: 5.5 英寸 1080p UI/字体人体工学<br/>(帧缓冲捕获 + OCR/包围盒 / < 4m)"]
    T3 --> T4["Tier 4: 三部曲回归与 RP6 真机遥测<br/>(ADB + KGSL + Thermal Soak / 75m)"]
    T4 --> RC["Release Acceptance Sign-off<br/>(release_acceptance_report.json)"]
```

### 2.1 分层门禁矩阵总览

| 层级 | 核心验证对象 | 执行环境 | 触发频率 | 耗时预算 | 关键一票否决条件 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Tier 0** | Clean-Room 合规、BYOG 目录、6×GXT/RPF/IMG/WTD、MiSans 字库 | Host Python 3 | 每次 Commit / 构建前 | `< 30 s` | 发现任何版权字节、DRM 引用、校验和不匹配或缺失字符 |
| **Tier 1** | `gta4_lift.py`、EFLAGS DCE、x87/SSE→NEON、TLS/SEH、80+ 项 `smoke_test` | WSL2 x86_64 & `qemu-aarch64` | 每次 PR / 提升器变更 | `< 8 min` | `RECOMP_TODO > 0`、指令差分失败、Bionic 污染、任意检查项失败 |
| **Tier 2** | `zlib-ng`、RAGE NEON 数学、DXVK MRT/FP16/INTZ/黑块、OpenAL、FFmpeg Bink/WMV、`CRYPT32` 原子存档 | WSL2 + Lavapipe / RP6 微基准 | 每次运行时子系统变更 | `< 5 min` | `zlib-ng < 3x`、`max_ulp > 4`、黑块 `> 0`、XRun `> 0`、断电损坏 |
| **Tier 3** | 1920×1080 字体物理尺寸、Pill 对比度、安全区防裁切、Retro/Xbox 图标 | Host 渲染 / RP6 ADB 截屏 | 每次 UI/Font/HUD 变更 | `< 4 min` | 字幕 `< 30 px`、次级 HUD `< 24 px`、对比度 `< 7:1`、文字重叠/裁切 |
| **Tier 4** | IV/TLAD/TBoGT 剧情路线、电视/电台、1080p60 性能、60 分钟烤机、30 次休眠唤醒 | RP6 真机（ADB 直连） | Nightly / RC 发布前 | `~75 min` | Avg `< 59.5`、1% Low `< 55.0`、P99 `>= 18ms`、温度 `>= 78°C`、Taxi Bug、崩溃 |

---

## 3. Tier 0：Clean-Room 洁净室合规与 BYOG 资产完整性门禁

Tier 0 负责在编译和运行任何代码之前，确保开源代码库绝对洁净且用户自备（BYOG）的游戏数据目录满足结构、加密头与字体渲染的零缺陷前提。

### 3.1 Clean-Room 仓库洁净度审计 (`tools/audit/cleanroom_repo_audit.py`)

1. **零版权字节扫描**：
   - 遍历整个 `gta4-recomp` Git 工作树，禁止提交或跟踪以下扩展名：`*.exe`, `*.dll`, `*.rpf`, `*.img`, `*.wtd`, `*.wdr`, `*.wbd`, `*.wft`, `*.gxt`, `*.bik`, `*.asi`, `*.sco`, `*.dat`（游戏原版数据除外；允许自研洁净 JSON/Markdown/C/C++/Python/Kotlin 源码）。
   - 仅允许白名单内开源字体授权资产或构建期由用户自行引入的字体输入验证逻辑，仓库内**禁止存放任何游戏提取纹理或音频字节**。
2. **禁止区与 DRM 隔离静态扫描**：
   - 使用正则与 AST 扫描全仓库源码（`tools/`、`runtime/`、`android/`），**硬性阻断**任何包含 `1911.dll`、`launc.dll`、`MTLX.dll`、`socialclub.dll`、`orig_socialclub.dll` 的代码引用（允许在合规文档或审计黑名单配置中作为禁止项出现，但在 lifter/runtime 中出现 `LoadLibrary`/字符串匹配即报错，离线 profile/episode HLE 必须采用独立洁净室标识）。
   - 扫描 `gta4_lift.py` 及所有 `RVA` 白名单/切片配置，强制断言任何静态重编译地址范围严格满足 `0x00001000 <= RVA < 0x00A72F00`（`__tmainCRTStartup` 位于 `RVA 0x009F922B`），**严禁读取或提升 `RVA >= 0x00A72F00` 区域**。
3. **零外部 `.asi` 注入依赖检查**：
   - 检查构建脚本与 Android `assets/` 打包清单，确认不存在 `GTAIV.EFLC.FusionFix.asi`、`GTA4.CHS.asi` 或 `dinput8.dll` 挂钩要求，全部修复逻辑必须内建于 `runtime/rage_fixes/`。

### 3.2 BYOG 游戏目录完整性门禁 (`tools/asset_check/verify_gta4_assets.py`)

面向用户指定的 PC 安装目录（如 `Grand Theft Auto IV-TCE`），执行以下逐项校验：

1. **主程序基准校验**：
   - 校验 `GTAIV.exe` 文件大小精确等于 **`28,225,536` 字节**；
   - 校验 SHA-256 精确匹配官方 v1.2.0.59 基线：
     `409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC`；
   - 解析 PE 头验证 `ImageBase == 0x00D90000`、`SizeOfImage == 0x01AEB000`、`AddressOfEntryPoint == 0x009F922B`、`LARGE_ADDRESS_AWARE` 标志置位，且无脏 `d3d9.dll` 残留于游戏根目录。
2. **6 份 `american.gxt` 完整校验**：
   - 逐一检查以下 6 个文件存在且可读：
     - `common/text/american.gxt`
     - `update/common/text/american.gxt`
     - `TLAD/common/text/american.gxt`
     - `update/TLAD/common/text/american.gxt`
     - `TBoGT/common/text/american.gxt`
     - `update/TBoGT/common/text/american.gxt`
   - 解析 GXT v4 头（魔数 `\x04\x00\x10\x00TABL`），遍历全部子表检查 `TKEY` 索引偏移单调性、`TDAT` 越界检查及所有字符串 UTF-16LE `\x00\x00` 终止符完整性。
3. **RPF / IMG / WTD / BIK 全归档深度自检**：
   - **49 个 `.rpf` 归档**：校验前 4 字节魔数为 `RPF3`（`0x33465052`），校验 TOC 大小与加密标记、目录树索引闭环及所有内部条目 `[offset, offset + size]` 不超过归档文件总长度。
   - **260 个 `.img` 归档**：校验 GTA IV IMG v3 魔数、条目数量、2048 字节扇区对齐边界与无截断尾部。
   - **192 个 `.wtd` 纹理字典**：校验 `RSC05`（`magic == 0x05435352`, `version == 8`），利用 `zlib` 解压偏移 `12` 后的载荷并断言 `len(raw) == v_size + p_size`（精确还原 `rp6_quality_gate.py` 校验公式并扩展至全量 192 个 WTD）。
   - **`movies/*.bik` 视频校验**：校验 `burgershot_nosound.bik`、`CNT.bik`、`static.bik`、`static_nosound.bik`、`weazel.bik` 均具有有效 Bink 魔数（`BIKi`/`BIKb` 等）且关键流头可被 `libavformat` 正常打开。

### 3.3 `MiSans` 100% 字形覆盖门禁 (`tools/font_baker/verify_misans_coverage.py`)

针对 5.5 英寸 1080p 高分字体烘焙管线（`MiSans-Medium.ttf` + `MiSansLatin-Medium.ttf` + `MiSans-Demibold.ttf` + `MiSansLatin-Bold.ttf`）：

1. **全码点收集与差集零容忍**：
   - 自动提取上述 **6 份 `american.gxt`** 中全部 UTF-16LE 字符、**`whm_table.dat`**（780,676 B）中 Tw@ 网页汉字/拉丁映射、RP6 Launcher/HUD 新增自定义字符串以及 **`char_table.dat`**（3,517 个基础汉字）的并集 $U_{req}$；
   - 与 `bake_misans.py` 产出的图集索引表 $U_{atlas}$ 求差集：$U_{missing} = U_{req} \setminus U_{atlas}$；
   - **Pass 条件**：`len(U_missing) == 0`（缺失码点数必须为 **0**，覆盖率 **100.00%**），且控制符/颜色转义标签（如 `~r~`、`~b~`、`~PAD_A~` 等）解析后无孤立乱码。
2. **度量与视觉物理合规检查**：
   - 检查 `fonts.dat` 自动生成的所有 `[PROP]` 宽度值满足 `0 < width <= cell_size` 且与字形渲染外接矩形（Bounding Box）一致；
   - 验证烘焙后的 `A8R8G8B8` 字体纹理（单字槽位 `64×64` 或 `80×80`）非空字形 Alpha 最大值 `>= 200`（防止半透明失真），且相邻字形单元之间保留 `>= 2 px` 安全间距（Padding），杜绝纹理双线性采样串色（Texture Bleeding）。

---

## 4. Tier 1：静态提升器与 Host / QEMU 单元测试门禁

Tier 1 验证 x86-32 → C → AArch64 静态重编译工具链的语义等价性、PE 运行时基座正确性，以及产出的真实 AArch64 目标二进制在无外设干扰下的基础指令级可靠性。

### 4.1 `gta4_lift.py --selftest` 自检门禁

在 `tools/lift/gta4_lift.py` 内建 `--selftest` 模式，作为提升器代码任何修改的强制门禁：

1. **零未实现指令 (`RECOMP_TODO == 0`)**：
   - 全量解码 `GTAIV.exe` 的 `.text` 有效段（`RVA 0x00001000..0x00A72EFA`），统计所有反汇编指令与生成 C 函数；
   - **Pass 条件**：`RECOMP_TODO == 0`、`unknown_mnemonic == 0`、所有 RTTI 虚表候选函数入口均可静态解析并分配有效 `L_<VA>` 符号。
2. **EFLAGS 死代码消除（DCE）等价性模糊测试**：
   - 从 `GTAIV.exe` 真实基本块中随机抽取 **10,000+ 条**含条件标志传递序列（包括跨块 `CMP`/`TEST`/`ADD`/`SUB`/`ADC`/`SBB`/`INC`/`DEC` 接 `Jcc`/`CMOVcc`/`SETcc`）；
   - 同时以“保留全量 EFLAGS 更新”与“开启跨块活跃度分析 DCE”两种模式编译为可调用函数，随机喂入边界值（`0, 1, -1, INT_MAX, INT_MIN, 0x80000000`）；
   - **Pass 条件**：100% 测例的最终通用寄存器（`EAX..EDI`）、`ESP` 与可观测标志位输出完全一致（0 差异）。
3. **x87 / SSE / SSE2 / SSE3 → ARM64 NEON 差分测试**：
   - 构建微测试集 `tests/lifter_diff/`，针对 x87（`FLD`/`FSTP`/`FADD`/`FMUL`/`FDIV`/`FCOMIP`/`FSIN`/`FCOS`/`FSQRT`/`FRNDINT`/`FSTCW`/`FLDCW`）与 SSE1/2/3（`MINPS`/`MAXPS`/`HADDPS`/`HSUBPS`/`SHUFPS`/`CVTPS2DQ`/`MOVMSKPS`/`RCPPS`/`RSQRTPS`）各生成 500+ 组测试向量（含 `+0.0/-0.0`、`NaN`/`qNaN`/`sNaN`、`±Inf`、次正规数、饱和转换溢出 `0x80000000`）；
   - 将原生 x86 参考执行结果与提升后 C + NEON 在 `qemu-aarch64` 下的执行结果逐比特（`memcmp` / ULP）比对；
   - **Pass 条件**：
     - 精确算术/逻辑/置换/NaN 选择指令（如 `MINPS`/`MAXPS` 第二操作数优先语义、`HADDPS`）：**`0` ULP（逐比特一致）**；
     - 近似倒数/平方根倒数指令（`RCPPS`/`RSQRTPS`）：相对误差 **`<= 1.5 * 2^-12`**（符合 Intel SDM 规范且不触发 NaN 传播错误）；
     - x87 80-bit/64-bit 模式切换下的关键物理与渲染矩阵序列：累计误差 **`<= 1e-6`**。

### 4.2 PE 静态 TLS (`0x8F0` B) 与 SEH Unwind 专项测试

针对 GTA IV 与 DW8 的最大底层差异——**PE 静态 TLS 与异常展开**，设置独立压力与边界测试：

1. **静态 TLS 目录与生命周期验证**：
   - 验证 PE 加载器准确解析 TLS 目录（`Start=0x0262C000`, `End=0x0262C8F0`, 模板长度 **`0x8F0` = 2,288 字节**，`IndexVA=0x0213BA14`, `CallbacksVA=0x01805614`）；
   - 验证主线程及并发创建/销毁的 **1,000 个短生命周期 Guest 线程**（`CreateThread`/`ExitThread`）均在私有 TIB 的 `fs:[0x2C]` 隐式 TLS 指针数组中分配独立的 `0x8F0` 字节副本，模板初值（`.tls` 原始字节）100% 正确拷贝，且 `TlsCallback` 按 `DLL_PROCESS_ATTACH` → `DLL_THREAD_ATTACH` → `DLL_THREAD_DETACH` → `DLL_PROCESS_DETACH` 时序精确回调；
   - 验证并发 `TlsAlloc`/`TlsGetValue`/`TlsSetValue`/`TlsFree`（含超过 64 槽位进入扩展 TLS 页的场景）无槽位冲突，线程退出后 TLS 内存与 OS 资源净泄漏为 **0 字节**。
2. **SafeSEH / `fs:[0]` 异常链与展开测试**：
   - 验证 Guest 代码注册 `fs:[0]` 链节点（如 MSVC 2012 `__try/__except` 与 `_SEH_prolog4`），触发除零、访问受保护页与显式 `RaiseException`；
   - 校验异常分发器按链表顺序调用过滤器、正确匹配 `EXCEPTION_EXECUTE_HANDLER` / `EXCEPTION_CONTINUE_SEARCH` / `EXCEPTION_CONTINUE_EXECUTION`、正确执行局部展开（`_local_unwind4`）与 SafeSEH 合法地址表校验，并在异常恢复后保证 `ESP` 与易失/非易失寄存器状态严格合规。

### 4.3 80+ 项 `smoke_test` 双架构执行（WSL2 x86_64 & `qemu-aarch64`）

将 `dw8-recomp/host_pc/smoke_test.c`（27 项检查）全面扩充为 `gta4-recomp` 的 **84 项双架构冒烟测试**（`host_pc/smoke_test.c`），同一套源码分别通过：
- **WSL2 Host x86_64**（Clang `-O3` 原生编译直接运行）
- **QEMU AArch64**（通过升级版 `tools/android/run_arm64_qemu_test.sh` 对接 NDK r27c 编译产出的 `libgta4_lifted_arm64.a` / `libgta4recomp.so`，先执行 `readelf -h` 全 AArch64 目标文件检查与 `nm` **0 Bionic 污染符号**审计，再经 `qemu-aarch64 -L /usr/aarch64-linux-gnu` 执行 `smoke_test_arm64` 及 `gta4_host_arm64 --max-frames 30`）。

| 检查分组 | 数量 | 核心断言内容 |
| :--- | :---: | :--- |
| 1. 4 GiB LAA 内存窗口与保护页 | 6 | `0x00000000..0xFFFFFFFF` 映射基址、`PAGE_NOACCESS` 越界捕获、高地址 `> 2 GiB` LAA 指针读写与原位保护恢复 |
| 2. PE 加载与 329 导入表解析 | 8 | `GTAIV.exe` 加载、`ImageBase=0x00D90000`、`EntryPoint=0x0178922B`、21 个 DLL 共 329/329 导入解析（0 未解析）、`.reloc` 重定位跳过、RTTI 虚表指针完整性 |
| 3. 静态 TLS (`0x8F0` B) 与 SEH | 8 | 主/子线程 `fs:[0x2C]` 隔离、1,000 次线程启停零泄漏、`TlsAlloc` 扩展槽、`fs:[0]` 嵌套展开与恢复后 `ESP` 零偏差 |
| 4. O(1) 堆合并与防 Taxi Bug 池 | 10 | 16B 对齐分配、前后向 O(1) 边界标签合并、`MADV_DONTNEED` 页回收、原地 `HeapReAlloc`、4,096 轮随机大小碎片压力测试（0 水位漂移）、流式专用 Pool 隔离 |
| 5. CPU 核心/FPU/SIMD/字符串指令 | 12 | `CPU::xmm` 16B 对齐、`MINPS`/`MAXPS` NaN、`HADDPS`/`SHUFPS`、x87 精度切换、`rep_movs` LZ77 前向重叠 RLE、原子 `LOCK CMPXCHG8B` |
| 6. Win32 文件/注册表/路径缓存 | 10 | 大小写不敏感路径缓存命中与 O(1) 失效、`OVERLAPPED` 异步 RPF 读取、`CRITICAL_SECTION` 递归与 ABA 防护、事件/信号量/Fiber 调度 |
| 7. D3D9 桥接/CTAB/状态过滤/MRT | 10 | `Direct3DCreate9`→`CreateDevice`→`SwapChain::Present`、CTAB 矩阵数组批量上传、冗余状态过滤命中、MRT `0..3` 与 `INTZ` 绑定状态跟踪 |
| 8. 原生 C++ 覆盖层（Native Overrides） | 8 | `zlib-ng` RPF/WTD 解压一致、MSVC `memcpy`/`qsort` 覆盖、`atStringHash` 一致性、`rage::Matrix34`/`Matrix44` 蒙皮精度、Frustum 剔除 |
| 9. 音视频/存档/离线 HLE 桩 | 12 | OpenAL `DSOUND` 混音创建、`WMVCore` 流初始化、`binkw32` 16-API 符号与帧缓冲注册、`CRYPT32` 保护/解保护、`steam_api`/RGSC 离线三部曲解锁 |
| **合计** | **84** | **要求 84/84 全部 `[PASS]`，且在 x86_64 与 `qemu-aarch64` 下输出 `=== ALL 84 SMOKE TESTS PASSED ===`** |

---

## 5. Tier 2：子系统与原生 C++ 覆盖层（Native Overrides）差分测试

Tier 2 聚焦于 `gta4-recomp` 为超越 Winlator 与 PC 原版性能而引入的所有原生 C++/NEON 加速模块与第三方真后端（DXVK-Native、OpenAL Soft、FFmpeg、`zlib-ng`）。

### 5.1 `zlib-ng` NEON vs 参考 `zlib` 差分与吞吐基准 (`tests/bench_zlib_ng.c`)

- **测试样本**：从用户 BYOG 目录提取 **200 个真实载荷**（覆盖 `update/pc/textures/*.wtd` 的 `RSC05` 流、`pc/models/cdimages/*.img` 内 `.wdr`/`.wdd` 资源块及 `.rpf` 压缩节点，总量约 256 MiB）。
- **正确性断言**：逐块对比原版参考 `zlib 1.2.13` `inflate` 与原生 `zlib-ng`（启用 `ARMv8-CRC` + NEON）的解压输出字节流及 CRC32，要求 **100% Bit-Exact 一致（0 字节偏差）**，并对截断/损坏流正确返回 `Z_DATA_ERROR` 而不越界崩溃。
- **吞吐性能门禁**：在 RP6 AArch64（或同代 ARM64 核心锁定单核测试）下，对比标准 `zlib` 软件解压缩吞吐率，要求综合加速比 **`>= 3.0x`**（目标 `3.5x–5.0x`）。

### 5.2 RAGE NEON 数学、蒙皮与剔除数值精度门禁 (`tests/diff_rage_math.cpp`)

针对 `runtime/native_overrides/` 中替代原生 x86 代码的 `rage::Matrix34`、`rage::Matrix44`、四元数插值、骨骼矩阵调色板蒙皮（Skinning）、视锥剔除（Frustum Culling）及 Bullet 窄相数学热点：

- **输入数据集**：10,000 组合成样本 + 从 GTA IV 实际运行期录制的 2,000 帧场景变换/骨骼姿态快照，包含正交矩阵、退化奇异矩阵、极小角度四元数与大世界坐标（`±4000.0f`）。
- **差分基准**：同时对照双精度参考实现（`double`）与提升后原版 x86 函数（`L_<VA>`）。
- **Pass 条件**：
  - 矩阵乘法/蒙皮变换/四元数归一化各分量最大误差满足 **`max_ulp <= 4` 且绝对/相对容差 `eps <= 1e-5`**；
  - 视锥剔除布尔判定结果与参考实现一致性 **`>= 99.99%`**，且仅允许在包围球精确切面 `|dist| < 1e-5` 边界出现（禁止假剔除导致的画面闪烁）。

### 5.3 DXVK-Native MRT / FP16 / INTZ 与 Turnip 零黑块自检 (`gta4_dxvk_selftest`)

在 `dw8-recomp` `dxvk_selftest.cpp` 基础上，构建面向 RAGE 延迟渲染管线与 Adreno 740 Turnip 驱动的专项自检：

1. **延迟管线能力矩阵验证**：
   - `SetRenderTarget(0..3)` 4 路 G-Buffer MRT 同时写入（Albedo / Normal / Specular / Depth-Velocity），回读全部 4 个渲染目标验证独立像素着色器输出无通道串扰；
   - 创建并采样 `D3DFMT_A16B16G16R16F`、`D3DFMT_G16R16F`、`D3DFMT_R32F` HDR 浮点纹理（验证超过 `1.0` 的高光值 `[2.5, 4.0, 0.5, 1.0]` 无钳制截断）；
   - 创建 `MAKEFOURCC('I','N','T','Z')` 硬件深度缓冲并作为着色器纹理采样，验证线性深度重建精度；
   - 验证 SM 3.0 **顶点纹理拾取（VTF）**、动态 VB/IB `D3DLOCK_DISCARD` / `D3DLOCK_NOOVERWRITE` 环形子分配，以及 `IDirect3DSwapChain9::Present` 正常递增呈现计数。
2. **Turnip 零黑块（`4×4` 网格扫描器）门禁**：
   - 针对 Adreno Turnip 开启 GPL 时易出现的“着色器编译缺失/黑色矩形网格块”历史顽疾，在 `gta4_dxvk_selftest` 与 Tier 4 实机抓帧器中嵌入 **`4×4` 黑块扫描器（Black-Tile Grid Scanner）**：
     - 将 1920×1080 画面划分为 `16×16`（或按屏幕均分 `4×4` 区域及内部 `16×16` 子块）网格；
     - 在非纯黑转场帧（全屏非黑像素占比 `> 30%`）中，检测是否存在孤立矩形块满足“块内 100% 像素 `R+G+B <= 6`，且四邻域块均值亮度 `> 45`”；
   - **Pass 条件**：验证 Turnip + `dxvk.enableGraphicsPipelineLibrary = False` + 预热 `DXVK_STATE_CACHE` 配置下，异常黑块检出数为 **`0`**。

### 5.4 OpenAL Soft 3D 环形缓冲区延迟与欠载测试 (`gta4_openal_selftest`)

- **测试场景**：模拟 `DSOUND.dll`（`DirectSoundCreate8`）在自由城闹市交火场景下的极限并发：64 个同时发声的 3D 点声源（随时间做圆周运动测试多普勒频移）+ 1 路 EAX 室内混响子混音 + 2 路立体声流式缓冲（模拟载具电台）。
- **Pass 条件**：
  - 连续运行 60 秒（48 kHz / 16-bit / 512 帧周期），通过 AAudio/OpenAL 回调时间戳测量端到端环形缓冲区延迟 **`< 25.0 ms`**；
  - **缓冲欠载次数（Underrun / XRun）== `0`**；
  - 3D 距离衰减与左右声道声像（Pan）增益曲线与 DirectSound3D 参考模型误差 `< 0.5 dB`。

### 5.5 FFmpeg Bink 16-API & WMV 电台解码测试 (`gta4_media_selftest`)

1. **Bink 16-API 零拷贝与画质一致性**：
   - 完整测试 `binkw32.dll` 全部 **16 个 stdcall 导出函数**（`_BinkOpen@8`、`_BinkGetFrameBuffersInfo@8`、`_BinkRegisterFrameBuffers@8`、`_BinkDoFrame@4`、`_BinkNextFrame@4`、`_BinkWait@4`、`_BinkPause@8`、`_BinkSetVolume@12`、`_BinkClose@4` 等）；
   - 以真实游戏视频 `movies/static.bik` 与 `movies/burgershot_nosound.bik` 连续解码前 120 帧，验证 FFmpeg `libavcodec` 原生 `bink` 解码器将 `Y/cR/cB/A` 平面零拷贝写入 RAGE 注册的 `BINKFRAMEBUFFERS` 结构且无越界（尾部金丝雀哨兵完好）；
   - 将输出 YUV420P 帧与独立参考 `ffmpeg` CLI 解码出的 YUV 帧逐帧比对，要求 **PSNR `>= 48.0 dB`**（或像素值绝对差 `<= 1` / CRC 精确匹配）。
2. **`WMVCore.DLL` 电台流解码**：
   - 使用 `WMCreateReader` / `WMCreateSyncReader` 打开真实电台 RPF 抽取的 WMA/WMV 音频流，连续执行 `Start`、`GetNextSample`、`SetRange`（Seek 跳转）与关闭，验证输出 PCM 采样率、声道数、PTS 单调递增及 **0 解码错误 / 0 内存泄漏**。

### 5.6 `CRYPT32` PC ↔ RP6 双向存档与断电恢复测试 (`tests/save_roundtrip_test`)

1. **PC ↔ RP6 双向 Round-Trip 校验**：
   - 读取 `tools/test_saves/profile/SGTA410` ～ `SGTA414` 实机存档，经原生 `CryptUnprotectData` 兼容层解包校验内部 RAGE 存档头与校验和；
   - 在 RP6 运行时保存修改后的存档，通过 `CryptProtectData` 兼容层封装后再导回 PC 原版环境校验（及反向导入），确保 **双向 100% 互通**。
2. **原子落盘与断电故障注入（Fault Injection）**：
   - 验证紧急/常规存档写入严格执行 **`.tmp` → `fflush`/`fsync` → 备份旧档为 `.bak` → 原子 `rename` 覆盖** 状态机；
   - 通过测试钩子在 `write(.tmp)` 中途、`fsync` 前后及 `rename` 前注入 `SIGKILL` 模拟低电量断电；
   - **Pass 条件**：重启后自动恢复引擎在 100% 故障场景下都能无损挂载主档或自动回退 `.bak` 备份，**0 存档损毁、0 进度丢失**。

---

## 6. Tier 3：5.5 英寸 1080p 小屏 UI/字体视觉与人体工学门禁

Retroid Pocket 6 配备 **5.5 英寸 1920×1080@60Hz AMOLED** 屏幕（像素密度 **401 PPI**，单个物理像素仅 `0.0634 mm`，典型掌机握持视距 `28–35 cm`）。PC 原版在 24–27 寸桌面显示器下可读的字号在 5.5 寸屏幕上会缩水为难以辨认的“蚂蚁字”。Tier 3 建立自动化视觉与人体工学门禁，确保每一版构建均达到成熟掌机级阅读体验。

### 6.1 自动化采集与审计架构 (`tools/qa/ui_ergonomics_audit.py`)

采用“**双源对齐审计**”（Dual-Source Alignment）机制，杜绝纯图像 OCR 误报或纯逻辑坐标漏报：
1. **引擎内部包围盒与字号遥测（Ground-Truth Metadata）**：
   - 在测试构建中启用 `GTA4_UI_AUDIT_DUMP=1`，每当触发帧捕获时，原生 `CFont` 与 VFS `hud.dat` 渲染层同步导出当前帧全部活跃 UI/HUD 元素的屏幕像素坐标包围盒 `[x0, y0, x1, y1]`、物理字高（Cap-Height px）、字体族（`MiSans-Medium`/`Demibold`）、前景色、是否启用 Pill 背景板以及控件语义 ID（如 `HUD_SUBITILES`、`HUD_HELP_MESSAGE`、`HUD_PHONE_SCREEN`）。
2. **1920×1080 无损帧缓冲图像分析**：
   - 同步捕获与元数据对应的无损 `1920×1080` RGBA PNG 帧缓冲，使用 Python（Pillow/NumPy + 字符连通域验证/轻量 OCR）在真实像素上复测文字区域真实像素高度、实际渲染对比度及边缘像素连续性。

### 6.2 5.5 英寸 1080p 量化准出阈值表

| 审计维度 | 检查场景与目标元素 | 硬性通过阈值（RP6 Default 1.25x 预设） | 不通过判定（Fail） |
| :--- | :--- | :--- | :--- |
| **主阅读文本字高** | 剧情字幕（`HUD_SUBITILES`）、任务目标提示、大号状态标题 | 物理 Cap-Height **`>= 30 px`**（`>= 1.90 mm`） | 任意字幕行 `< 30 px` |
| **次级 HUD 字高** | 帮助提示（`HUD_HELP_MESSAGE`）、街道/区域名、金钱/弹药/通缉星、手机通讯录/短信、Tw@ 浏览器（`whm`） | 物理 Cap-Height **`>= 24 px`**（`>= 1.52 mm`）；手机激活态放大倍率为 **`1.35x–1.50x`** | 任意可读文本 `< 24 px` |
| **强光/复杂背景对比度** | 字幕与 Top-Left Help 气泡在**正午高光天空 / 夜间霓虹 / 爆炸火光**三类基准帧下的可读性 | 启用 Pill 背板（`rgba(10,12,16,0.68)`）+ 描边阴影后，WCAG 2.1 亮度对比度 **`>= 7.0 : 1`** | 任意基准帧下实测对比度 `< 7.0 : 1` |
| **16:9 安全区与防裁切** | 全屏所有文字、小地图雷达（`HUD_RADAR`）、按键图标、暂停菜单与手机外框 | 距离 `1920×1080` 四边保留安全边距（水平/垂直 **`>= 36 px`**），**0 越界裁切**、**0 CJK 行尾溢出** | 任意有效字符像素触及边缘安全区外或半字截断 |
| **控件零重叠（0 Overlap）** | 字幕 vs 手机弹出窗口 vs 雷达 vs 武器/电台轮盘（`L1+R-Stick`）同时触发 | 任意两个不同语义组文字/图标包围盒 IoU **`== 0.0`**（严格互不相交） | 发生文字压盖或 HUD 相互遮挡 |
| **`[FW: Retro]` vs `[FW: Xbox]` 图标 1:1 映射** | 控制设置键位图鉴、车内/步行交互提示（`~PAD_A~`/`~PAD_B~`/`~PAD_X~`/`~PAD_Y~`） | 分别注入 `persist.sys.gamepad.type=retro` 与 `xbox`，与标准图集模板比对结构相似度 **SSIM `>= 0.98`**；校验 `userSwap XOR hwRetroSwap` 无双重反转 | 按键丝印错位、出现原版 `Xbox 360` 遗留误字或双重反转 |

---

## 7. Tier 4：三部曲实机玩法回归与 RP6 真机硬件遥测门禁

Tier 4 在真实的 **Retroid Pocket 6** 硬件上通过 ADB 全自动驱动游戏，完成跨越 GTA IV 本篇、TLAD、TBoGT 三部曲的核心痛点场景回归与 60 分钟热稳态烤机。

### 7.1 三部曲确定性存档与自动化回归路由

利用并扩充 `tools/test_saves/profile/`（当前含 `SGTA410` ～ `SGTA414`）为标准化回归存档集，配合内建确定性输入回放器（模拟 `RP6_HandheldCore.cpp` 的输入注入机制但直接运行于原生 ARM64 进程内），执行以下 7 条必过回归路由：

| 路由编号 | 作品 | 测试场景 / 任务 | 核心验证目标与物理/渲染检查点 | 采集时长 |
| :--- | :--- | :--- | :--- | :--- |
| **R1** | GTA IV | *The Cousins Bellic* 夜间码头与初段驾驶 | 验证夜间车灯/路灯动态光照、水面反射、湿滑路面高光、Turnip **0 黑块**及字幕 Pill 可读性 | 180 s |
| **R2** | GTA IV | *Star Junction*（时代广场）暴雨高密度车流穿梭 | 验证 **Raindrop 黑点修复**、**Tree Alpha (`4.0`)** 茂密树叶、高密度 NPC/车流下 **0 Taxi Bug** 及流式内存稳态 | 300 s |
| **R3** | GTA IV | *Out of Commission* / *A Revenger's Tragedy* 直升机 QTE | 在 **60 FPS** 锁定下自动化以标准人手频率（~6–8 Hz）连按攀爬键，验证高帧率脚本解耦 **100% 登机成功**（无爬不上机舱门 Bug） | 120 s |
| **R4** | GTA IV | 长读条场景切换与 *Off Route* 类读条关卡 | 验证读条态帧率自动守护锁在 **`30.0 ± 0.5 FPS`**，**0 无限加载死锁**，加载完成后自动恢复 60 FPS | 90 s |
| **R5** | TLAD | 帮派摩托编队高速骑行与弯道追逐 | 验证 **60 FPS** 下摩托车物理抓地力与转向解耦正常（无原版高帧率推头/打滑失控），双核/大核物理负载稳定 | 180 s |
| **R6** | TBoGT | *Buzzard* 武装直升机高空飞行跳伞 + *Maisonette 9* 夜店 | 验证 TBoGT 高度上限与高度计 HUD、跳伞开伞物理、高密度夜店激光/MRT FP16 泛光无过曝与降帧 | 240 s |
| **R7** | 全作通用 | 安全屋电视 Bink 播放 + 载具内连续切台 | 连续播放 `CNT.bik`/`weazel.bik` 60 秒音画同步；载具内连续切换 `>= 10` 个电台（`WMVCore` 解码无爆音、无停顿） | 150 s |

### 7.2 RP6 真机 ADB 硬件遥测与通过阈值（`tools/qa/rp6_hw_bench.py`）

将既有的 `sample_rp6_hw.py` 升级为综合遥测采集器，通过 ADB 联动以下四大数据源：
1. **运行时内建帧遥测（1 Hz 写入 CSV/JSON）**：精确统计每帧间隔（`avg_ms`, `1% Low FPS`, `P95`, `P99`）、Guest 32-bit 堆分配水位与流式池占用、`CPU 7` 驻留时间与亲和掩码自愈计数、黑块扫描结果、Taxi Bug 纹理/模型多样性指纹；
2. **Android Perfetto / `/proc/<pid>/task/*` 调度追踪**：逐线程采样 `Cpus_allowed_list` 与最后运行核（`psr`）及调度驻留占比；
3. **Adreno 740 KGSL 节点**：`/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage` 与 `clock_mhz`；
4. **主板功耗与热区（Thermal Zones + Power Supply）**：`/sys/class/thermal/thermal_zone*` 与 `/sys/class/power_supply/battery/{current_now,voltage_now}` 实时计算整机板级功耗（Watt）。

#### 7.2.1 1920×1080 Enhanced High 预设性能硬指标

| 指标 | 实测对比：Winlator/Box64（720p） | `gta4-recomp`（1080p Enhanced High）准出阈值 | 判定方式 |
| :--- | :--- | :--- | :--- |
| **平均帧率 (`Avg FPS`)** | ~60.0 FPS（720p 降画质） | **`>= 59.5 FPS`** | R1～R6 全路由全程统计 |
| **1% Low 帧率** | 55.85 FPS（加载瞬态跌落） | **`>= 55.0 FPS`** | 剔除 30 FPS 保护态加载界面后的全游戏帧 |
| **`P99` 帧时间** | 17.31 ms（流式期飙升至 **36.12 ms**） | **`< 18.0 ms`** | 每秒窗与全路由 P99 均须达标 |
| **着色器编译黑块** | 依赖运行时缓存，偶发卡顿/闪烁 | **`0` 个异常块** | `4×4` 黑块扫描器实时检出数为 0 |

#### 7.2.2 60 分钟热稳态烤机与能效门禁（Auto 风扇模式）

在 RP6 开启 **Auto 风扇**、屏幕亮度 60%、运行循环混合路线（`R2 Star Junction 暴雨` + `R6 TBoGT 飞行/夜店` 连续循环 **60 分钟**）下执行以下硬性检验：

| 验收维度 | Winlator/Box64 720p 实测参考 | `gta4-recomp` 1080p 准出硬阈值 | 观测与采样方式 |
| :--- | :--- | :--- | :--- |
| **SoC 热稳态上限** | 均值 89.5°C，峰值 **93.9°C** | **`SoC 热点 < 78.0°C`**，零热降频失控（`cpu7` 稳态频率不低于 2.8 GHz 降档基线） | `/sys/class/thermal/thermal_zone*` 1 Hz 采样 |
| **机身握持温度** | 长期高热传导 | 电池/机身表面 `skin` 测温 **`< 43.0°C`**（握持舒适） | `skin`/`battery` thermal zone 采样 |
| **CPU 7 驻留与零小核违规** | `little_violators = 1`；`GTAIV.exe` 占用 108.1%–115% + Wine/Winlator ~30% | 主/渲染线程 **`CPU 7` 驻留率 `>= 95.0%`**；全进程 **`0` 个线程漂移到 A510 小核**（`CPU 0..2`） | Perfetto + `/proc/<pid>/task/*/stat`（排除低功耗音视频/震动独立线程按设计驻留 Silver 核的白名单） |
| **板级功耗与 CPU 开销** | 全转译高开销 | 整机板级功耗显著低于 Winlator 720p 基线（目标降幅 **`>= 30%`**），Guest CPU 负载无冗余转译惩罚 | `voltage_now * current_now` 积分均值 |
| **32-bit 堆与零泄漏** | Working Set 1.01→1.53 GB 剧烈波动 | Guest 32-bit 堆稳态 **`< 3.0 GiB`**；后 50 分钟内存增长斜率 **`0 MB/hr`**（容许采样噪声 `<= 0.5 MB/hr`） | O(1) 堆统计 + `MemAvailable` 线性回归 |
| **零 Taxi Bug 验证** | 原版 PC 大内存碎片下易发 | 全程统计渲染车辆模型 Hash 多样性，**0 次单车种（Taxi）坍缩或纹理丢失告警** | 车辆流式池纹理引用计数与模型种类监控 |

#### 7.2.3 掌机生命周期与强健性压力测试（30 轮休眠/唤醒）

在游戏处于 **3D 实机可操作状态**（含驾驶与交火音频播放中）下，通过 ADB 脚本连续执行 **30 轮**“息屏休眠 → 亮屏恢复 + Home 切出再返回”高压循环：
1. 执行 `adb shell input keyevent POWER` 触发 `onPause`（驻留 3 秒后再次唤醒并解锁/恢复焦点）；
2. 每 5 轮插入一次 `input keyevent KEYCODE_HOME` → 等待 2 秒 → `am start` 切回游戏前台；
3. **Pass 条件**：
   - 30/30 轮 **Vulkan Swapchain 重建耗时 `< 20.0 ms`**；
   - 音频 AAudio 流 `onPause` 毫秒级静音并在 `onResume` 后无缝恢复，**0 爆音、0 音频线程死锁**；
   - 30 轮结束后的 `logcat` 与 `/data/tombstones/` 审计确认 **0 Crash、0 ANR、0 画面黑屏假死**。

---

## 8. 自动化执行脚本规划、统一报告 Schema 与发布准出清单

### 8.1 自动化脚本与源码拓扑规划

```text
gta4-recomp/
├── host_pc/
│   └── smoke_test.c                     # 84+ 项双架构冒烟测试（WSL2 x86_64 & QEMU AArch64）
├── tests/
│   ├── lifter_diff/                     # EFLAGS DCE 与 x87/SSE->NEON 指令差分测试集
│   ├── bench_zlib_ng.c                  # zlib-ng NEON vs zlib 逐字节与 >=3x 吞吐基准
│   ├── diff_rage_math.cpp               # RAGE 矩阵/蒙皮/剔除 ULP <= 4 精度校验
│   ├── gta4_dxvk_selftest.cpp           # MRT/FP16/INTZ/VTF + 4x4 黑块扫描自检
│   ├── gta4_openal_selftest.c           # OpenAL Soft 3D 64 声源 + AAudio XRun=0 自检
│   ├── gta4_media_selftest.c            # FFmpeg Bink 16-API PSNR>=48dB & WMV 电台自检
│   └── save_roundtrip_test.c            # CRYPT32 PC<->RP6 互通与断电 SIGKILL 注入恢复测试
└── tools/
    ├── audit/
    │   └── cleanroom_repo_audit.py      # Tier 0 洁净室零版权字节与禁用区静态审计
    ├── asset_check/
    │   └── verify_gta4_assets.py        # Tier 0 BYOG SHA-256 + 6xGXT + 49 RPF + 260 IMG + 192 WTD
    ├── font_baker/
    │   └── verify_misans_coverage.py    # Tier 0 MiSans 100% 字形零缺失与度量检查
    ├── android/
    │   └── run_arm64_qemu_test.sh       # Tier 1 AArch64 ELF/零 Bionic 检查 + QEMU 84 项冒烟
    └── qa/
        ├── ui_ergonomics_audit.py       # Tier 3 1080p 帧缓冲 OCR/包围盒/对比度/按键图标审计
        ├── run_trilogy_regression.py    # Tier 4 三部曲 R1-R7 存档注入与确定性回放驱动
        └── rp6_hw_bench.py              # Tier 4 ADB Perfetto/KGSL/Thermal/Power 60m 烤机采集
```

### 8.2 统一验收报告 Schema (`release_acceptance_report.json`)

每次发布候选（RC）构建流水线跑完全部 5-Tier 后，自动聚合生成标准 JSON 报告：

```json
{
  "schema_version": "1.0",
  "target_device": "Retroid Pocket 6 (SD8G2 / Adreno 740 / 5.5in 1080p60)",
  "build_commit": "string",
  "tier0_hygiene": {
    "cleanroom_violations": 0,
    "gtaiv_sha256_match": true,
    "gxt_valid_count": 6,
    "rpf_img_wtd_ok": [49, 260, 192],
    "misans_missing_codepoints": 0,
    "passed": true
  },
  "tier1_lifter_and_unit": {
    "recomp_todo_count": 0,
    "eflags_dce_fuzz_cases": 10000,
    "simd_x87_diff_failures": 0,
    "tls_0x8f0_seh_passed": true,
    "smoke_x86_64": "84/84",
    "smoke_qemu_arm64": "84/84",
    "bionic_polluting_symbols": 0,
    "passed": true
  },
  "tier2_subsystems": {
    "zlib_ng_bit_exact": true,
    "zlib_ng_speedup_x": 3.8,
    "rage_math_max_ulp": 2,
    "dxvk_mrt_fp16_intz_ok": true,
    "turnip_black_tiles": 0,
    "openal_latency_ms": 14.2,
    "openal_xruns": 0,
    "bink_min_psnr_db": 52.4,
    "crypt32_roundtrip_and_powerloss_ok": true,
    "passed": true
  },
  "tier3_ui_ergonomics": {
    "min_subtitle_px": 32,
    "min_secondary_hud_px": 25,
    "min_contrast_ratio": 8.4,
    "edge_clipping_count": 0,
    "overlap_count": 0,
    "retro_xbox_glyph_ssim": 0.994,
    "passed": true
  },
  "tier4_rp6_on_device": {
    "routes_passed": ["R1", "R2", "R3", "R4", "R5", "R6", "R7"],
    "avg_fps_1080p": 59.92,
    "low_1pct_fps": 57.40,
    "p99_frametime_ms": 17.15,
    "soak_60m_max_soc_c": 73.6,
    "cpu7_residency_pct": 97.2,
    "little_core_violators": 0,
    "guest_heap_max_gib": 2.18,
    "leak_rate_mb_per_hr": 0.0,
    "taxi_bug_events": 0,
    "power_cycle_30x_max_swapchain_ms": 12.4,
    "crashes_or_anrs": 0,
    "passed": true
  },
  "release_decision": "APPROVED"
}
```

### 8.3 RC 发布准出清单（Sign-off Gate Checklist）

- [ ] **洁净室审计**：仓库含 0 字节原版版权资源，0 DRM 模块引用，0 `.asi` 依赖，全部 6×`american.gxt`、49 `.rpf`、260 `.img`、192 `.wtd` 校验通过，MiSans 字形覆盖率 **100%**。
- [ ] **静态提升双端校验**：`gta4_lift.py --selftest` 报告 **0 `RECOMP_TODO`**、10,000+ EFLAGS DCE 模糊测试全过、x87/SSE→NEON 差分全过；`smoke_test`（84 项）在 WSL2 x86_64 与 `qemu-aarch64` 下 **100% 通过**且 0 Bionic 污染。
- [ ] **子系统加速与画质正确性**：`zlib-ng` 比特精确且加速比 **`>= 3.0x`**；RAGE NEON 数学 **`max_ulp <= 4` / `eps <= 1e-5`**；DXVK MRT/FP16/INTZ 通过且 Turnip 黑块为 **`0`**；OpenAL **`0` XRun**；Bink 16-API PSNR **`>= 48 dB`**；`CRYPT32` 双向存档与断电注入 **0 损坏**。
- [ ] **5.5 英寸 1080p 掌机阅读达标**：主字幕 **`>= 30 px`**、次级 HUD **`>= 24 px`**、对比度 **`>= 7:1`**、0 裁切/0 重叠、`[FW: Retro]` vs `[FW: Xbox]` 图标 **1:1** 准确。
- [ ] **RP6 真机性能、热稳与稳定性达标**：GTA IV / TLAD / TBoGT 全路由回归通过；1080p Enhanced High **`Avg >= 59.5 FPS`**、**`1% Low >= 55.0 FPS`**、**`P99 < 18.0 ms`**；60 分钟烤机 **`SoC < 78°C`**、**`CPU 7 >= 95%`**、0 小核违规、内存 `< 3.0 GiB` 且 **`0 MB/hr`** 泄漏、0 Taxi Bug；30 次电源键休眠唤醒 Swapchain 恢复 **`< 20 ms`** 且 **0 崩溃**。
