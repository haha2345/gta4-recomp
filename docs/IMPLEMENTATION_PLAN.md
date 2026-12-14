# GTA IV: The Complete Edition（v1.2.0.59）Retroid Pocket 6 原生 ARM64 静态重编译总架构蓝图

> **项目定位**：将 *Grand Theft Auto IV: The Complete Edition*（含 **GTA IV 本体 + The Lost and Damned [TLAD] + The Ballad of Gay Tony [TBoGT]**，v1.2.0.59 x86-32 PE）通过 **Clean-Room 静态重编译（Static Recompilation）+ 原生 C++/NEON 引擎热路径覆盖 + 5.5 英寸掌机专项 UX 重构**，原生移植至 **Retroid Pocket 6**（Android ARM64）。
> **目标硬件**：Retroid Pocket 6（高通骁龙 8 Gen 2 / QCS8550：`1× Cortex-X3 @ 3.19 GHz [CPU 7]` + `4× Gold A715/A710 @ 2.80 GHz [CPU 3-6]` + `3× Silver A510 @ 2.02 GHz [CPU 0-2]`，Adreno 740 GPU，主动散热风扇，5.5 英寸 `1920×1080@60Hz` AMOLED [`401 PPI`]，Hall 摇杆与线性霍尔 L2/R2，6 轴 IMU 陀螺仪，线性震动马达，Android 13 / `arm64-v8a`）。
> **洁净室与 BYOG 合规原则**：本仓库严格执行 **BYOG（Bring Your Own Game）** 政策——不存储任何原版可执行文件、游戏资产、商业字体包、重编译产物 C 源码或私有签名密钥；对 `GTAIV.exe` 的分析严格限定于合法 `.text` 边界（`RVA 0x00001000..0x00A72EFA`）与标准 PE 数据段，**严禁触及 `RVA >= 0x00A72F00` 尾部填充区及任何第三方 DRM/保护壳/启动器/破解外挂 DLL**，并彻底废除 `.asi` 插件注入机制。

---

## 1. 执行摘要与量化工程目标

在 Retroid Pocket 6 上通过 Winlator/Box64 运行 PC 原版 GTA IV（仅 `720p` 降画质）存在动态转译与 Wineserver IPC 严重损耗、SoC 热失控、流式加载 P99 尖峰卡顿、小核亲和漂移以及 5.5 英寸小屏文字“蚂蚁化”等结构性瓶颈。`gta4-recomp` 通过全量静态 AOT 重编译、关键 RAGE/CRT 函数原生 ARM64 覆盖、无锁 D3D9→DXVK 状态管线与 5.5 英寸人体工学重排，实现**在更高分辨率（`1080p`）与更强画质（Console+）下反超 Winlator 720p 与原版 PC 的能效及稳定性**。

### 1.1 量化验收目标与基线对比

| 验收维度 | Winlator/Box64（720p 实测基线） | PC 原版遗留缺陷 | `gta4-recomp`（RP6 1080p Enhanced High 硬目标） |
| :--- | :--- | :--- | :--- |
| **渲染分辨率与帧率** | 1280×720 降画质 ~60.0 FPS（`1% Low 55.85 FPS`） | 60 FPS 下摩托打滑、过场缩放、QTE 死锁、读条卡死 | **`1920×1080`：`Avg >= 59.5 FPS`，`1% Low >= 55.0 FPS`** |
| **帧时间 P99 延迟** | 17.31 ms（流式加载期飙升至 **`32.48–36.12 ms`**） | 32 位堆碎片导致流式期大卡顿与 **Taxi Bug** | **`P99 < 18.0 ms`**（`zlib-ng` NEON + `768 MiB` 独立流式池） |
| **CPU 开销与大小核调度** | `GTAIV.exe` 均占 `108.1%`（峰值 `115.0%`）+ Wine/Winlator ~30%；`little_violators = 1` | 无拓扑感知 | **`CPU 7` 驻留率 `>= 95.0%`，`0` 小核违规线程**，独立 `GTA4_Rumble` 隔离 ART 回调 |
| **热稳态与整机功耗** | 13 轮采样均温 `89.5°C`，峰值 **`93.9°C`**（`cpu-1-9` 86.4–93.1°C） | — | **60 分钟烤机 `SoC < 78.0°C`**（机身表面 `< 43.0°C`），板级功耗降幅 **`>= 30%`** |
| **内存稳态与零泄漏** | Working Set `1,012 MB -> 1,533 MB` 剧烈波动 | 2 GiB 非隔离空间下 Taxi Bug / OOM | 4 GiB LAA 窗口（`2.75 GiB` 堆 + `768 MiB` 池），稳态 `< 3.0 GiB`，**`0 MB/hr` 泄漏，0 Taxi Bug** |
| **画质与渲染稳定性** | 依赖运行时编译 cache，偶发着色器卡顿/黑块 | PC 砍掉主机自动曝光、植被 Alpha 0.625、雨滴黑斑 | **Console+ 画质**（自动曝光、4-tap PCF 级联柔影、Tree Alpha `4.0`、16x AF），**Turnip `0` 黑色网格块** |
| **5.5" 1080p 阅读与字体** | 字幕 ~23 px、提示 ~18 px、手机 ~12 px，DXT5 糊字 | 依赖 `GTA4.CHS.asi` 外挂与粗糙字体方框 | **一级文本 `>= 30 px`、次级 `>= 24 px`**，Pill 对比度 **`>= 7:1`**，`MiSans` 无损 `A8R8G8B8` 零缺字 |
| **掌机生命周期与存档** | 无原生休眠保护，PC 存档 `CryptProtectData` 跨端不兼容 | 绑机密钥匙难迁移 | **`< 20.0 ms`** 息屏热恢复（30 轮 0 崩溃）、`<=5%` 低电紧急原子存档、**PC↔RP6 双向互通** |
| **三部曲与离线支持** | 依赖外置启动器与登录环境 | 前置菜单与联网检测繁琐 | 原生离线直启 **GTA IV + TLAD + TBoGT** |

---

## 2. Clean-Room 二进制基线与仓库系统架构

### 2.1 系统总体架构

```mermaid
flowchart TB
    subgraph Offline["离线 Clean-Room 构建与烘焙工具链 (Host Python / NDK r27c)"]
        EXE["用户自备 GTAIV.exe (v1.2.0.59, RVA 0x00001000..0x00A72EFA)"] -->|"gta4_lift.py (0 RECOMP_TODO, SSE->NEON, EFLAGS DCE)"| C256["256 指令加权分片 C + ThinLTO (-mcpu=cortex-x3)"]
        BYOG_ASSETS["6× american.gxt + whm_table.dat + MiSans / MiSans_Latin"] -->|"tools/font_baker/bake_misans.py"| PAK["rp6_fonts.pak (4096×4096 RGBA8 + metrics)"]
    end

    subgraph Runtime["libgta4recomp.so 原生 ARM64 运行时"]
        MEM["4 GiB LAA 扁平地址空间<br/>2.75 GiB O(1) 堆 + 768 MiB 流式专用池 (防 Taxi Bug)"]
        TLS["16 KiB TIB+TLS (0x8F0 B 静态模板 + 1088 槽 TlsAlloc) & SafeSEH"]
        OVR["runtime/native_overrides/<br/>zlib-ng NEON/CRC32 · Bionic CRT · atStringHash · Matrix34 · Bullet"]
        FIX["runtime/rage_fixes/<br/>60 FPS CTimer/QTE/加载30FPS守卫 · Console+ 视觉 · 原生 CFont"]
        D3D["RAGE D3D9 32<->64 桥<br/>SwapChain · MRT(0..3) · INTZ/FP16 · 无锁状态过滤 · 常量脏区间合并"]
        HLE["21 DLL / 329 导入 + 动态 HLE<br/>KERNEL32 · USER32 · CRYPT32 · WS2_32 · 离线三部曲解锁"]
        MEDIA["OpenAL Soft (DSOUND+EAX / WINMM) & FFmpeg (Bink 16-API 零拷贝 / WMV 电台)"]
        INP["SDL2 霍尔摇杆/L2 陀螺仪 + [FW: Retro/Xbox] 动态图标"]
    end

    C256 --> MEM
    PAK --> FIX
    D3D -->|"dxvk-native 3.2.0 (GPL Off · KGSL WC BO · Pre-warmed Cache)"| TURNIP["libadrenotools + Mesa Turnip v25.3.0-R11 (Adreno 740)"]
    MEDIA --> AAUDIO["Android AAudio 48kHz 低延迟输出"]

    subgraph Sched["Snapdragon 8 Gen 2 三丛集调度 & ADPF"]
        PRIME["Prime CPU 7 (3.19 GHz)<br/>GTA4_Main / RenderThread + 12ms ADPF + 10 帧自愈"]
        GOLD["Gold CPU 3-6 (2.80 GHz)<br/>dxvk-submit · 3×dxvk-shader · zlib-ng 流式 · phSimulator"]
        SILVER["Silver CPU 0-2 (2.02 GHz)<br/>GTA4_Rumble (ART隔离) · OpenAL · FFmpeg · netThreadPool"]
    end

    MEM -.-> PRIME
    INP -.-> SILVER
```

