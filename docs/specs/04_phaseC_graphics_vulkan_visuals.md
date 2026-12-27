# 专题 04（对应 Phase C & E）：D3D9 桥接、SM3→SPIR-V、真机 VVL、Adreno 840 TBDR、视觉审计与 90Hz/FusionFix

> 所属总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | 玩家进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 4 章：【专项二】D3D9 桥接、SM3→SPIR-V 编译器、全三部曲着色器语料与 PSO 预热、Adreno 840 Vulkan 1.4 TBDR、SGSR v2/DRS、11 张 PNG 逐帧视觉审计与 RAGE 60+FPS/16:10 钩子深度剖析

### 4.1 真实 Y700 基线与 Vulkan 1.4 核心通路现状

在真机 `TB323FU`（`Adreno (TM) 840`，`Vulkan 1.4.295`，`driverVersion=0x8034A01F`，`120Hz` 面板 `modeId=1`）上，提交 `7630def` 的 5 场景实拍数据（提取自 `run_summary.txt`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/run_summary.txt`） 与 `y700_benchmark_comparison.md`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/calibrated_baseline/y700_benchmark_comparison.md#L1-L28`））如下：

| 场景 | 剧集 / 存档 | 稳态 FPS（Min/Avg） | `p99` (ms) | GPU (ms) / Max | G-Buf (ms) | 稳态 `fdraws` (峰值) | 缓存 PSO | 真实 `drs` 比例 | 真实 `soc_c` / `skin_c` | `therm_stage` | 日志 `watts`（⚠️ **合成估算值**） |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `bench_iv` | IV / 无 | **`60.00 / 60.00`** | `18.23` | `13.04` / `14.39` | `5.26` | `1,095` (`1,491`) | `512` | **`56%`** | `50.8..59.4°C` / `33.8°C` | `0` | `7.16 W`（`usb_w=0.000`） |
| `r1_dock` | IV / `SGTA410` | **`60.00 / 60.00`** | `18.80` | `13.33` / `13.75` | `2.57` | `3,311` (`3,514`) | `526` | **`46%`**（触底） | `81.1..88.8°C` / `38.3°C` | **`2`** | `8.43 W`（`usb_w=0.000`） |
| `r2_rain` | TLAD / `SGTA411` | **`60.00 / 60.00`** | `16.77` | `12.72` / `13.83` | `4.33` | `2,506` (`2,747`) | `526` | **`46%`**（触底） | `81.1..85.7°C` / `38.7°C` | **`2`** | `8.16 W`（`usb_w=0.000`） |
| `r3_heli` | IV / `SGTA412` | **`60.00 / 60.00`** | `17.11` | `12.99` / `13.42` | `3.56` | `2,912` (`3,059`) | `527` | **`56%`** | `67.2..72.6°C` / `36.8°C` | `0` | `7.80 W`（`usb_w=0.000`） |
| `star_junction_day` | IV / `SGTA412` | **`60.00 / 60.00`** | `17.45` | **`14.50` / `14.89`** | `4.27` | `3,804` (`3,806`) | `527` | **`46%`**（触底） | **`93.8..94.6°C` / `40.0°C`** | **`2`** | `9.41 W`（峰 `10.14 W`，`batt_w=3.940`） |

> [!WARNING]
> **必须正视的双重警讯**：虽然 5 场景平均帧率锁定 `60.00 FPS`，但：① `bench_iv`（`18.23ms`）与 `r1_dock`（`18.80ms`）的 **`p99_ms` 已超过商业红线 `17.5 ms`**；② 白天时代广场（`star_junction_day`）GPU 均值 **`14.50 ms`（峰值 `14.89 ms`）仅剩 `~1.8 ms` 帧预算裕量**，且 **DRS 已砸到 `46%` 最低地板（`1398×876` 升频 3K），SoC 实测飙至 `94.6°C`、外壳 `40.0°C` 触发 `therm_stage=2`**！

### 4.2 `963` 行 / `2,889` 次正则命中 `VUID-VkImageMemoryBarrier2-oldLayout-01210` 根因拆解

