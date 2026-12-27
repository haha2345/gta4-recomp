# 专题 03（对应 Phase B）：AOT 静态重编译、x86-TSO → ARM64 弱内存序、NEON 与 Win32 运行时深度剖析

> 所属总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | 玩家进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 3 章：【专项一】静态重编译（AOT Lifter）、ISA/浮点精确度、NEON 原生覆盖、虚表 IC、4GiB 流式内存池、TLS/SafeSEH 与 21-DLL Win32/存档/离线三部曲深度差距剖析

### 3.1 纯 Mac 构建树、`generated/chunks/`、`CMakeLists.txt` 强符号锚点与脚本便携性对账（v2.1 实测）

依 `DEC-11`，本工程全面收敛至 **Apple Silicon Mac (`Darwin arm64`) 单一构建宿主**（历史 WSL2/Windows 树仅作溯源参考）。本机磁盘实测状态如下：

| 维度 | 本机 Mac 实测状态（HEAD `f8f64a1`） | Android 构建树（`android/app/src/main/cpp/`） | 风险判定 |
| :--- | :--- | :--- | :--- |
| `generated/chunks/`（258 文件） | **`256/256` 已含 `#if !defined(__aarch64__) \|\| !defined(GTA4_LIFTED_FIXED_X28)` 守卫**（`gta4_chunk_000.c:9-12`）；`gta4_lifted_table.c` 已含 **`120`** 个 `_orig`（含 `L_012AC1E0_orig` @ `L44`） | 已编出 `build/android_arm64/libgta4_lifted_arm64.a`（`219 MB`） | 🟢 已有资产健康；待修生成脚本防止重 lift 回退 |
| `-Wl,-u,L_*` 强锚点 | macOS `-Wl,-u,_L_*`=`116` / `-Wl,-U,_L_*`=`124`；Linux = `0`（[`CMakeLists.txt#L667-L696`](../../CMakeLists.txt#L667-L696)） | **`0` / `0`** 且无 `--whole-archive`（[`android/app/src/main/cpp/CMakeLists.txt#L318-L328`](../../android/app/src/main/cpp/CMakeLists.txt#L318-L328)） | 🔴 ThinLTO 下冷符号/回退危险 |
| `NATIVE_DIRECT_OVERRIDES` | [`gta4_lift.py#L163-L295`](../../tools/lift/gta4_lift.py#L163-L295) = **`119`**（缺 `0x012AC1E0`） | 依赖 `libgta4_lifted_arm64.a` | 🔴 重 lift 静默丢弃字体测量加速 |
| `GTA4_CALL_IC` 槽位掩码 | 全 256 分块实测 **`34,220` 处、`unique=4096`、`max=0xFFF`**（匹配 `gta4_lift.py:1282,1288`、`optimize_chunks_p0.py:320`） | [`cpu.h#L137`](../../runtime/core/cpu.h#L137) 已设 **`16384u`**（`L7` 注释陈旧写 `"4096-slot"`） | 🔴 3/4 运行时 IC 表闲置，碰撞率×4 |
| ARM64 编译与 SVE 检查 | [`build_lifted.sh#L175`](../../tools/lift/build_lifted.sh#L175)：`android29-clang` / `armv8.5-a` / 缺 `-ffixed-x28 +nosve` 且含 Linux 路径 | [`build_android_arm64.sh#L32-L33`](../../tools/android/build_android_arm64.sh#L32-L33) `-mcpu=oryon-1` 缺 `+nosve`（回退 `L36`）；`L158` ThinLTO ON 时跳过 `.a` SVE 检查；[`build_apk.sh#L290`](../../tools/android/build_apk.sh#L290) 仅 release 检查 SVE | 🔴 ABI / ThinLTO SVE 漏检风险 |
| Mac 环境脚本与 Bash 3.2 | [`tools/android/_env.sh#L191-L199`](../../tools/android/_env.sh#L191-L199) 导出 `ADB_BIN` 未导出 `ADB`；`L179-180`（`kotlin-compiler/stdlib-*.jar`）在 `zsh` 报错；`run_y700_multiscene.sh:123` 与 `build_openal_soft.sh:32,67` 含 `${var,,}`（macOS `/bin/bash 3.2.57` `bash -n` 不拦截） | NDK `28.2.13676358`（`darwin-x86_64/bin`）**含 `llvm-bolt`（92 MB）**，**不含 `libVkLayer_khronos_validation.so`** | 🔴 Phase 0 `M0.1.3`/`M0.2.1` 先行止血 |

**统一修复方案**：
1. 在 `gta4_lift.py` 补入 `0x012AC1E0 -> gta4_native_CFont_GetStringWidth`（对齐 **`120`** 个 `*_orig`），并将生成端与 `optimize_chunks_p0.py` 的 IC 掩码统一升至 `0x3FFF`、更新 `cpu.h:7` 注释。
2. 生成单一事实源 `cmake/gta4_strong_lifted_syms.cmake` 供 macOS / Android 双端统一 include。
3. 修复 `_env.sh` `ADB` 别名与 `zsh` 通配符；统一 `build_lifted.sh:175` 与 `build_android_arm64.sh:32-33,158`（`android35-clang`、`+nosve`、`-ffixed-x28`、`-DGTA4_LIFTED_FIXED_X28=1`），并在 Debug/Release 最终 `.so` 均强制运行 `tools/qa/check_y700_arm64_isa.sh`。

### 3.2 ISA 语义、EFLAGS DCE 与 x87/SSE 浮点精确度审计

- **已达标部分**：256 个分块中 `47,453` 个 lifted 函数无任何 `RECOMP_TODO`、`dispatch=0`、`dispatch_jmp=2,605`；过程间 EFLAGS 死代码消除与 `comiss+lahf` 融合（[`gta4_lift.py#L468-L1085`](../../tools/lift/gta4_lift.py#L468-L1085)）已由 12,000 轮 Clang 等价模糊测试验证。
- **浮点与 MXCSR 关键缺陷（`RC-14` / `GAP-P1-08`）**：
  - WSL2 `generated/chunks/gta4_chunk_025.c:12660` 对 `stmxcsr` 直接发射硬编码 `wr32(..., 0x00001F80u);`；`gta4_chunk_143.c:12494` 对 `ldmxcsr` 发射空注释（全语料共 **`16` 处**）。一旦游戏内音频中间件、Bullet 物理或 MSVC CRT 设定 `FTZ (bit 15)` / `DAZ (bit 6)` 或非默认舍入模式（`RC bits 13:14`），ARM64 的 `FPCR` 完全不会联动，导致：
    1. 非规格数（denormals）未冲刷为零，在特定音频滤波/粒子衰减路径上触发微码慢路径或轻微数值偏移；
    2. 往返读取 `MXCSR` 得到虚假的 `0x1F80`。
  - [`cpu.h#L1068-L1110`](../../runtime/core/cpu.h#L1068-L1110) 中 `CPU.st[8]` 采用 64 位 `double`（53 位尾数）模拟 80 位 x87 扩展精度，且 `wri32/16/64` 忽略 `cpu_get_fcw` 的舍入控制位（全语料有 `56` 处 `f80` 相关访问点，`0` 处 `fnsave_frstor`）。
  - **修复与门禁（作用域 `FPCR` 硬规则，v2.0 修订）**：在 `CPU` 结构体新增 `uint32_t mxcsr`（初值 `0x1F80u`），**严禁全局篡改线程 `FPCR`（尤其严禁全局开启 `AFP` `AH|FIZ|NEP` 位，否则会改变 NEON 覆盖函数、编译器生成代码及同线程调用的 Vulkan 驱动/OpenAL/AAudio 库的 `NaN`/`-0.0`/`fmin`/`fmax` 语义）**。仅在 `guest_mxcsr != 0x1F80u` 时于 `gta4_call_lifted_x28` 与 HLE 回调边界执行懒式作用域 `FPCR` 保存与恢复（同步 `FZ` 位 24 与 `RMode` 位 22:23，回宿主必还原）；将 `wri*` 路由至尊重 `fcw` 的舍入辅助函数；并扩充 [`lifter_diff_test.c`](../../tests/lifter_diff_test.c) 至 Top-200 PE 指令分布（增加 `fpcr_host_leak_count == 0` 断言）。

### 3.2.1 x86-TSO → ARM64 弱内存序与编译器自旋外提深度剖析（`GAP-P0-13` / `RC-23`）

- **已核实根因**：[`cpu.h#L275-L290`](../../runtime/core/cpu.h#L275-L290) 与 [`#L1159-L1167`](../../runtime/core/cpu.h#L1159-L1167) 将全部非 `LOCK` 客户机内存读写降级为纯 **`memcpy`**（仅 `LOCK` 前缀使用 acquire-release，见 `L290`），[`gta4_lift.py`](../../tools/lift/gta4_lift.py) 无任何内存屏障发射逻辑。
- **双层失效机制（且 x86 L2 仿真完全盲视）**：
  1. **编译器优化层（最危险）**：`-O2`/ThinLTO 下对非原子客户机内存的自旋等待读（如 `while (!flag) {}`）可能被**外提至循环外变为永久死循环**；
  2. **硬件弱内存序层**：RAGE `pgStreamer` 队列、音频命令环、MSVC 双重检查锁等依赖 x86-TSO Store-Release / Load-Acquire 的非 `LOCK` 写法在 Oryon ARM64 多核上会发生 Store-Load / Load-Load 乱序，导致随机读到半初始化对象或挂起。
- **工程修复规格**：
  1. 新增静态扫描脚本 `tools/lift/audit_tso_hazards.py`，自动识别：① 非栈回边自旋轮询读；② 跨函数/跨线程共享状态标志位写入与读取模式；③ 无 `LOCK` 前缀的发布/订阅结构。
  2. 在 ARM64 编译路径（已开启 `rcpc3`）对命中站点发射 **`__ATOMIC_ACQUIRE`（`LDAPR`）/ `__ATOMIC_RELEASE`（`STLR`）** 及自旋回边 `compiler_barrier`；并提供环境变量诊断开关 **`GTA4_STRICT_TSO=1`**（将全部非栈读写临时升级为强序，用于疑难竞态 A/B 定位）。
  3. 编写 `tests/arm64_tso_litmus_test.c`（覆盖 MP / SB / LB / IRIW 及自旋外提模式），纳入 **`L1-Mac`（Apple Silicon ARM64）** 与 **Y700 8 核真机长时压测**。

### 3.3 NEON 原生覆盖与 `dispatch_icall` 虚表内联缓存剖析

- **精确覆盖/钩子统计口径**：`120` 个 AOT 直接覆盖（WSL2，`L_*_orig`，仓库 `gta4_lift.py` 现 `119` 项待补 `0x012AC1E0`）+ `5` 个运行时 MSVC CRT 覆盖（`crt_overrides.c:354-358`）+ `1` 处中段入口别名 `0x00DC2A83` = `126` 处 VA 注册 / `125` 个原生函数体（另有 `18` 个 `rage_fixes.cpp` 独立钩子）。分布于 `rage_hotspots_neon.cpp`（3,444 L）、`rage_vis_neon.cpp`（2,133 L）、`rage_phys_aud_neon.cpp`（3,570 L）、`rage_hash_math.cpp`（1,639 L）、`rage_font.cpp`（1,912 L）、`zlib_ng_bridge.c`（432 L）、`crt_overrides.c`（469 L）。
- **虚表 IC 碰撞与 Oryon 缓存驻留修正（`T1` / `RC-24` 定案）**：
  - 全程序 `generated/chunks/` 实测 `GTA4_CALL_IC = 34,220` 处间接调用、现行 **`unique=4096` / `max=0xFFF`**（`gta4_lift.py:1282,1288`），而 [`cpu.h#L137`](../../runtime/core/cpu.h#L137) 已预留 `16384u` 槽（`256 KiB`），3/4 表空间闲置。
  - **v2.1 硬件纠偏**：SM8850P Oryon 实为 **`192 KiB L1I + 96 KiB L1D`**（每簇共享 **`12 MiB L2`**）。因此不仅 `256 KiB` 超出 L1D，**即便压缩至 `128 KiB` 依然大于 `96 KiB` L1D**——真正决定性能的是**活跃热点工作集 miss 率**而非整表大小。
  - **两阶段演进路线**：
    - 阶段 1（立即止血）：仓库 `gta4_lift.py` 与 `optimize_chunks_p0.py` 同步为 `0x3FFF`（16,384 槽），消除重新生成导致的 4 倍冲突退化。
    - 阶段 2（数据驱动优化）：先在真机用 `simpleperf` 实测 `L1-dcache-load-misses`；若 IC 查表确系热点，再在 `#if defined(__aarch64__)` 下改为 **`struct IcEntry { uint32_t va; uint32_t fn_off; }`**（2 路每组 `16 B`、全表 **`128 KiB`**，每 64 B 缓存行容纳 4 组），相对 **`__ehdr_start`** 计算偏移（兼容 BOLT `.text.cold` 拆分），并配合热点单态内联快路径降低 L1D 占用。

### 3.4 4 GiB 客户机地址空间、流式内存池、Taxi Bug 防护与 `mem.c` 并发缺陷

- **布局现状**：[`mem.c#L510-L645`](../../runtime/core/mem.c#L510-L645) 实现 2 MiB 对齐的 4 GiB 映射窗，划分 **`2.75 GiB` O(1) 堆 + `768 MiB` 流式池**，支持 Android 16 KiB 子页权限并集与 `MADV_HUGEPAGE` / `MADV_DONTNEED`。
- **致命并发缺陷（`GAP-P0-06`）**：[`mem.c#L977-L986`](../../runtime/core/mem.c#L977-L986) `gta4_heap_free()` 在释放对象推入 TLS magazine 之前，对 `hdr->magic` 先做非原子 relaxed 读校验是否等于 `GTA4_HEAP_MAGIC_ALLOC`，再普通存储新 magic。若两个线程同时释放同一指针，二者均可穿透检查，将同一块内存分别挂入两个线程的 freelist，随后分配给不同子系统导致极难复现的跨对象踩踏崩溃。**修复**：改用单条原子 CAS（`__ATOMIC_ACQ_REL` / `__ATOMIC_RELAXED`），失败即记录告警并安全拦截。
- **碎片、栈泄漏与 Taxi Bug 防护（`GAP-P1-10`）**：[`mem.c#L1030-L1080`](../../runtime/core/mem.c#L1030-L1080) 的 `g_stack_freelist` 上限固定 `256`，超过后**静默泄漏**；且缺少大关卡/剧集切换时的流式池空闲页批量归还（`gta4_stream_trim_free_pages()`，对 `>64 KiB` 空闲跨度执行 `MADV_DONTNEED`）。在 `S09`（Three Leaf Clover）与长时漫游中必须联动车辆模型多样性传感器，确保 `0` Taxi Bug（所有车辆流式池槽位未因内存碎片退化至默认出租车模型）。

### 3.5 静态 TLS（`0x8F0`）、动态 TLS 与 SafeSEH 栈展开差距

- **已验证稳固部分**：`0x8F0` 静态 TLS 模板复制与 1088 槽无锁代际回收（`g_tls_slot_gen`）经 PE 头与源码双重验证无误；`GTAIV.exe` `LoadConfig.seh_cnt = 3`，现有 `256` 容量完全足够。
- **真实缺口（`GAP-P1-09`）**：[`tls_seh.c#L431-L551`](../../runtime/core/tls_seh.c#L431-L551) 的 `write_guest_context()` 仅保存通用寄存器，**遗漏 XMM0..7 与 x87 上下文**；`gta4_seh_raise_exception()` 仅执行一阶段搜索，**未执行 `EXCEPTION_UNWINDING (0x2)` 二阶段展开**，导致 `__CxxFrameHandler3` 保护域内的 C++ 局部对象析构函数和互斥解锁不会执行；此外 `gta4_safeseh_is_valid_handler`（`L330`）放行任意 lifted `.text` 地址（应逐步收紧至合法注册表或记录异常越界审计）。

### 3.6 21-DLL Win32 HLE、停机 UAF、原子存档竞争与离线三部曲切换剖析

- **线程停机 UAF（`GAP-P1-07`）**：[`kernel32_shim.c#L3482-L3565`](../../runtime/win32/kernel32_shim.c#L3482-L3565) `gta4_win32_shutdown()` 在等待 `1.5s` 超时后，即便仍有未退出的工作线程（`remaining > 0`），仍继续释放 `g_vallocs`、关闭 `g_mapviews` 并重置子系统、清零 `g_shutting_down`。高负载下（如后台仍在解压流式资产或关闭 AAudio）必然触发 UAF。修复策略为：宽限期提高至 `3.0s` 并打印阻塞线程调用栈；仅当 `remaining == 0u` 时执行破坏性释放，否则仅做安全脱离（epoch 僵尸表等待进程回收）。
- **原子存档 4 步写并发漏洞（`GAP-P0-05`）**：[`kernel32_shim.c#L1262`](../../runtime/win32/kernel32_shim.c#L1262), [`#L1300`](../../runtime/win32/kernel32_shim.c#L1300), [`#L5397`](../../runtime/win32/kernel32_shim.c#L5397), [`#L5436-L5446`](../../runtime/win32/kernel32_shim.c#L5436-L5446) 存在三大缺陷：
  1. 临时文件固定命名 `%s.tmp` / `%s.bak.tmp`，双线程同写同一配置/存档槽位必然相互踩踏；
  2. 读打开路径触发 `gta4_atomic_recover_file()` 会直接 **`unlink()` 正在写入中的 `.tmp`**，破坏并发写事务；
  3. 非 `O_TRUNC` 分支调用 `copy_fd_exact` 后缺少 `lseek(fd, 0, SEEK_SET)`，导致后续追加/覆盖偏移错乱。
  - **修复**：统一使用 `%s.tmp.<pid>.<tid>.<atomic_seq>`；引入按规范化路径哈希分片的读写锁（及仅回收 `mtime > 60s` 且未在活跃表中登记的孤儿 `.tmp`）；`copy_fd_exact` 后立即归零偏移；并将 `ProfileSettings`、`ControlMap.dat`、`*.ini`、`*.dat` 与 `SGTA400..SGTA415` 全部强制纳入原子路径匹配（解耦 `GTA4_SAVE_DIR`）。
- **离线三部曲与硬件身份（`GAP-P2-06` / 剧集切换）**：[`offline_trilogy_shim.c`](../../runtime/win32/offline_trilogy_shim.c) 已完整离线解锁 3 部作品（`GetDLCCount()==3`、`BIsDlcInstalled()==1`、`RGSC_IsEpisodeUnlocked()==1`），但 `gta4_trilogy_set_episode()` 目前仅在启动时通过 CLI `--episode=` / `GTA4_EPISODE`（`host_pc/main.c:1183`、`jni_bridge.cpp:2770`）调用，**尚不支持免重启 APK 在线切换 `IV <-> TLAD <-> TBoGT`**。同时 [`offline_trilogy_shim.c#L1507-L1509`](../../runtime/win32/offline_trilogy_shim.c#L1507-L1509) 仍硬编码 `"Adreno 740"` 与 `DeviceId=0x0740u`（注释 `L10, L1646`），须更新为动态读取真实 Vulkan 设备属性（`Adreno 840` / `0x44050A31`）。

---