### 2.2 `GTAIV.exe`（v1.2.0.59）实证 PE 指纹与相对 `dw8-recomp` 的核心增量

通过只读递归下降 CFG 审计与 PE 解析（严格限定 `RVA 0x00001000..0x00A72EFA`），确定 `GTAIV.exe` 精确基线如下（文件大小精确为 **`28,225,536` 字节**，SHA-256：`409B3C973522765D5C7282555B8EA64F514528F11F695BFD0FCE1D7B175C29DC`）：

| 维度 | `dw8-recomp` (`Launch.exe`) | `gta4-recomp` (`GTAIV.exe` v1.2.0.59) | 架构影响 |
| :--- | :--- | :--- | :--- |
| **编译器 / 链接器** | MSVC 2010 (`Linker 10.0`) | **MSVC 2012 (`Linker 11.0`)** | 新增 SSSE3/SSE4.1/SSE4.2 CRT、`int 0x29` (`__fastfail`) 与大量 `lahf` 浮点分支 |
| **ImageBase / SizeOfImage** | `0x00400000` / `0x009AC000` | **`0x00D90000` / `0x01AEB000`**（26.92 MiB） | 客机映像跨越 `0x00D90000..0x0287B000` |
| **真实 CRT 入口点** | `RVA 0x001B257C` (`0x005B257C`) | **未修改 MSVC `__tmainCRTStartup`：`RVA 0x009F922B` (`VA 0x0178922B`)** | 提升起点与执行入口锁定 `0x0178922B`，严格隔离 `RVA >= 0x00A72F00` |
| **LAA / ASLR / NX** | `LAA=False`, `ASLR=True`, `NX=True` | **`Characteristics=0x0122` (`LAA=True`)**, `DllCharacteristics=0x8000`（**无 ASLR**） | 支持全 4 GiB 客户机地址空间，且固定基址使 `GVA()` 常量折叠无条件成立 |
| **真实 `.text` 规模** | `5.82 MiB` | **`0x00A71EFA`（`10.45 MiB` / `10,952,442 B`，`RVA 0x00001000..0x00A72EFA`）** | 约 **1.80× DW8**；CFG 可达 **`33,928`** 函数、**`2,288,812`** 条指令（265 种助记词） |
| **`.rdata` / `.data`** | `475 KiB` / `2.89 MiB` | **`.rdata 1.74 MiB (0x1BCB03)` / `.data 12.42 MiB (Raw=0xC6B52C)`** | `.data` 几乎全为已初始化数据，PE 加载需完整拷贝 `12.42 MiB` |
| **`.reloc` 重定位表** | `344,576 B` (`147,324` 项) | **`611,200 B` (`0x00095380`)**，3,044 块，`291,922` `HIGHLOW` + `1,502` `ABSOLUTE` | `.rdata`/`.data` 含 **`15,300`** 个 `.text` 代码指针种子，`.text` 内含 `32,757` 个重定位点 |
| **静态导入表** | 12 DLL / 201 函数 | **21 DLL / 329 函数**（`138` 复用 + `191` 新增；导入表 `RVA 0x00C2DD34`，IAT `RVA 0x00A73000`, `0x578 B`） | 全量 HLE 覆盖，零未解析导入 |
| **MSVC RTTI 与虚调用** | ~千余类 | `.data` 含 **`3,727`** `TypeDescriptor`；`.rdata` 含 **`3,247`** `COL` 与虚表（`3,200` 唯一类、`12,522` 虚方法）；其中 `rage::*` 占 **`2,482`** `TypeDescriptor`（`1,973` 唯一 `COL`） | 直接调用 `116,190` 次 vs **间接调用 `30,717` 次**，必须采用 Inline Cache 去虚化 |
| **静态 TLS (`.tls`)** | 基本未使用 | **`Start=0x0262C000, End=0x0262C8F0`（`0x8F0 = 2,288 B/线程`）**，`IndexVA=0x0213BA14`（286 处引用），`CallbacksVA=0x01805614`，`.text` 含 **`2,565` 次 `fs:[0x2C]` 访问** | 必须在 `CreateThread`/主线程中完整拷贝 `.tls` 模板与实现动态 `TlsAlloc` |
| **SafeSEH / `fs:[0]`** | `SEHandlerCount=128` | **`SEHandlerTable=0x019BD720`, `SEHandlerCount=3`**（`0x01794440` `__except_handler4`、`0x0179DC80` `__CxxFrameHandler3`、`0x017A3CB0`），`SecurityCookie=0x019E7FB4`，26 处 `fs:[0]` 操作 | 需支持 SEH 注册链维护与 `RaiseException` 异常展开桥接 |

### 2.3 Clean-Room 仓库目录拓扑