WSL2 `y700_vvl_strict_audit.log`（`1,003,688 B`，Lavapipe `Vulkan 1.4.318`）中检出 **`963` 行 `Validation Error`**（因每行含 3 次关键字匹配，旧正则报告 **`2,889` 次命中**），`0` Warning，全部指向**唯一一个 VUID 与唯一一个句柄 `0x41550000004155`**（`482` 次 `newLayout` + `481` 次 `oldLayout`）：

```text
vkCmdPipelineBarrier2(): pDependencyInfo->pImageMemoryBarriers[0].newLayout
(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) is not compatible with
VkImage 0x41550000004155[] usage flags VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT.
```

- **精确代码根因**：
  1. `get_or_create_feedback_scratch()`（[`vulkan_adreno_ops.cpp#L1484-L1501`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L1484-L1501)）创建 `VkFeedbackScratch` 时仅赋 `ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT`（不含 `DEPTH_STENCIL_ATTACHMENT_BIT`）。
  2. 随后在 [`vulkan_adreno_ops.cpp#L6342`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L6342) 检查并于 [`#L6444-L6476`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L6444-L6476) 强行向该非深度附件图像发射 `DEPTH_STENCIL_READ_ONLY_OPTIMAL` 屏障转换。
- **修复规格（`GAP-P0-01` + 真机 `y700VvlAudit` 双端闭环）**：
  1. 对 `fb_override` 反馈拷贝图像统一使用 `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`，并在绑定路径清零对应的 `ro_ds_mask` 位，一次性清零 `963` 条 `01210` 错误。
  2. **真机 `y700VvlAudit` 闭环（v2.1：NDK 28.2 不自带验证层）**：在真实 `TB323FU` 上验证 `Heap[2]`/`FDM`/`QF[1]` 跨队列所有权转移等 Adreno 专属路径。新增 `y700VvlAudit` 构建变体（从 **Khronos `Vulkan-ValidationLayers` GitHub Android `arm64-v8a` release** 拉取打包 `libVkLayer_khronos_validation.so` + 启用 `VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT` 同步校验），并在 C++ `VkDebugUtilsMessengerEXT` 回调内维护**原子错误计数（覆盖全部 `VUID-*` 与 `UNASSIGNED-*` 警告/错误）**，彻底取代易漏检的日志文本正则。

### 4.3 `Heap[2]` (`VK_QCOM_tile_memory_heap`) 三槽容量精确数学与 `T2` 格式探测矩阵

虽然设备档案明确报告 `Heap[2]` 拥有 **`14.24 MiB`（`14,929,920 B`）片上 Tile Memory**（`flags=0x9 DEVICE_LOCAL | TILE_MEMORY_BIT_QCOM`，`Type[10]`），但全部 5 个真机日志均输出：

```text
[VK_TILE_PROBE] FALLBACK: using LAZILY_ALLOCATED Type[9] for 3040x1904 5 transient GBR images (lazy_mask=0x13)
```

- **规范与预算三重纠偏（v2.0 修正）**：
  1. **Vulkan 规范口径**：`VkTileMemoryRequirementsQCOM.size` 返回的是**整张资源在 Tile Memory 堆中的总分配字节数**（非单 tile 大小）；若超出物理堆限制或配置不被驱动支持，驱动会返回 `size = 0, alignment = 0`。
  2. **3 槽（`kTransientMask = 0x13` → `GBR0`, `GBR1`, `GBR1_copy`）精确预算表（[`vulkan_adreno_ops.cpp#L2585-L2690`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L2585-L2690)）**：