```text
gta4-recomp/
├── .gitignore                           # 严格 BYOG：排除 *.exe/*.dll/*.rpf/*.img/*.wtd/*.gxt/*.bik/*.ttf/*.zip/generated/build/jks/apk
├── README.md                            # BYOG 项目索引与快速导航
├── docs/
│   ├── IMPLEMENTATION_PLAN.md           # 本文档：主架构蓝图
│   └── drafts/                          # 四大子系统详细设计附录 (01..04)
├── tools/
│   ├── lift/                            # gta4_lift.py (x86-32 -> C 静态提升器) & 256 分片并行构建脚本
│   ├── font_baker/                      # bake_misans.py (离线超采样图集烘焙) & verify_misans_coverage.py
│   ├── audit/                           # cleanroom_repo_audit.py (Tier 0 洁净室零版权与禁用区扫描)
│   ├── asset_check/                     # verify_gta4_assets.py (SHA-256 + 6×GXT + 49 RPF + 260 IMG + 192 WTD)
│   ├── android/                         # apply_dxvk_android_patch.py, build_*_arm64.sh, run_arm64_qemu_test.sh, build_apk.sh
│   └── qa/                              # ui_ergonomics_audit.py, run_trilogy_regression.py, rp6_hw_bench.py
├── runtime/
│   ├── core/                            # 4 GiB 扁平地址空间, O(1) 堆+流式池, 16 KiB TIB/TLS+SafeSEH, PE 加载器, 分发器
│   ├── native_overrides/                # zlib-ng NEON 桥, Bionic CRT 覆盖, atStringHash, Matrix34/NEON, Bullet, 原生 CFont
│   ├── rage_fixes/                      # 60 FPS CTimer/QTE/加载30FPS守卫, Console+ 视觉预设, 16x AF, FXAA/SMAA
│   ├── d3d9_bridge/                     # RAGE D3D9 32<->64 桥, SwapChain/MRT/INTZ, 无锁状态过滤, 常量合并, rp6_glyphs
│   ├── win32/                           # 21 DLL (329 导入) 垫片: KERNEL32/USER32/CRYPT32(互通)/WS2_32/WINTRUST/离线三部曲
│   ├── audio/                           # DSOUND (4 序数+3D+EAX) & WINMM -> OpenAL Soft (AAudio); WMVCore -> FFmpeg
│   ├── video/                           # binkw32 (16-API 零拷贝 YUV420P) -> FFmpeg libavcodec
│   ├── input/                           # DINPUT8 / XInput -> SDL2 霍尔摇杆调校 + L2 IMU 陀螺仪
│   └── vcomp/                           # 骁龙 8 Gen 2 Prime/Gold/Silver 三丛集调度与 ADPF 桥接
├── host_pc/                             # Linux/WSL2 桌面宿主入口与 84 项双架构 smoke_test.c
├── tests/                               # lifter_diff, bench_zlib_ng, diff_rage_math, dxvk/openal/media selftest, save_roundtrip
└── android/                             # MiSans Kotlin 启动器 (IV/TLAD/TBoGT 直选), adreno_driver.cpp, jni_bridge.cpp, CMake
```

---

## 3. 静态重编译、原生 C++ 热路径覆盖与骁龙 8 Gen 2 极致性能架构

### 3.1 PE 静态 TLS（`0x8F0` B）、动态 `TlsAlloc` 与 SafeSEH 生命周期

与 `dw8-recomp` 不同，`GTAIV.exe` 最高频内存分配包装函数 `0x00D91210`（937 处调用）与释放函数 `0x00D91250`（990 处调用）直接通过 `fs:[0x2C] -> [0] -> [+8]` 读取当前线程的 `rage::sysMemAllocator*`，且 `CreateThread` 封装点 `0x00D93E35` 将其继承至子线程。若缺失静态 TLS 拷贝，任意线程首条指令即崩。

- **统一 `16 KiB (0x4000 B)` Per-Thread TIB+TLS 槽位**（映射区间 `0x00010000..0x00400000`，支持 252 个并发线程并在 `ExitThread` O(1) 复用）：
  - `+0x0000`：`SEH ExceptionList`（初始 `0xFFFFFFFF`）；`+0x0018`：TEB 自指针；`+0x002C`：指向 `+0x0100`（`tls_array[0..7]`，其中 `tls_array[0] = TIB_VA + 0x1000`）。
  - `+0x0E10..+0x0F0F`：`TlsSlots[0..63]`；`+0x0F94`：指向 `+0x2000` 扩展槽 `64..1087`（1088-bit 原子位图 + 每槽位代际号 `g_tls_slot_gen[1088]` 惰性清零，免除跨线程加锁风暴）。
  - `+0x1000..+0x1FFF`：从 PE 加载期只读快照 `g_tls_template[0x8F0]`（`0x0262C000..0x0262C8F0`）完整拷贝 **`0x8F0`（2,288 字节）** 静态 TLS 初值，并写入 `*IndexVA (0x0213BA14) = 0`；按规范遍历 `AddressOfCallBacks (0x01805614)`（NULL 结尾数组）。
- **SafeSEH / `fs:[0]` 展开桥**：忠实翻译 26 处 `fs:[0]` 栈链操作；当客机触发 `RaiseException`（如 `0x0179BFA6` `_CxxThrowException`）时，在模拟栈构造 `EXCEPTION_RECORD` + 32 位 `CONTEXT`，校验 Handler 属于 SafeSEH 表 `{0x01794440, 0x0179DC80, 0x017A3CB0}` 或合法已提升地址后通过 `dispatch(&cpu, handler_va)` 执行析构与 `catch` 恢复。

### 3.2 `gta4_lift.py` 静态提升器与 256 分片 AOT 编译管线

将 `dw8-recomp` 的提升核心运行于 `GTAIV.exe`（`2,288,812` 条指令 / `265` 种助记词）实测已支持 `253/265`（99.997% 实例）。在 `gta4_lift.py` 中补齐以下 **10 种新增指令（共 62 处静态位点）** 结合 `.reloc` 跳转表边界过滤剔除内联数据假阳性后，直接实现 **`0 RECOMP_TODO`**：

| 新增指令 | ISA | 频次 | 代表 VA | ARM64 / C 语义映射 |
| :--- | :--- | :---: | :--- | :--- |
| `palignr` | SSSE3 | 18 | `0x0178974C` (CRT `memcpy`) | 256-bit 拼接右移 `imm8` 字节（映射 ARM64 `vextq_u8`） |
| `movhlps` | SSE | 16 | `0x01597DEC` (RAGE 矢量) | `d->u64[0] = s.u64[1];`（高 64 位不变） |
| `pcmpistri` | SSE4.2 | 8 | `0x0178A46B` (CRT 字符串) | 完整聚合字符串比较辅助 `sse_pcmpistri` 更新 `ECX` 与标志位（并被 CRT 覆盖跳过） |
| `cvttpd2dq` | SSE2 | 6 | `0x0179C8A6` | 2×`double` 向零截断转 `int32[0..1]`，高 64 位清零 |
| `pmulld` | SSE4.1 | 4 | `0x00E65EC8` | 4×32 位有符号乘法低 32 位（ARM64 `MUL Vd.4S, Vn.4S, Vm.4S`） |
| `int 0x29` | x86 | 4 | `0x0178E2BC` (`__fastfail`) | 生成 `gta4_fastfail(c, c->ecx)` 诊断中止 |
| `addsubps` | SSE3 | 3 | `0x0179CEF5` | `{d0-s0, d1+s1, d2-s2, d3+s3}` 128-bit NEON 向量运算 |
| `pinsrb` | SSE4.1 | 1 | `0x0178CA62` | `d->u8[imm8 & 15] = (uint8_t)src;` |
| `rcpss` | SSE | 1 | `0x0178ED57` | `d->f32[0] = 1.0f / s.f32[0];` |
| `roundps` | SSE4.1 | 1 | `0x0179CEB4` | 映射 ARM64 `FRINTN/M/P/Z Vd.4S` 向量舍入 |

**四大性能提升 Pass 与 AOT 编译预算**：
1. **x87 Fast-Path / Strict 双模式**：默认热区将 `c->st[0..7]` 保持为 ARM64 硬件 `double`（`D0..D31`），并对 `fnstcw -> or 0xC00 -> fldcw -> fistp -> fldcw` 截断惯用法执行窥孔融合直发 `FCVTZS Wd, Dn`；仅在含 `fnsave`/`frstor`/`fxam`/`fprem1` 的少数 CRT 函数保留严格 80-bit/控制字模式。
2. **SSE -> ARM64 NEON 寄存器常驻**：针对 `201,855` `movss` / `68,542` `mulss` / `41,825` `addss` / `31,767` `movaps` 等标量/向量热点，采用 `CPU * __restrict c` 与局部 `XMM` 标量提升，使 Clang 18 将 `xmm[0..7]` 常驻 `V0..V31` 硬件寄存器；`__builtin_shufflevector` 降级为单周期 `INS`/`UZP`/`TRN`/`EXT`。
3. **EFLAGS 死代码消除 + `comiss/lahf` 融合**：在两遍跨函数不动点求解基础上，针对 MSVC 2012 的 **`2,779` 条 `lahf`** 执行 `comiss/ucomiss + lahf + test ah, 0x44/0x41/0x05` 惯用法折叠，直接生成原生浮点比较分支，消除 **`> 52%`** 的冗余标志与 `parity8` 计算。
4. **`GVA()` 常量折叠 + RTTI/Inline Cache 去虚化**：无 ASLR 下 `#define GVA(abs) ((uint32_t)(abs))` 将 `291,922` 处重定位立即数编译期折叠；对 `30,717` 处间接调用结合单态直调与每线程 **`4096-slot`（`64 KiB`）无锁 Inline Cache**（命中率 `> 92%`，退化为 `LDR + CMP + B.NE + BLR` 4 条指令）。
5. **指令加权 256 分片 & NDK r27c ThinLTO**：按每分片 `9,500–10,000` 指令均衡装箱进 `gta4_chunk_000..255.c`（总计 ~250 万条指令 / ~4.2M 行 C），使用 NDK r27c（Clang `18.0.3`）以 `-O3 -std=c11 -mcpu=cortex-x3 -fomit-frame-pointer -flto=thin` 编译（16 核 WSL2 约 `35–55 s` 编译 + `20–30 s` ThinLTO 链接，峰值 `< 3.5 GB` RAM），产出剥离后 `libgta4recomp.so` 约 **`75–95 MiB`**。

### 3.3 原生 C++ 热路径覆盖（`runtime/native_overrides/`）

通过编译期直连 + 运行期分发表双保险，将关键热点替换为 ARM64 NEON / 硬件指令实现：