| DRS 渲染分辨率 | 单张 32bpp 理论体积 | 3 槽合计理论体积 | 对比 `Heap[2]` (`14.24 MiB`) | 实际可行混合装包策略 |
| :---: | :---: | :---: | :---: | :--- |
| `3040×1904`（原全屏） | `22.08 MiB`（实测 `22.4 MiB`） | `66.24 MiB` | ❌ 严重超限 | 不可能 |
| `2128×1332`（`70%`） | `10.81 MiB` | `32.43 MiB` | ❌ 3 槽全超 | 最多 `1` 槽 `Heap[2]` + `2` 槽 `Type[9]` |
| `1702×1066`（`56%`） | `6.92 MiB` | `20.76 MiB` | ❌ 3 槽仍超 | `1–2` 槽 `Heap[2]`（视对齐开销）+ 余下 `Type[9]` |
| `1520×952`（`50% Eco`） | `5.52 MiB` | `16.56 MiB` | ⚠️ 3 槽略超 | **`2` 槽 `Heap[2]`（`11.04 MiB`）+ `1` 槽 `Type[9]`** |
| `1398×876`（`46%`） | `4.67 MiB` | `14.01 MiB` | ⚠️ 贴边 | `2–3` 槽 `Heap[2]`（视驱动对齐） |

  3. **历史实证纠偏与 `[VK_TILE_DEMOTE]` 语义澄清（v2.1）**：`$Y700_TABLET_PACK` 的 Dec 24–25 日志已证实 `Type[10]` 在 `<=1920×1200`（`fmt=58`）上**成功激活**（`1520×952` `qcom_mask=0x3` 覆盖 `79.01%`），Dec 26 `7630def` 全员回退系当时按 `3040×1904` 申请超 `14.24 MiB` 所致；且 **`VK_QCOM_tile_shading (v1)` 已暴露**（待 Spike 2 建 `VkDevice` 查特征位）。同时明确 **`[VK_TILE_DEMOTE]`**（[`vulkan_adreno_ops.cpp#L6075-L6105`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L6075-L6105), [`#L8801`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L8801)）监控的是 **RenderPass 通道内 `local_read`/瞬态附件中途打断事件**——**即便 `DEC-02` 最终回落 `Type[9]`，也必须严格保持 `[VK_TILE_DEMOTE] == 0`**，二者互不矛盾。
- **Phase 0 Spike 2 探测规格（`GAP-P1-01`）**：在真机运行扩展后的 [`day1_y700_probe.cpp`](../../tools/android/day1_y700_probe.cpp)，验证 `{A2R10G10B10, B10G11R11_UFLOAT_PACK32, R8G8B8A8_UNORM, R16G16B16A16_SFLOAT}` × `{1398×876, 1520×952, 1702×1066}` × `VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM` 及 `VK_QCOM_tile_shading` 是否存在；支持则走 3 槽混合装包，否则干净回落 `Type[9]` + 默认外围 `FDM`。

### 4.4 `FDM`、`StateBlock`、`GammaRamp`、`OCC_TELEM` 与 `SGSR v2` 分配浪费