| 目标模块 | 实测 VA / 调用规模 | 原生 ARM64 替代实现 | 收益 |
| :--- | :--- | :--- | :--- |
| **MSVC12 CRT 族** | `memcpy/memmove (0x01789670)` 354+、`memset (0x01789CC0)` 573+、`strlen (0x01789F90)`、`strcmp (0x0178DF10)`、`qsort` | Bionic NEON/`dc zva` 块操作、NEON 字符串函数（免去 `pcmpistri` 模拟）、原生内省排序外框 | **3–6×** 内存与字符串吞吐 |
| **RAGE `zlib 1.2.3`** | `inflateInit_ (0x010086C0)`、`inflateInit2_ (0x010086E0)`、`inflateEnd (0x010088A0)`、`inflate (0x010089B0)` | **`zlib-ng`**（`-DWITH_NEON=ON -DWITH_ARMV8_CRC32=ON`），零拷贝映射 `0x38 B` `z_stream` 直接在 4 GiB 客户机内存内解压 `.rpf`/`.img`/`.wtd` | **3–5×** 流式解压速度，根除驾驶城区加载微卡顿 |
| **`rage::atStringHash`** | `0x00D9BA60`（**1,608 个静态调用点**） | 原生 `gta4_atStringHash_override`（100% 比特等价引号剥离、`\`→`/`、小写与 Jenkins OAT） | **5–8×** 哈希吞吐 |
| **`rage::Matrix34/44` 与蒙皮/剔除** | `Matrix34::Set (0x00DC2AF0)` 304 处、`Transform (0x00DC2A83)` 域、蒙皮与 6 面视锥测试 | ARM64 NEON `vfmaq_f32` / `vld1q_f32` 批量重写 | **2.5–4×** 渲染准备与骨骼更新加速 |
| **Euphoria / Bullet 窄相位** | `rage::phSimulator` / `phArticulatedCollider` / `fragInstNMGta` 内层积分 | NEON `vrsqrteq_f32` + 2 步牛顿迭代与向量 AABB 重叠检测 | 显著压低多车连撞/爆炸帧 CPU 尖峰 |

### 3.4 4 GiB LAA 扁平内存与 `768 MiB` 防 Taxi Bug 流式专用池

原版 PC 32 位堆与流式材质/模型交替分配导致 `2 GiB` 地址空间碎裂，引发经典的 **Taxi Bug（满街出租车）** 与材质消失。`gta4-recomp` 在 ARM64 宿主预留完整 `4 GiB` 扁平窗口并实施双层物理隔离：
- **`0x00010000..0x00400000`**：`16 KiB` 步长 TIB + 静态/动态 TLS 区（252 线程）。
- **`0x00D90000..0x0287B000`**：`GTAIV.exe` PE 映像（`26.92 MiB`）。
- **`0x02900000..0x0F000000`**：线程栈池（`~183 MiB`）、合成 IAT/COM 跳板与 COM 客机对象分配区。
- **`0x10000000..0xC0000000`（`2.75 GiB`）**：**O(1) 双向边界标签合并通用堆**——28 个对数空闲箱 + Per-Thread Small-Block Magazine Cache（`<= 256 B` 上限 64 块/线程，锁争用降低 **85%+**）+ `>= 256 KiB` 释放立即 `madvise(MADV_DONTNEED)` 归还物理页。
- **`0xC0000000..0xF0000000`（`768 MiB`）**：**RAGE 流式大块专用隔离池**——拦截 `VirtualAlloc (0x00DA157D)` / `VirtualFree (0x00DA1611)` 及 `>= 64 KiB` 流式池申请，将引擎流式预算从原版 `200 MiB` 提升至 **`512–768 MiB`**。小对象碎片永不侵入流式高地址段，彻底消灭 Taxi Bug。

### 3.5 骁龙 8 Gen 2 三丛集调度与 ADPF 闭环

将 GTA IV 约 **37–38 个**运行期线程精准映射至骁龙 8 Gen 2 拓扑（通过 `cpuinfo_max_freq` 动态发现）：
- **Prime 丛集 `CPU 7`（`3.19 GHz`, `0x80`）**：绑定 `GTA4_Main` 与 `RenderThread`（单线程渲染合一，多线程时 `Engine Thread` 协同 `CPU 6`），`PRIO_PROCESS = -4`，接入 **Android ADPF `PerformanceHintSession`（目标预算 `12.00 ms` @ 60Hz / `28.00 ms` @ 30Hz）**；每 **10 帧（~167 ms）** 自愈校验 `sched_setaffinity`，`CPU 7` 遇 `core_ctl` 暂挂时临时回退 `CPU 3-7` 并在 10 帧内回迁，**严禁落入 Silver 小核**。
- **Gold 丛集 `CPU 3-6`（`2.80 GHz`, `0x78`）**：`dxvk-submit`、3× `dxvk-shader`（`dxvk.numCompilerThreads = 3`）、`rage::pgStreamer` + `zlib-ng` 解压、`PathServerThread` / `phSimulator`。
- **Silver 丛集 `CPU 0-2`（`2.02 GHz`, `0x07`）**：`GTA4_Rumble`（**独立常驻并仅启动时单次附着 ART**，通过无锁环形队列接收震动，根除主线程附着 ART 被重置亲和力回小核的陷阱）、OpenAL `AAudio` 混音、FFmpeg Bink/WMV 解码、`netThreadPool 1/2` 与 Logcat。

---

## 4. RAGE D3D9→DXVK 渲染管线、21 DLL Clean-Room HLE 与原生 PC 修复

### 4.1 RAGE D3D9 32<->64 桥接与 Adreno 740 Turnip 优化 (`runtime/d3d9_bridge/`)

针对 GTA IV 的延迟渲染管线补齐全部相对 `dw8-recomp` 的图形增量：
1. **`IDirect3DSwapChain9::Present` 主路径**：实证 GTA IV 主渲染线程通过 `GetSwapChain(0)->Present(...)` 提交帧（`sc_vtable[3]`）。新增 10 槽 `g_vtbl_swapchain` 并在 `sc_Present` 完整执行帧门控释放、`rage_fixes` 限帧/输入采样、`ANativeWindow` 代际保护与 ADPF 耗时上报。
2. **延迟 G-Buffer MRT 与浮点/压缩格式**：完整支持 `SetRenderTarget(0..3)` 状态缓存与解绑语义；`CheckDeviceFormat` 放行 `A16B16G16R16F (113)`、`G16R16F (112)`、`R32F (114)`、`R16F (111)`、`A2R10G10B10 (35)`；在 `calc_surface_lock_layout` 显式补齐 **`ATI2`（BC5，4×4 块 `16 bytes/block`）** 防止法线贴图锁区越界。
3. **硬件深度纹理采样与 VTF**：优先开启 **`INTZ` + `NULL`** 并支持 `DF24`，屏蔽 `RAWZ` 软件解包路径；完整支持 SM 3.0 顶点纹理拾取（`D3DDMAPSAMPLER` / `D3DVERTEXTEXTURESAMPLER0..3` -> 槽位 `16..20`，供 `water.fx` 与 GPU 粒子使用）。
4. **动态 VB/IB 环形 Suballocator**：为 `D3DUSAGE_DYNAMIC` 预留每设备 **`16 MiB` 双缓冲环形 Staging Arena**，主渲染线程无锁 Bump 分配并在 `Draw*` 前合并脏段一次性同步至 DXVK，消除数百次细粒度锁同步与流水线停顿。
5. **CPU 状态与常量开销消除**：
   - **Thread-Owned 无锁 L1 状态过滤**：主渲染线程读写状态缓存 `g_sc` 完全免除 `pthread_mutex`；后台流式释放通过 `g_sc_scrub_ring[256]` 延迟擦除，降低状态过滤耗时 **`75%+`**。
   - **Shader 常量脏区间合并**：维护 `vs_f[256][4]` / `ps_f[224][4]` 镜像与 `uint64_t[4]` 脏位图，利用 NEON `vceqq_u32` 比对过滤重复写入，在 `Draw*` 前用 `__builtin_ctzll` 将连续脏寄存器合并为单次跨界调用（StateBlock 录制期自动刷新切换直通）。
6. **Adreno 740 / `libadrenotools` + Turnip 配置**：
   - 内置 **Mesa Turnip `v25.3.0-R11`**（`SHA-256: 0452bdd5...`）并支持热切换 `v26.0.0-R8` 及外部 `.adrenotools.zip`。
   - **关键稳定性补丁**：强制 **`dxvk.enableGraphicsPipelineLibrary = False`** 根除延迟着色多变体切换引发的 4×4 黑块闪烁；继承 Android **KGSL Write-Combined BO 补丁**（禁用 `HOST_CACHED` 防脏缓存回写花屏）、`ANativeWindow` 代际超时保护与 Present `color.a = 1.0f`。
   - **UMA 预算与预热缓存**：内建 `dxvk.maxMemoryBudget = 3072`、`d3d9.maxAvailableMemory = 2048`、`dxvk.numCompilerThreads = 3`、`d3d9.maxFrameLatency = 1`、`d3d9.numBackBuffers = 3`，以及 `-nomemrestrict -norestrictions -availablevidmem 2048` 等价注入；随包/验证分发按 `<TurnipVer>_<Res>` 隔离的预热 `DXVK_STATE_CACHE`（`.dxvk-cache`）实现首局 `99%+` 命中率。

### 4.2 全部 21 个静态导入 DLL（329 函数）与动态模块 Clean-Room HLE

| 子系统与模块 | 导入规模 | Clean-Room HLE 架构与核心实现 |
| :--- | :---: | :--- |
| **`DSOUND.dll` & `WINMM.dll`** | 4 序数 (`#2,#3,#9,#11`) + 9 函数 (`3 复用+6 新增`) | 统一桥接至 **OpenAL Soft（ARM64 NEON + Android `AAudio` 48 kHz / 256 帧 ≈ `5.3 ms`）**。维护 256 并发 `SECONDARY` 缓冲、环形通知事件 `IDirectSoundNotify`（Silver 核回调 0 忙等）、`IDirectSound3DBuffer8` 坐标系转换及 `IKsPropertySet` EAX 2.0–4.0 室内混响（`AL_EFFECT_EAXREVERB` `<0.4% CPU`）。 |
| **`binkw32.dll` & `WMVCore.DLL`** | **16 个 `__stdcall`** + 2 函数 | 基于 **FFmpeg `libavcodec`**（追加 `--enable-demuxer=bink --enable-decoder=bink,binkaudio_dct,binkaudio_rdft,mp3,aac`）。`binkw32` 实现全部 16 接口并支持 **`BINKFRAMEBUFFERS` 零拷贝平面写入**（直写 `Y/cR/cB/A` 至 Guest 纹理内存，供游戏内电视与开场 Logo 使用）；`WMVCore` 解码 Independence FM 自主电台流。 |
| **`KERNEL32.dll`** | 167 (`109 复用 + 58 新增`) | `OVERLAPPED` 异步 RPF/IMG 读取 + `posix_fadvise(POSIX_FADV_WILLNEED)`；`SLIST` 64-bit 原子 CAS 免 ABA；`CreateFileMappingA`/`MapViewOfFile`/`VirtualAlloc`/`GlobalMemoryStatusEx`（报告 `4 GiB` LAA）；`SetThreadAffinityMask` 路由三丛集调度器。 |
| **`USER32` / `GDI32` / `DINPUT8` / `xinput9_1_0`** | 53 (`16+37`) + 5 (`1+4`) + 1 + 动态 | 无边框主窗口、US-ANSI 键盘表、`ShowCursor` 隐藏、Display/DeviceCaps 报告 `1920×1080@60Hz`；`DirectInput8` + `XInput` 统一路由至 SDL2 霍尔手柄与 Silver 核震动通道。 |
| **`CRYPT32.dll` & `WINTRUST.dll`** | 6 + 4 | **PC ↔ RP6 双向便携存档核心**：`CryptProtectData`/`CryptUnprotectData` 使用确定性本地 AES-128-CBC/HMAC-SHA256 封装（魔数 `"GTA4RP6C"`）并兼容原版 PC 明文/通用存档回退；`WINTRUST` 与证书链验证在离线环境返回成功。 |
| **`WS2_32.dll` & 轻量系统 DLL** | 27 + 23 (`ADVAPI32`/`SHLWAPI`/`SHELL32`/`VERSION`/`PSAPI`/`POWRPROF`/`RPCRT4`/`ole32`/`OLEAUT32`) | `WS2_32` 实现本地 1..1024 套接字池并对外部域名立即返回 `WSAHOST_NOT_FOUND` 消除 DNS 挂起；`SHELL32` 将存档路径重定向至 Android 私有目录；`VERSION` 返回 `1.2.0.59`；`WbemLocator` 汇报 `"Adreno 740"`。 |
| **动态 GPU 探测 & 离线三部曲解锁** | 动态加载 | `nvapi`/`atiadlxx`/`dxgi`/`ddraw` 统一汇报 `2048 MiB` 显存；Clean-Room `steam_api`（`STEAMAPPS_INTERFACE_VERSION008`）与离线 `RGSC` 档案层对 **GTA IV、TLAD、TBoGT** 全部返回已授权解锁，支持本地统计与成就持久化。 |

### 4.3 原生 C++ PC Bug 修复与 Console+ 视觉增强 (`runtime/rage_fixes/`)

完全废除外部 `.asi` 加载，通过原生 C++ 补丁表与 VFS 洁净重构着色器覆盖实现（参数基准对齐开源 `FusionFix` 机制）：

1. **60 FPS `CTimer` 物理与脚本全解耦**：
   - **摩托车抓地力与转向阻尼**：乘以 `sqrt(30.0f * fTimeStep)` 归一化因子，根除 60 FPS 下摩托（尤以 TLAD 为甚）推头与难压弯缺陷；
   - **过场镜头 FOV、手机/网页光标、后坐力与死亡物理**：按 `30.0f * fTimeStep` 归一化过场镜头插值（`CutsceneFpsLimit=60` / `ScriptCutsceneFovLimit=30`）、Tw@ 鼠标/手机滑动、武器连射后坐力/开镜平滑及 TBoGT 改良受击死亡动画物理（`PedDeathAnimFixFromTBOGT=1`）；
   - **终局直升机 QTE 修复**：将 *Out of Commission* / *A Revenger's Tragedy* 登机连按判定衰减速率锚定至 30Hz 时间基，确保 60 FPS 正常连按即可登机；
   - **加载界面自动 `30 FPS` 守卫**：监测 `CLoadingScreens::IsActive()`，读条黑屏期自动切为 `LoadingFpsLimit = 30`（`FrameLimitType = 2` 低功耗 `clock_nanosleep`），消除高帧率异步加载死锁，加载完成瞬时恢复 60 FPS。
2. **Console+ 视觉还原与 Adreno 740 @ 1080p60 调优**：
   - **`FixAutoExposure = 1`**：在 `rage_postfx` 恢复 Xbox 360 平滑曝光适应曲线，消除室内外切换过曝/死黑；
   - **级联柔和阴影**：开启 `OverrideCascadeRanges = 1` + `ShadowBlendRange = 0.3`，默认 **`ForceShadowFilter = 1`（4-tap 旋转 PCF，`ShadowSoftness=1.5, ShadowBias=5.0`；可选 16-tap `3.0/8.0`）**，同时**明确关闭 5 项高耗能低收益阴影杀手**（`ExtraDynamicShadows = 0`, `DynamicShadowForTrees = 0`, `HighResolutionShadows = 0`, `HighResolutionNightShadows = 0`, `VehicleNightShadows = 0`），保底 1080p60；
   - **雨滴/植被/光晕与过滤抗锯齿**：修复 `gta_rmptfx_raindrops` 屏幕黑点（`FixRainDrops = 1`）、启用主机版茂密树叶 **`TreeAlphaConsole = 4.0`**（替换 PC 版 `0.625` 秃枝）、修复光晕反射与轻量 16 采样 `SunShafts`、在 `d3d9_shim` 全局注入零折损 **16x 各向异性过滤**，并提供耗时 `< 0.7 ms` 的单 Pass **FXAA 3.11 / 轻量 SMAA 1x** 开关。

---

## 5. 5.5 英寸 1080p UI/HUD 人体工学、`MiSans` 排版管线与 RP6 掌机 UX

### 5.1 5.5 英寸 401 PPI 物理视觉模型与 `hud.dat` 精确重排

在 Retroid Pocket 6 的 5.5 英寸 16:9 AMOLED 面板（`121.76 mm × 68.49 mm`，`400.53 PPI`，`1 px = 0.06342 mm`，`30 cm` 视距角分辨率 `0.727 arcmin/px`）上，依据 ISO 9241-303 掌机标准：**一级关键文本（剧情字幕、教学提示、手机正文）必须 `>= 30–34 px`（`1.90–2.20 mm`），二级 HUD 文本必须 `>= 24–26 px`（`1.52–1.65 mm`）**。

通过 VFS 非破坏性拦截 `common/data/hud.dat`、`frontend_360.dat` 与 `RadioLogo.dat`，支持运行时三档缩放 **`1.0x [Original] / 1.25x [RP6 Default] / 1.40x [Large]`**（`Large` 模式在 `RP6 Default` 上再乘 `1.12x` 并钳制于 `[0.045..0.955]` 安全区）。以下为 `RP6 Default` 核心元素精确对比（保留原版 `HUD_SUBITILES` 拼写）：

| 元素标识符 | 原版 `[HD]` Pos | 原版 `[HD]` Size | 原版 1080p 字/图高 | `RP6 Default` Pos | `RP6 Default` Size | 缩放 | 1080p 实得像素 / 物理高度 |
| :--- | :--- | :--- | :--- | :--- | :--- | :---: | :--- |
| `HUD_SUBITILES` | `0.500, 0.952` | `0.355, 0.535` | ~23 px (1.46 mm) | `0.500, 0.938` | `0.480, 0.722` | **1.35x** | **31–33 px** (1.97–2.09 mm) |
| `HUD_HELP_MESSAGE` | `0.072, 0.055` | `0.270, 0.420` | ~18 px (1.14 mm) | `0.058, 0.052` | `0.415, 0.650` | **1.55x** | **30–32 px** (1.90–2.03 mm) |
| `HUD_HELP_MESSAGE_ICON` | `0.005, 0.008` | `0.046, 0.060` | ~38 px | `0.006, 0.008` | `0.058, 0.075` | **1.25x** | **48 px** (3.04 mm) |
| `HUD_RADAR` | `0.064, 0.745` | `0.161, 0.211` | ~228 px 高 | `0.056, 0.728` | `0.185, 0.243` | **1.15x** | **262 px** (16.6 mm 直径) |
| `HUD_RADAR_BLIP_SIZE` | `0.000, 0.000` | `0.060, 0.041` | ~26 px | `0.000, 0.000` | `0.075, 0.052` | **1.25x** | **33 px** (2.09 mm) |
| `HUD_MAP_BLIP_SIZE` | `0.000, 0.000` | `0.016, 0.009` | ~10 px | `0.000, 0.000` | `0.024, 0.014` | **1.50x** | **15–18 px** (暂停地图) |
| `HUD_WANTED_FRONT/BACK` | `0.929, 0.032` | `0.294, 0.466` | ~21 px | `0.942, 0.035` | `0.368, 0.583` | **1.25x** | **26 px** (1.65 mm) |
| `HUD_CASH` / `HUD_AMMO` | `0.929, 0.055/030` | `0.294, 0.466` | ~20 px | `0.942, 0.066/035` | `0.368, 0.583` | **1.25x** | **25 px** (1.59 mm) |
| `HUD_AREA/STREET/VEHICLE` | `0.929, 0.872/912/832` | `0.418, 0.595` | ~25 px | `0.942, 0.862/908/816` | `0.460, 0.655` | **1.10x** | **28 px** (1.78 mm) |
| `HUD_PHONE_MESSAGE_NUMBER` | `0.101, 0.721` | `0.211, 0.264` | ~12 px | `0.093, 0.696` | `0.422, 0.528` | **2.00x** | **24 px** (1.52 mm) |
| `HUD_MISSION_CLOCK` | `0.929, 0.030` | `0.294, 0.466` | ~20 px | `0.942, 0.035` | `0.382, 0.606` | **1.30x** | **26 px** (1.65 mm) |
| `HUD_MISSION_COUNTER_1..4` | `0.932, 0.220` | `0.328, 0.550` | ~23 px | `0.942, 0.220` | `0.394, 0.660` | **1.20x** | **28 px** (1.78 mm) |
| `HUD_WEAPON_CROSSHAIR/DOT` | `0.500, 0.500` | `0.020 / 0.002` | ~29 / ~2 px | `0.500, 0.500` | `0.026 / 0.0035` | **1.30x/1.75x** | **38 px / 4 px** |
| `HLP_help_text_size` / `CNT` | `0.903 / 0.277` | `0.246, 0.350` | ~15 px | `0.925 / 0.255` | `0.344, 0.490` | **1.40x** | **24 px** (1.52 mm) |