- **`VK_EXT_fragment_density_map`（`GAP-P1-02`）**：虽然 `vkCreateDevice`（[`vulkan_adreno_core.cpp#L640-L650`](../../runtime/d3d9_bridge/vulkan_adreno_core.cpp#L640-L650)）已正确挂载 `pNext = &f2` 并在 Y700 分配了 `95×60 R8G8_UNORM` 密度图，但 fused 通道受未设置的 `GTA4_VK_FUSED_FDM=1` 关闭（[`vulkan_adreno_ops.cpp#L3146-L3155`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L3146-L3155)），unfused 通道硬性要求 `g_guest_w == g_alloc_w` 且 `!has_hdr_rt`（[`#L5017-L5023`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L5017-L5023)），在 Tier 0 DRS 下恒不成立。**修复**：解除 DRS 阻塞，在几何/天空/植被通道默认启用外围 `2×1`/`2×2`（中心 `1×1` 保锐）安全 `FDM`，UI 与阴影通道保持排除。
- **以下 3 项先由 Phase 0 Spike 3 D3D9 API 调用计数插桩定性，严禁盲目造假**：
  - **`StateBlock` 严重残缺（`GAP-P1-03`）**：`vk_begin_sb`/`vk_end_sb`（[`vulkan_adreno_ops.cpp#L9891-L9896`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L9891-L9896)）与 `vk_sb_capture`/`vk_sb_apply`（[`#L10656-L10685`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L10656-L10685)）仅快照 `rs[256]`/`samp[20][16]`/`tss[8][32]`。先统计游戏实际调用 `CreateStateBlock`/`Capture` 的类型与掩码，再按需补齐纹理、VDecl/FVF、VS/PS、VB/IB 及常量并配单测。
  - **`GammaRamp` 空桩（`GAP-P2-01`）**：[`vulkan_adreno_ops.cpp#L8547-L8548`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L8547-L8548) 为空桩；若 Spike 3 证实游戏调用 `SetGammaRamp`，则在最终 Present 着色器注入 256 项 LUT。
  - **`VK_QUERY_TYPE_OCCLUSION` 零触发（`GAP-P2-02`）**：5/5 真机日志均记录 **`[VK_OCC_TELEM] issued=0`**。**注意**：RAGE 引擎自带 CPU 软件遮挡剔除（`0x014934E0`/`0x01493D30`），PC 原版渲染路径本身可能不创建 D3D9 遮挡查询；**严禁为满足门禁伪造虚假查询**，仅当 Spike 3 证实游戏确实调用 `CreateQuery(D3DQUERYTYPE_OCCLUSION)` 时再修复能力位通告。
- **`g_sgsr2_mv_img` 过度分配（`GAP-P2-03`）**：[`vulkan_adreno_ops.cpp#L5310`](../../runtime/d3d9_bridge/vulkan_adreno_ops.cpp#L5310) 将运动矢量缓冲分配为全屏 `3040×1904` 而非 `guest_w×guest_h`，白白浪费 `11–22 MiB` 显存与带宽。

### 4.5 全三部曲着色器语料精确 SHA-1 `rgxa` 去重表与 PSO 预热差距

按 [`vulkan_adreno_core.cpp#L2426-L2455`](../../runtime/d3d9_bridge/vulkan_adreno_core.cpp#L2426-L2455) 真实 `rgxa` 二进制解析器与 SHA-1 精确去重（**正式取代早期原始 token 扫描误报的 `4,706`**）：

| 着色器目录 | `.fxc` 文件数 | 原始 VS / PS / 合计 | **SHA-1 去重唯一 VS / PS / 合计** | 备注与重叠关系 |
| :--- | :---: | :---: | :---: | :--- |
| `common/shaders/win32_30` | `102` | `833` / `856` / `1,689` | **`240` / `413` / `653`** | 原版基础集（与 `update` 重叠 **`0 VS / 0 PS`**） |
| `common/shaders/win32_30_atidx10` | `102` | `833` / `856` / `1,689` | **`241` / `413` / `654`** | BYOG 预扫默认读取目录 |
| `update/common/shaders/win32_30` | `103` | `838` / `862` / `1,700` | **`838` / `862` / `1,700`** | 含 `gta_trees_extended.fxc`（独立重编字节码，无哈希重叠） |
| `TLAD/` 与 `TBoGT/` | `0` | `0` / `0` / `0` | **`0`** | 两部资料片共享 `common`/`update` `.fxc` 语料 |
| **并集（`atidx10 \| update`）** | `205` | `1,671` / `1,718` / `3,389` | **`1,079` / `1,275` / `2,354`** | `start_byog_fxc_scan_if_needed` 覆盖范围（`common\|update` = `2,353`） |
| **有效运行时（`GTA4_PREFER_VANILLA_SHADERS=1`）** | `103` | — | **`245` / `419` / `664`** | `common` + `gta_trees_extended.fxc` |
| **真机 `shaders_v1.g4spv` 完整对账** | — | — | **`2,797` 条变体** | **`2,354`**（`vkey=0` BYOG 预扫）+ **`443`**（运行时 `local_read`/`fp32_rt`/`depth_sampler`/`rt_uv_scale` 变体） |

- **PSO 预热缺口（`GAP-P1-06`）**：真机 `.g4vk` 仅存 **`512–527` 条 PSO 配方**（仅覆盖 5 个稳态测试点），远远不足以覆盖三部曲全部主线任务、室内、天气与特效组合；且 [`vulkan_adreno_core.cpp#L2400-L2405`](../../runtime/d3d9_bridge/vulkan_adreno_core.cpp#L2400-L2405) 的 BYOG 扫描仅编译 `vkey=0`，漏掉 `local_read`/`fp32_rt_mask`/`depth_sampler_mask`/`rt_uv_scale_samp_mask` 等关键变体。须通过自动化 36 分片回归（第 7 章）采集全量三部曲 `.g4vk` 清单，实现首次进入任意场景 **`pso_misses == 0`**。

### 4.6 11 张实拍与仿真 `3040×1904` PNG 逐帧视觉审计总表

| # | 文件名 | 平台 / 驱动 | 构图 / 比例 | 曝光与光照 | 阴影 / 水面 / Alpha | HUD 与圆形 `CRadar` | 裁定与关键异常 |
| :-: | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `y700_bench_iv.png`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/y700_bench_iv.png`） | 真机 Y700（Adreno 840） | 满屏 16:10 Hor+ | 暗巷曝光均衡 | 摩托避震/轮胎高光锐利；路面贴图精度一般 | 淡“基准测试”字样 + 顶部遥测条（`60.0 FPS, 6.8W*, 33.8°C`） | **PASS**（镜头切变瞬间，`*`合成功耗） |
| 2 | `y700_r1_dock.png`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/y700_r1_dock.png`） | 真机 Y700（Adreno 840） | 满屏 16:10 Hor+ | 港区夜雾氛围佳；Niko 西装偏暗 | 窗面反射与湿地反光锐利；植被 Alpha 干净 | 完美圆形 `CRadar`；触控图标清晰（`8.4W*, 38.2°C`） | **PASS**（`p99=18.80ms` 超红线） |
| 3 | `y700_r2_rain.png`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/y700_r2_rain.png`） | 真机 Y700（Adreno 840） | 满屏 16:10 Hor+ | TLAD 夜雨质感强烈；胶片噪点自然 | 湿润沥青与出租车反射优异；夹克袖标略暗 | 圆形 `CRadar`；右上“视角”按钮与霓虹牌轻度重叠（`7.8W*, 38.6°C`） | **PASS**（轻微 UI 重叠） |
| 4 | `y700_r3_heli.png`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/y700_r3_heli.png`） | 真机 Y700（Adreno 840） | 满屏 16:10 Hor+ | 黄昏高架光照自然；主角面部背光偏暗 | 桥墩/轮胎接触阴影清晰；远景轻度锯齿 | 圆形 `CRadar`；图标锐利（`8.7W*, 36.8°C`） | **PASS** |
| 5 | `y700_star_junction_day.png`（`$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/y700_star_junction_day.png`） | 真机 Y700（Adreno 840） | 满屏 16:10 Hor+ | 白昼明亮；远景轻度雾霾 | 阴影覆盖良好；**主角面部存在轻微竖向阴影条纹** | 圆形 `CRadar`、“1 Alex”清晰；右上“菜单”压霓虹牌（**`9.7W*, 40.0°C, SoC 94.6°C!`**） | **PASS（触发热悬崖告警）** |
| 6 | `wsl2/y700_bench_iv.png` | WSL2 Dozen（`1.2.363`） | 纯黑 | 全黑 | 无 | 第 3050 帧仍仅显示“载入中...” | **FAIL（JSON 伪标 `PASS`）** |
| 7 | `wsl2/y700_r1_dock.png` | WSL2 Dozen（`1.2.363`） | **左上 `56%×56%` 象限** | 下半部与地面全黑 | 严重损坏（`vk_fmt=58 vr=-13`） | 圆形 `CRadar` 正常绘制于 `3040×1904` | **FAIL（JSON 伪标 `PASS`）** |
| 8 | `wsl2/y700_r2_rain.png` | WSL2 Dozen（`1.2.363`） | **左上 `56%×56%` 象限** | 街道全黑，仅广告牌发光 | 严重损坏（`vk_fmt=58 vr=-13`） | 圆形 `CRadar` 正常绘制于 `3040×1904` | **FAIL（JSON 伪标 `PASS`）** |
| 9 | `wsl2/y700_r3_heli.png` | WSL2 Dozen（`1.2.363`） | **左上 `56%×56%` 象限** | 全黑剪影 | 严重损坏（`vk_fmt=58 vr=-13`） | 圆形 `CRadar` 正常绘制于 `3040×1904` | **FAIL（JSON 伪标 `PASS`）** |
| 10 | `wsl2/y700_star_junction_day.png` | WSL2 Dozen（`1.2.363`） | **左上 `56%×56%` 象限** | **白昼误渲为黑夜，大面积死黑！** | 严重损坏（`vk_fmt=58 vr=-13`） | 圆形 `CRadar` 正常绘制于 `3040×1904` | **FAIL（JSON 伪标 `PASS`）** |
| 11 | `wsl2/y700_vvl_strict_audit.png` | WSL2 Lavapipe（`1.4.318`） | 满屏 16:10 Hor+ | 较真机略偏冷偏亮 | 瓷砖/窗面/树木/NPC 与真机 `r1_dock` 一致 | 圆形 `CRadar` 正常，无触控 UI | **视觉 PASS / VVL FAIL（`963` 错误）** |

- **Dozen 历史故障定性（`DEC-11` 已退役）**：上表 6–11 号为历史 WSL2 Dozen/Lavapipe 审计档案（仅作溯源；`DEC-11` 已退役全部桌面 Vulkan 仿真路径，不再纳入活跃门禁）。现行图形验收统一在真机 **`TB323FU`** `l2_y700_device_audit` 执行：**`CreateImage_fail == 0`、视口子矩形裁切检测、Adreno 基准帧 `SSIM >= 0.92 / PSNR >= 28 dB`**。

### 4.7 全引擎 `> 60 FPS / 90 Hz` 物理与 16:10 钩子审计（`GAP-P1-17`，原 `GAP-P2-04` 升级）

- [`rage_fixes.cpp#L1318-L1337`](../../runtime/rage_fixes/rage_fixes.cpp#L1318-L1337) 已完整注册 **18 个** 钩子（涵盖 `CBike` `sqrt(30*dt)`、`CObject` 车门 30Hz 累加、30 FPS 加载护栏、16:10 手机抬升及 `finalea`/`finaleb` QTE 脉冲展宽 `L765-792`），[`vfs_hud_scaler.cpp#L113`](../../runtime/rage_fixes/vfs_hud_scaler.cpp#L113), [`#L136-L148`](../../runtime/rage_fixes/vfs_hud_scaler.cpp#L136-L148) 保证圆形雷达与准星比例零拉伸。
- **全面 `> 60 FPS` 审计范围（开启 `Bypass Turbo 90 FPS` 的硬前置）**：除 `finalea`/`finaleb` QTE 外，必须在 `60 FPS` vs `90 FPS` 对比测试下逐项审计：① **`CHeli` / `CBoat`** 俯仰阻尼与旋翼推力；② **`CVehicle` 悬挂/刹车距离与转弯半径**（漂移要求 `< 3%`）；③ **`CCam` 跟随弹簧阻尼与瞄准灵敏度**；④ **`fragInstNMGta` 布娃娃/车体撞击冲量**；⑤ **TLAD/TBoGT 脚本连打 QTE**（扳手腕、热舞、铁笼、登机）；⑥ **过场动画自动锁 `60 FPS`**（防止音画与镜头切换错拍）。

### 4.8 `FusionFix` Clean-Room 功能对等与 `.sco` 兼容性处置矩阵（`GAP-P1-19`）

由于 `DEC-04` 停用 `update/common/shaders/win32_30`（且 ARM64 无法加载 x86 `GTAIV.EFLC.FusionFix.asi`），必须明确处置 `FusionFix` 的非着色器修复与 `update/GTAIV.EFLC.FusionFix/*.img` 内 `.sco` 脚本覆写：

| 类别 | 代表功能 / 资产 | 处置结论 | 工程动作与验证锚点 |
| :--- | :--- | :---: | :--- |
| **已原生实现** | 60+FPS 物理/摩托/车门/QTE/加载 30FPS 护栏/16:10 Hor+/圆形雷达/Console+ 泛光与阴影开关 | 🟢 **Native** | 由 `rage_fixes.cpp`（18/18）与 `vfs_hud_scaler.cpp` 承接 |
| **需验证 `.sco` 兼容性** | `update/GTAIV.EFLC.FusionFix/{IV,TLAD,TBOGT}/*.img` 内的 `13+11+12` 个 `.sco`（手机/台球/空气曲棍球/收费站/任务修复） | ⚠️ **Verify** | 在 `DEC-04` 原生着色器下于 `S00..S35` 实测全部 `.sco` 零异常、零依赖 `FusionFix.asi` 私有 native |
| **待补原生视觉修复** | `star_junction_day` **主角面部竖向阴影条纹**、特定玻璃/灯晕排序 | 🔧 **Fix** | 调优级联阴影 depth-bias / normal-offset 并在 `y700_star_junction_day` 基准图复核 |
| **PC 专属非目标** | D3D9→DXVK/Windowed Borderless/Alt-Tab/高键鼠轮询修复/Volumetric Fog Shader Pack | ⛔ **Non-Goal** | 明确记录“不做”，避免范围蔓延 |

---