**三大 5.5 英寸小屏痛点专项治理**：
1. **手机放大视口 & `whm` 网页辅助**：手机激活时投影矩阵自动放大 **`1.40x`**（Large `1.55x`）并内移 `Δ(-0.045, -0.055)`（字高升至 `24–28 px`），自动避让字幕防重叠；Tw@ 网吧与 LCPD 警用电脑支持 **D-Pad 曼哈顿最近邻热区光标吸附（Virtual Cursor Snap）** 与 **`R3` / `L1+X` `1.0x↔1.45x` 局部放大镜**。
2. **高对比度字幕/提示 Pill 底衬 & CJK 安全断行**：`CFont::RenderBuffered` 为字幕与 `HUD_HELP_MESSAGE` 自动绘制圆角深色半透明底衬（`rgba(10,12,16,0.68)`，`14×8 px` 内边距，`10 px` 圆角）+ `2 px` 深黑描边投影（WCAG AAA 对比度 **`>= 7:1`**）；CJK 断行器严格执行中文避头尾禁则并钳制安全跨度（字幕 `84%` `x∈[0.08,0.92]`，提示 `x∈[0.058,0.48]`）。
3. **大地图图例 & `L1 + 右摇杆` 23 台彩色电台轮盘**：复用 `radio_hud_colored*.wtd` 全部 23 个彩色台标，中央以 `MiSans` 实时显示电台与正在播放的曲目名，拨动切台触发 `8 ms` 线性马达刻度震动。

### 5.2 `MiSans` + `MiSans_Latin` 无损排版管线（彻底替代 `GTA4.CHS.asi`）

- **Pentile AMOLED 字重配对**：正文/字幕/手机/网页采用 **`MiSans-Medium` + `MiSansLatin-Medium`**（比 Regular 加粗 ~12%，消除 Pentile 子像素彩色毛边）；标题/HUD 数值/街名/按键徽章采用 **`MiSans-Demibold` + `MiSansLatin-Bold`**。
- **离线烘焙器 (`tools/font_baker/bake_misans.py`)**：全量扫描三部曲 **6 份 `american.gxt` + `whm_table.dat`（5,388 条）+ `char_table.dat`（3,517 码点）+ `custom_translations.json`**（合计 **`3,639`** 去重字符），执行 CP1252 遗留码位规范化（`0x85/0x92/0x93/0x94/0x96/0x97/0x99`），以 `4x` Lanczos 超采样生成两张 `4096×4096`（`64×64` 槽位，`60×60 px` 有效区 + `2 px` 防串色边距）图集与 `rp6_font_metrics.bin`（自动同步 `[PROP]` 比例字宽），打包为 `rp6_fonts.pak`。
- **运行时无损上传与原生 `CFont` UTF-16LE 接管 (`runtime/native_overrides/rage_font.cpp`)**：拦截字体纹理分配强制走无损 **`D3DFMT_A8R8G8B8`（`0x15`）**（或可选 `BC7`）彻底绕开 `fonts.wtd` 的 `DXT5` 块压缩模糊；使用 `128 KiB` `g_utf16_to_slot[65536]` O(1) 查表，无损保留 `~r~/~g~/~b~/~n~/~1~/~BLIP_*~/~PAD_*~` 控制令牌，**100% 替代 `GTA4.CHS.asi`**。

### 5.3 RP6 按键识别、操控物理、口袋生命周期与 Kotlin 启动器

1. **固件识别与动态图标**：读取 `persist.sys.gamepad.type` 区分 `[FW: Retro]`（`0`）与 `[FW: Xbox]`，严格执行 **`swap = userSwap xor hwRetroSwap`** 杜绝双重反转；运行时动态替换 `buttons_360.wtd` 按键及 `controller.dds`（`MiSansLatin-Bold` 超采样渲染 + `rp6_glyphs` SDF 兜底），支持 `Auto [Follow FW] / Retro / Xbox` 热切换。
2. **Hall 摇杆调校、L2 IMU 陀螺仪 & Silver 核震动**：**8% 径向死区 + 95% 外饱和**、圆转方斜向满速冲刺映射、驾驶 S 型曲线 vs 步行线性瞄准曲线、按住 `L2 > 0.25` 触发 `200 Hz` IMU 陀螺仪精细微调；枪械/碰撞/旋翼/来电多场景双马达整形经无锁队列交由 Silver `CPU 0-2` 的 `GTA4_Rumble` 线程调用 `VibratorManager`。
3. **口袋生命周期 & 挂起原子存档**：`onPause`/`SCREEN_OFF` 瞬时执行 `releaseHeldControls()`、OpenAL 静音暂停并冻结 `CTimer`，`onResume` 复用 `VkDevice`/`VkPipeline` 仅重建 `VkSwapchainKHR`（耗时 **`< 20.0 ms`**）；电量 **`<= 5%`**、后台超时 `30s` 或 `TRIM_MEMORY_RUNNING_CRITICAL` 触发 Suspend Guard 紧急存档，严格执行 **`.tmp -> fflush + fsync -> .bak -> rename`** 四步原子提交；左右边缘设 `32 dp × 190 dp` 返回手势排除区，支持可选轻触雷达/来电/电台横幅快捷交互。
4. **MiSans 原生 Kotlin 启动器**：深色 AMOLED 界面（`#0B0E14` / `#141923`），内置 **GTA IV / TLAD / TBoGT 三部曲直选卡片**（`--episode=iv|tlad|tbogt`）、单行预设（`1080p60 RP6 Enhanced [Default]` / `900p60 Endurance` / `Custom`）、Turnip `.adrenotools.zip` 管理器、可切换不遮挡顶部 Micro-HUD（`SELECT + L1`）、BYOG 存储体检及一键 **PC ↔ RP6 存档导入导出**。

---

## 6. Phase 0 → Phase 5 工程路线图与 5-Tier 发布验收体系

### 6.1 分阶段交付路线图与硬退出门禁

| 阶段 | 核心工程交付物 | 硬退出门禁（Exit Gate） |
| :--- | :--- | :--- |
| **Phase 0：洁净室基座与离线烘焙器** | `.gitignore`、`cleanroom_repo_audit.py`、`verify_gta4_assets.py`、`bake_misans.py`、`verify_misans_coverage.py`、FFmpeg(Bink+WMV)/OpenAL/`zlib-ng`/DXVK Android 交叉编译脚本 | Tier 0 全部通过：0 版权/DRM 违规、官方 `GTAIV.exe` SHA-256 与 6×GXT/49 RPF/260 IMG/192 WTD 校验通过、`3,639` 字符 100% 零缺字覆盖 |
| **Phase 1：静态提升器、`0x8F0` TLS 与 SafeSEH** | `gta4_lift.py`（补齐 10 指令 + `comiss/lahf` DCE + 256 分片 ThinLTO）、4 GiB 地址空间、`16 KiB` TIB+`0x8F0` TLS、`TlsAlloc`、`fs:[0]` SafeSEH 展开、`host_pc/smoke_test.c`（84 项） | Tier 1 全部通过：`0 RECOMP_TODO`、10,000+ DCE 模糊测试 0 差异、x87/SSE→NEON 差分通过、`84/84` `smoke_test` 在 x86_64 与 `qemu-aarch64` 双端通过且 0 Bionic 污染 |
| **Phase 2：原生 C++ 覆盖与三丛集调度** | `runtime/native_overrides/`（`zlib-ng`、`atStringHash`、CRT、NEON 矩阵/蒙皮/剔除/Bullet）、`768 MiB` 流式池、`runtime/vcomp/` 三丛集+ADPF 调度 | `zlib-ng` bit-exact 且加速 **`>= 3.0x`**；RAGE NEON 数学 **`max_ulp <= 4`** / 剔除一致率 `>= 99.99%`；流式压力测试 0 水位漂移 |
| **Phase 3：RAGE D3D9→DXVK、21 DLL HLE 与 `rage_fixes`** | `SwapChain`/MRT/FP16/`INTZ`/VTF/无锁状态与常量合并、Turnip GPL=Off + KGSL WC BO + `DXVK_STATE_CACHE`、OpenAL Soft + FFmpeg Bink 16-API/WMV、`CRYPT32` 互通、全套 `runtime/rage_fixes/` | `gta4_dxvk_selftest` MRT/FP16/`INTZ` 通过且 **`0` 黑块**；OpenAL `0` XRun `<25 ms`；Bink 16-API `PSNR >= 48 dB`；`CRYPT32` 双向存档与 `SIGKILL` 断电注入 0 损坏 |
| **Phase 4：5.5" 小屏 UX、MiSans `CFont` 与 Kotlin 启动器** | VFS `hud.dat` `1.0x/1.25x/1.40x`、手机 `1.40x` 视口、`whm` Cursor Snap、字幕 Pill+CJK 断行、`L1+RS` 电台轮盘、原生 `CFont` UTF-16LE、`[FW: Retro/Xbox]` 图标、Hall/IMU/Rumble、`<20ms` 休眠、Kotlin 启动器 | Tier 3 全部通过：字幕 **`>= 30 px`**、次级 **`>= 24 px`**、Pill 对比度 **`>= 7:1`**、0 裁切/0 重叠（`IoU == 0`）、Retro/Xbox `SSIM >= 0.98` |
| **Phase 5：三部曲全栈回归与 RP6 真机发布验收** | 预热 `GTAIV.dxvk-cache` 采集、三部曲 R1–R7 自动化回放、`rp6_hw_bench.py` 60 分钟烤机与 30 轮电源循环、生成 `release_acceptance_report.json` | Tier 4 全部通过 & 签署 Release：1080p **`Avg >= 59.5 FPS` / `1% Low >= 55.0` / `P99 < 18.0 ms`**、`0` 黑块、60m **`SoC < 78.0°C`**、**`CPU 7 >= 95%`**、`0` 小核违规、`0` Taxi Bug、`0 MB/hr` 泄漏、30 轮唤醒 **`< 20.0 ms`** 且 0 崩溃 |

### 6.2 5-Tier 自动化验证门禁总表

```mermaid
flowchart LR
    T0["Tier 0: 洁净室与 BYOG 门禁<br/>(Host Python / < 30s)"] --> T1["Tier 1: 静态提升与 84 项冒烟<br/>(x86_64 + qemu-aarch64 / < 8m)"]
    T1 --> T2["Tier 2: 子系统与 Native 覆盖<br/>(Lavapipe + NEON 差分 / < 5m)"]
    T2 --> T3["Tier 3: 5.5 英寸 1080p UI/字体<br/>(帧捕获 + 包围盒/OCR / < 4m)"]
    T3 --> T4["Tier 4: 三部曲 R1-R7 与 RP6 真机<br/>(ADB + 60m 烤机 + 30x 休眠 / 75m)"]
    T4 --> RC["release_acceptance_report.json<br/>(APPROVED 准出签发)"]
```

| 层级 | 自动化入口工具 | 关键一票否决（Hard Gate） |
| :--- | :--- | :--- |
| **Tier 0** | `cleanroom_repo_audit.py` + `verify_gta4_assets.py` + `verify_misans_coverage.py` | 任何版权字节/禁用区引用、`GTAIV.exe` SHA-256 偏差、6×GXT/49 RPF/260 IMG/192 WTD 异常或 MiSans 缺失码点 `> 0` |
| **Tier 1** | `gta4_lift.py --selftest` + `run_arm64_qemu_test.sh` (`smoke_test.c`) | `RECOMP_TODO > 0`、DCE 差异、SIMD/x87 差分失败、`84/84` 冒烟未全过或 Bionic 符号污染 `> 0` |
| **Tier 2** | `bench_zlib_ng` + `diff_rage_math` + `gta4_dxvk_selftest` + `gta4_openal_selftest` + `gta4_media_selftest` + `save_roundtrip_test` | `zlib-ng < 3.0x`、`max_ulp > 4`、黑块 `> 0`、OpenAL XRun `> 0`、Bink `PSNR < 48 dB`、断电注入存档损坏 |
| **Tier 3** | `ui_ergonomics_audit.py`（双源遥测 + 1080p PNG 分析） | 主字幕 `< 30 px`、次级 HUD `< 24 px`、对比度 `< 7.0:1`、边缘裁切或控件 `IoU > 0`、图标 `SSIM < 0.98` |
| **Tier 4** | `run_trilogy_regression.py`（R1–R7）+ `rp6_hw_bench.py` | 1080p `Avg < 59.5` / `1% Low < 55.0` / `P99 >= 18.0 ms`、黑块 `> 0`、60m `SoC >= 78.0°C`、`CPU 7 < 95%`、小核违规 `> 0`、Taxi Bug、30 轮唤醒 `>= 20.0 ms` 或任意 Crash/ANR |

---

## 7. 子系统详细规范索引（Appendices）

本文档作为总体架构蓝图，所有底层数据结构、指令语义表、寄存器/RVA 侦察日志、HLE 函数签名、着色器参数与 QA 报告 JSON Schema 均在以下 4 份子系统规范中给出完整工程细节：

1. **静态重编译、RAGE 核心与极致性能**：[01_recomp_and_perf.md](drafts/01_recomp_and_perf.md)（PE 节区指纹、`0x8F0` TLS 与 SafeSEH 布局、10 种新指令提升、EFLAGS DCE / NEON / IC 去虚化、256 分片 NDK 编译、`zlib-ng` / CRT / `atStringHash` / `Matrix34` 原生覆盖、4 GiB 堆与 `768 MiB` 流式池、SD8 Gen 2 三丛集调度）
2. **图形管线、音视频后端、Win32 HLE 与原生 PC 修复**：[02_gfx_media_and_fixes.md](drafts/02_gfx_media_and_fixes.md)（RAGE D3D9 增量、`SwapChain`/MRT/`INTZ`/VTF/环形 Staging、无锁状态过滤与常量脏区间合并、Turnip GPL=Off/KGSL/预热 Cache、21 DLL / 329 静态导入 + 动态模块 HLE、OpenAL Soft + EAX、FFmpeg Bink 16-API & WMV、`CRYPT32` 互通、离线三部曲解锁、`runtime/rage_fixes/` 60 FPS 与 Console+ 视觉）
3. **5.5 英寸 1080p UI/HUD 人体工学、`MiSans` 排版与 RP6 掌机 UX**：[03_rp6_55inch_ui_ux.md](drafts/03_rp6_55inch_ui_ux.md)（401 PPI 物理光学模型、`hud.dat`/`frontend_360.dat` 全量 Before/After 坐标表、手机 `1.40x` 视口与 `whm` Cursor Snap、字幕 Pill + CJK 断行、`L1+RS` 23 台电台轮盘、`MiSans` 3,639 字符无损 `A8R8G8B8` 烘焙与原生 `CFont`、Retro/Xbox `userSwap xor hwRetroSwap`、Hall/L2 IMU/Silver 震动、`<20ms` 休眠与低电原子存档、MiSans Kotlin 启动器）
4. **5-Tier 端到端自动化验证、基准与发布验收规范**：[04_test_and_acceptance.md](drafts/04_test_and_acceptance.md)（Winlator 720p 对比基线、Tier 0–Tier 4 详细测试集与 84 项 `smoke_test` 分组、R1–R7 三部曲自动化回归路由、60 分钟烤机与 30 轮休眠阈值、`release_acceptance_report.json` Schema 与 Sign-off 检查清单）
