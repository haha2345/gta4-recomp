# 专题 07（对应 Phase E & F）：36 分片检查点 Benchmark、四级门禁、六大超越 PC 突破、风险台账与功耗 SOP

> 所属总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | 玩家进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 7 章：「全内容实证闭环」工程化自动验证架构（v2.1 机器可读契约见 [`y700_gates_v2.json`](../y700_gates_v2.json) `schema_version: "2.1.0"`）

### 7.1 三支柱与 4 级纯 Mac + 真机 Y700 分层门禁总览（`DEC-11`）

1. **支柱一（Pillar 1）：`L0-Mac` 离线静态穷举语料 + Darwin 脚本审计**
   - 升级 [`verify_gta4_assets.py`](../../tools/asset_check/verify_gta4_assets.py) 覆盖全部 `715` `.fxc`（`rgxa` SHA-1）、`7` `.gxt`（含 `americanFF.gxt`）+ `whm_table.dat`、全部 `9` `.bik`（`ffprobe` 深探）、`26` 音频配置、`260` `.img` + `49` `.rpf` TOC 及 `THIRD_PARTY_NOTICES.md` / 非 GPL 检查；**并执行 Darwin 脚本 Linux-ism 与 Bash 4+ 显式正则扫描（防 `/bin/bash 3.2.57` 懒解析漏检）**。
2. **支柱二（Pillar 2）：RAGE 客户机内存状态传感器 + `S00..S35` 154 存档确定性检查点 Benchmark（Checkpoint Benchmark Harness）**
   - 彻底废除脆弱的模拟人工开车/寻路导航及盲点击 `1520 950`，由 Mac 宿主经 **`source tools/android/_env.sh` + `"$ADB"`** 驱动真机 `TB323FU`，利用 154 份全任务节点存档空投直达现场，配合确定性镜头/流式巡航与带类型的 RAGE 客户机只读内存探针（`CPed`、`CLoadingScreens`、`scrThread`、`CPhoneInfo`、`CRadioHud`、`CInteriorInst`、`fragInstNMGta`、`CWanted`、`CParachute`、`CStats` 等）及运行时黑匣子（`hang_dump` / `jank_spike`），执行契约见 **7.2.1 节**。
3. **支柱三（Pillar 3）：`L0-Mac → L1-Mac → L2-Y700-Audit → L3-Y700-Perf` 4 级硬退出门禁**
   - 所有阈值、容差与环境开关全部抽离至单一事实源 **[`docs/y700_gates_v2.json`](../y700_gates_v2.json)**（`schema_version: "2.1.0"`），**彻底剔除 `l1_lavapipe_vvl` / `l1_dozen_wsl2` / `l1_arm64_host` / `parallel_workers_wsl2`**。

### 7.2 完整 `S00..S35` 36 分片确定性测试矩阵（全高风险任务/系统映射 + 154 份语料权威前导存档绑定）

> [!NOTE]
> **前导存档规则**：`SGTA4xx` 记录完成任务 `xx` 后的状态，故所有任务分片暂存目标任务**之前**的紧邻前导存档至 `SGTA400`（机器可读契约见 [`y700_gates_v2.json`](../y700_gates_v2.json) `save_corpus` + `shards[].save_fixtures`）。`S00`、`S19` 与 `S25`（*I Luv LC*）无第 0 任务存档，使用 **`CLEAN_NEW_GAME`**（空存档目录，注意规避 `MainActivity.kt:2539-2548` / `rage_fixes.cpp:2079` 的 `load_save=off` 陷阱）。

| 分片 | 剧集 | 覆盖目标任务 / 系统（含全部高风险点） | 权威前导存档夹具（暂存至 `SGTA400`） | 核心 RAGE 类型化内存传感器与量化断言 |
| :---: | :---: | :--- | :--- | :--- |
| **`S00`** | IV | *The Cousins Bellic*（首启/过场/载入） | **`CLEAN_NEW_GAME`**（空存档目录；`IV/SGTA401` 为通关后） | `CLoadingScreens`, `scrThread` `"roman1"`, `CPed` 坐标/血量正常 |
| **`S01`** | IV | *Clean Getaway*（地铁/洗车场室内） | `IV/SGTA409`（`'洗衣房恩怨'`） | `CInteriorInst` ID, `CVehicle` 状态, `scrThread` `"vlad3"` 完成 |
| **`S02`** | IV | *Logging On*（Tw@ 浏览器 + `whm_table.dat`） | `IV/SGTA417`（`'彼岸归航'`） | `CWebBrowser` 当前 URL, 光标 XY, `whm` 字符哈希 100% 命中 |
| **`S03`** | IV | *Search and Delete* / *Portrait of a Killer*（警车电脑） | `IV/SGTA423`（`'Roman之伤'`） / `IV/SGTA446`（`'黑即是白'`） | `CPoliceComputer` 状态, 通缉数据库查询, `CWebBrowser` |
| **`S04`** | IV | *Out of the Closet*（Love-Meet 网页） | `IV/SGTA425`（`'要多简单有多简单'`） / `IV/SGTA426`（`'出柜...'`） | `CWebBrowser` DOM 链接 ID, 邮件已发送标志 |
| **`S05`** | IV | *No. 1*（高速流式竞速） | `IV/SGTA427`（`'...出柜'`） | `pgStreamer` 高水位, RSS 漂移, 竞速检查点序号递增 |
| **`S06`** | IV | *The Puerto Rican Connection*（高架地铁追逐） | `IV/SGTA432`（`'揭穿伪装'`） | `CTrain` 句柄, `CPed` 间距, 流式缺页计数 `==0` |
| **`S07`** | IV | *Blow Your Cover* / *The Snow Storm*（室内 + 3★） | `IV/SGTA431`（`'爱尔兰人的好运'`） / `IV/SGTA433`（`'波多黎各贩毒网'`） | `CInteriorInst`, `CWanted==3`, `CPed` AI 池未耗尽 |
| **`S08`** | IV | *Photo Shoot* / *Ransom*（3D 手机拍照） | `IV/SGTA438`（`'杀意坦然'`） / `IV/SGTA474`（`'她归我管'`，`#74` 完成后在 `#75` 前触发 *Ransom*） | `CPhoneInfo` 状态, `GetRenderTargetData` 输出非黑有效图像 |
| **`S09`** | IV | *Three Leaf Clover*（银行室内 + 5★ + 内存峰值） | `IV/SGTA451`（`'辞废迎金'`） | `Heap/StreamPool` 峰值, `CWanted==5`, 载具多样性 **`0` Taxi Bug** |
| **`S10`** | IV | *Lure*（狙击镜击碎电视） | `IV/SGTA448`（`'Holland之夜'`） | `CCamera` FOV/开镜模式, `CObject` 电视破碎状态 |
| **`S11`** | IV | *Dust Off* / *Paper Trail*（直升机追逐/RPG） | `IV/SGTA452`（`'三叶草'`） / `IV/SGTA453`（`'除尘'`） | `CHeli` 旋翼/HP, 抛射物池, 陀螺仪俯仰/偏航响应 |
| **`S12`** | IV | *Museum Piece* / *Late Checkout*（博物馆/酒店电梯） | `IV/SGTA457`（`'熔毁'`） / `IV/SGTA459`（`'无处遁逃'`，含 `★60` 可选厨房击杀） | `CInteriorInst`, 电梯 Z 坐标单调变化, NPC 生成计数 |
| **`S13`** | IV | *Buoys Ahoy*（快艇/水面着色） | `IV/SGTA463`（`'同盟飞车'`） | `CBoat` 速度, `water.fx` VTF 采样器状态无异常 |
| **`S14`** | IV | *Tunnel of Death* / *Truck Hustle*（隧道/布娃娃） | `IV/SGTA468`（`'保姆行动'`） / `IV/SGTA475`（`'钻石是女孩最好的朋友'`） | `fragInstNMGta` 布娃娃激活, 隧道室内 + RPG 爆炸 |
| **`S15`** | IV | **全分支抉择**：Ivan, Cherise, Clarence, Holland Play, `★60` *Late Checkout*（见 `S12`）, Blood Brothers, Darko, Deal vs Revenge | `IV/SGTA410` / `436` / `440` / `447` / `459` / `469` / `487` / `489`（**均为分叉前存档**；杀 Dwayne/杀 Francis/Deal 须实时分叉） | 全局抉择位域标志 + 存档读写持久化一致性 |
| **`S16`** | IV | *Out of Commission* & *A Revenger's Tragedy*（双结局 QTE） | Revenge (`"finaleb"`): `IV/SGTA491`（`'服丧'`）；**Deal (`"finalea"`)：无预存档，须自 `IV/SGTA489` 实时分叉** | `scrThread` `"finalea"`/`"finaleb"`, 60FPS 连打 QTE 进度条达标 |
| **`S17`** | IV | `14` RCs + `30` 通缉 + `10` Jacob + `10` 出口/`9` 赛车 + `30` Stevie + `9` 暗杀 | 暗杀：`IV/SGTA493`；100% 校验：`IV/SGTA4102`；中段 RC/Stevie：`IV/SGTA452`/`467` | 全部支线计数递增与奖励解锁标志 |
| **`S18`** | IV | `5` 女友 + `5` 好友及全部特殊能力 | `IV/SGTA4102`（Revenge 线 Dwayne 存活/Kate 阵亡）；Kate 存活对照：`IV/SGTA451`/`488` | 好感/尊重浮点值, 叫车/军火车/直升机/炸弹/援兵冷却 |
| **`S19`** | TLAD | *Clean and Serene*（60FPS 摩托编队 + 胶片噪点） | **`CLEAN_NEW_GAME`**（空存档目录；**归档无 `TLAD/SGTA400`**，`SGTA401` 为通关后） | `CBike` 侧滑角, `CTimer::fTimeStep`, 噪点 FX 开关 |
| **`S20`** | TLAD | *Action/Reaction* / *End of Chapter* / *Bad Cop Drop* | `TLAD/SGTA403` / `405` / `412`（另 `★14` Brian 前导：`TLAD/SGTA413`，杀 Brian 须实时分叉） | 飞车党 AI 数, 爆炸数, `Heap` 增量回归正常 |
| **`S21`** | TLAD | *Off Route* / *Was It Worth It?*（隧道/博物馆） | `TLAD/SGTA408`（`'TLAD - 政治'`） / `TLAD/SGTA420`（`'TLAD - 收藏家之选'`） | `CInteriorInst`, `CWanted`, NPC/弹药池 |
| **`S22`** | TLAD | *Get Lost* 结局（监狱突袭 + 俱乐部火灾） | `TLAD/SGTA421`（`'TLAD - 这样值得吗？'`） | 火焰粒子计数, 任务阶段推进, 结局字幕标志 |
| **`S23`** | TLAD | `2` RCs + Terry/Clay + `25+` 帮派战 + `5` Stubbs + `10` Angus + `12` 摩托赛 | 预 RC/Stubbs/Angus：`TLAD/SGTA423`；100%：`TLAD/SGTA424`；帮派战/竞速：`TLAD/SGTA411`/`405` | 支线完成计数, 帮派领地掩码 |
| **`S24`** | TLAD | 空气曲棍球 + 掰手腕 + 高低牌 | `TLAD/SGTA424`（`'TLAD - TLAD完成'`） | 小游戏状态机, 比分/筹码池正确结算（验证无 60FPS QTE 死锁） |
| **`S25`** | TBoGT | *I Luv LC* + *Practice Swing*（高尔夫） | *I Luv LC*：**`CLEAN_NEW_GAME`**（**归档无 `TBoGT/SGTA400`**）；*Practice Swing*：`TBoGT/SGTA402`（`'TBoGT - 中国外卖'`） | `CTimer`, 高尔夫挥杆条与球洞距离计算 |
| **`S26`** | TBoGT | *Momma's Boy*（笼斗）+ *Boulevard Baby*（热舞/香槟） | `TBoGT/SGTA403`（`'TBoGT - 挥杆练习'`） / `TBoGT/SGTA414`（`'TBoGT - 写篇博客！...'`） | 格斗回合/HP, 跳舞节拍同步, `CInteriorInst` 夜店多光源 |
| **`S27`** | TBoGT | *Bang Bang*（粘性炸弹）+ *Caught with Your Pants Down*（APC） | `TBoGT/SGTA412`（`'TBoGT - 第三'`） / `TBoGT/SGTA408`（`'TBoGT - 高空跳台'`） | 活跃粘弹数组, `CTank` 主炮销毁判定 |
| **`S28`** | TBoGT | *Sexy Time*（Buzzard）+ *For the Man Who Has Everything*（列车车顶） | `TBoGT/SGTA406`（`'TBoGT - 收工'`） / `TBoGT/SGTA422`（`'TBoGT - 危机四伏'`） | `CHeli` 火箭/机枪状态, 列车附着标志 |
| **`S29`** | TBoGT | *High Dive* / *Dropping In* / *...Blog This!*（高空跳伞） | `TBoGT/SGTA407` / `TBoGT/SGTA420` / `TBoGT/SGTA416` | `CParachute` 开伞标志, 高度计 Z, 落地 HP |
| **`S30`** | TBoGT | *This Ain't Checkers* + *Departure Time* 结局（机场/客机） | `TBoGT/SGTA410`（`'TBoGT - Kibbutz大哥'`） / `TBoGT/SGTA425`（`'TBoGT - 派对结束'`） | 铁人三项阶段, 机场跑道流式加载, 结局字幕标志 |
| **`S31`** | TBoGT | `3` RCs + Armando/Henrique + `25` 毒品战 + `8` 夜店管理 + `15` 定点跳伞 + 重玩评分 | 预 RC：`TBoGT/SGTA427`；100% 全金牌：`TBoGT/SGTA428` | 重玩奖章位, 6 维评分数值, `50` 海鸥计数 |
| **`S32`** | ALL | 全 `9` 部电视 Bink（含 4 部 EFLC `512×384` 长片） | `IV/SGTA4102`, `TLAD/SGTA424`, `TBoGT/SGTA428` | FFmpeg PTS/DTS 漂移 `<16ms`, 解码帧 CRC, OpenAL `xruns==0` |
| **`S33`** | ALL | 全部 **`23` 电台**（`27` `radio_*.rpf`）+ Independence FM + AudioFocus/Noisy | `IV/SGTA4102`, `TLAD/SGTA424`, `TBoGT/SGTA428` | `CRadioHud` 电台 ID `0..22`, RMS dBFS, `al_err==0`, 断耳 `<100ms` 静音 |
| **`S34`** | ALL | 自动秒级进程重启切换剧集（`IV<->TLAD<->TBoGT`，`DEC-05 = B`）+ `SGTA400..415` 原子存档 + `CRYPT32` | `IV/SGTA4102`, `TLAD/SGTA424`, `TBoGT/SGTA428` | 剧集 ID 准确、启动/切换 `~1.5–2s`、4 GiB 进程级内存 100% 清零、SHA-256 往返一致 |
| **`S35`** | ALL | 24h 天气/时间周期 + 6★ 混乱 + 脱衣舞/商店 + `200` 飞鼠/`50` 特技 | `IV/SGTA4102`（+ `TLAD/SGTA424`, `TBoGT/SGTA428`） | 天气 ID, `CWanted==6`, `fdraws`, `CStats` 收集品计数（`OCC_TELEM` 仅当 Spike 3 证实调用时门控） |

### 7.2.1 `S00..S35` 154 存档确定性检查点与内存传感器 Benchmark 工程架构（取代虚拟摇杆寻路自动驾驶）

> [!CAUTION]
> **反作弊与反混沌双铁律**：**严禁向 `scrThread` 局部变量直接写入 `mission_passed = 1` 伪造通过！** 同时**废除易受 Euphoria 物理与随机交通干扰的“虚拟摇杆自动开车/开枪寻路 AI”**，统一改为 **100% 确定性存档检查点 + 引擎内存传感器与黑匣子 Benchmark**，零人工操作、零物理随机翻车。

1. **双层确定性执行模式（零寻路 AI 混沌）**：
   - **Tier A 154 存档检查点与引擎状态压测切片（`S00..S31`，每切片 `30–90 s`）**：经 `tools/qa/index_trilogy_save_corpus.py --stage-save` 从外部 `.7z` 存档语料库（`${GTA4_SAVE_CORPUS_DIR:-..}`，`DEC-08`）按前导规则将目标节点暂存至 `qa_sandbox` 的 `SGTA400`（`CLEAN_NEW_GAME` 保留空目录）→ 自动触发**三类零混沌确定性负载**：① **引擎内置 `-benchmark` + 固定轨迹相机/流式高速扫图（Camera / Streaming Sweep）**压测 `pgStreamer`、PSO 与 TBDR 带宽；② **任务起爆与过场/室内检查点（Script & Cutscene Trigger Check）**真实运行开场 `.sco` 脚本字节码、室内流式与骨骼动画，只读断言 `scrThread` / `CInteriorInst` / `CPed` / `CVehicle` 传感器正常激活且零崩溃；③ **静态微动作注入（Micro-Action Check，5–15 s）**定点验证手机拨号、Tw@ 网页、切枪与锁屏热恢复 `<20 ms`。
   - **Tier B 子系统确定性驱动器（`S32..S35`）**：状态机自动遍历全部 `9` 部 `.bik`（PTS/DTS 与帧 CRC）、`23` 个电台（RMS 与切台稳定性）、`IV<->TLAD<->TBoGT` 自动进程重启切换 + 暂停菜单 8 页签 + 代表性作弊码、24h 天气与 6★ 混乱。
2. **超时、黑匣子联动与不稳定用例（Flaky）隔离策略**：
   - 检查点切片常规超时收敛至 **`120 s`**（长媒体/多存档分片 `S09/S16/S22/S30/S32/S33` 超时 **`240 s`**），全程联动 **Phase B 落地的 `2.0 s` 画面卡死看门狗（`hang_dump_*.json`）与 `>33 ms` 掉帧尖峰快照（`jank_spike_*.jsonl`）**。
   - 单分片失败后**最多自动重试 `1` 次**；若“首次失败、重试通过”，强制标记为 **`FLAKY_QUARANTINE`**（写入报告待查，**严禁静默算作 `PASS`**）。
   - Mac 单机 **`device_workers = 1`**（经 `source tools/android/_env.sh` + `"$ADB"` + `userdata_profile=qa`）顺序批跑全部 `36` 检查点分片（含分片间降温等待），整轮 **`L2-Y700-Audit` 墙钟耗时压缩至 `~45–60 分钟`**，全程免人工干预。

### 7.3 纯 Mac + 真机 Y700 零假 PASS 硬退出门禁契约（读取 [`y700_gates_v2.json`](../y700_gates_v2.json) `2.1.0`）

为彻底根除历史假 PASS 缺陷，Mac 单机 ADB 调度器严格读取 `docs/y700_gates_v2.json`（`schema_version: "2.1.0"`）执行断言：

```python
# mac_y700_shard_runner.py — v2.1 单机 ADB 硬门禁契约（伪代码）
def evaluate_y700_shard(gates: dict, rc: int, timed_out: bool,
                        log_text: str, vk_cb_stats: dict,
                        png_path: Path, golden_path: Path) -> dict:
    l2 = gates["environments"]["l2_y700_device_audit"]
    vvl_cfg = l2["on_device_vvl_audit"]
    sh_cfg = l2["shard_runner"]
    errors = []
    if rc != 0:
        errors.append(f"process_rc={rc}")
    if timed_out:
        errors.append("timed_out=True")

    # 1. 真机 y700VvlAudit 结构化 VkDebugUtilsMessengerEXT 原子计数
    if vvl_cfg.get("require_debug_utils_callback_counter"):
        if vk_cb_stats.get("error_count", -1) != 0:
            errors.append(f"vvl_error_count={vk_cb_stats.get('error_count')}")
        if vvl_cfg.get("sync_validation_enabled") and vk_cb_stats.get("sync_hazard_count", -1) != 0:
            errors.append(f"vvl_sync_hazard_count={vk_cb_stats.get('sync_hazard_count')}")

    create_img_fail = len(re.findall(r"CreateImage\(tex\) failed", log_text))
    if create_img_fail > sh_cfg["create_image_fail_max"]:
        errors.append(f"create_image_fail={create_img_fail}")

    if re.search(r"SIGSEGV|SIGILL|SIGBUS|FATAL|ANR in com\.gta4recomp", log_text):
        errors.append("runtime_fatal_or_anr")

    # 2. 视口子矩形裁切检测 + Adreno 真机基准帧 SSIM>=0.92 / PSNR>=28 dB
    if sh_cfg["viewport_subrect_clip_check"] and detect_subrect_clip(png_path):
        errors.append("viewport_subrect_clip_detected")
    ssim, psnr = compare_with_golden(png_path, golden_path)
    if ssim < sh_cfg["golden_ssim_min"] or psnr < sh_cfg["golden_psnr_db_min"]:
        errors.append(f"visual_mismatch ssim={ssim:.3f} psnr={psnr:.1f}")

    # 3. 严禁合成公式 est_watts 或静默 CURRENT_AVERAGE 冒充真机功耗门禁
    power_class = classify_power_source(log_text)
    if power_class in ("SYNTHETIC_ESTIMATE", "UNFLAGGED_AVG"):
        errors.append(f"invalid_power_source={power_class}")

    return {"status": "PASS" if not errors else "FAIL", "errors": errors, "ssim": ssim, "psnr": psnr}
```

**`run_all_local_gates.sh` 与 `run_trilogy_regression.py` 强制修正规格**：
1. 删除 `run_all_local_gates.sh:317-320,357` 中一切硬编码 `"gates_total": 18` / `"gates_passed": 18` / `"overall_passed": True`，改为直读真实退出码并剔除 Lavapipe/Dozen/QEMU 调用。
2. 从 [`smoke_test.c`](../../host_pc/smoke_test.c#L77-L79) 读取动态宏 `GTA4_SMOKE_TOTAL_CHECKS`（macOS Metal 精确 **`86`**），废弃旧字符串 `"ALL 84 SMOKE TESTS PASSED"`。
3. 修正 [`run_trilogy_regression.py`](../../tools/qa/run_trilogy_regression.py#L199)：指向真实存在的 `$GTA4_GAME_DIR/tools/test_saves/profile/`；修正 **`R2`**（`episode="tlad"`, `SGTA411`）、**`R4`**（`episode="tlad"`, `SGTA413`）、**`R5`**（`episode="tbogt"`, `SGTA414`）映射；在 `R7` 中纳入全部 4 部 EFLC `512×384` TV `.bik`。

### 7.4 四级门禁（`L0-Mac → L1-Mac → L2-Y700-Audit → L3-Y700-Perf`）汇总判定矩阵

| 门禁层级 | 执行环境 | 核心检查项 | 关键阻断条件（完整阈值见 `y700_gates_v2.json` `2.1.0`） | 产物签收 |
| :---: | :--- | :--- | :--- | :--- |
| **`L0-Mac`** | Apple Silicon Mac（`<15s`） | 全量资产清单、`.fxc`/`.gxt`/`.bik`/音频配置、密钥扫描、硬编码 PASS 扫描、MiSans 零缺字、`THIRD_PARTY_NOTICES.md`、**Darwin Linux-ism & Bash 4+ 正则扫描**、`_env.sh` `ADB` 别名 | 任一异常/明文新密钥/缺字/硬编码 `PASS`/缺失声明/新增 Linux-ism 或 Bash 4+ 语法 | `l0_mac_corpus_manifest.json` |
| **`L1-Mac`** | Apple Silicon Mac（原生 + NDK `28.2`） | Mac 原生 ARM64 `smoke_test`（`86/86`）、`gta4_neon_override_test`、`arm64_tso_litmus_test`、`gta4_host --backend=metal --boot-verify-only` + Mac NDK `android35-clang -ffixed-x28 +nosve` 静态 ELF/ISA/Bionic/弱符号/`llvm-bolt` 与 APK 工具链就绪 | `smoke!=86`、TSO litmus 失败、`SVE/MOPS/CSSC>0`、`bionic_collisions>0`、`unresolved_weak_L_syms>0`、`orig!=120`、`fpcr_host_leak>0` | `l1_mac_native_ndk_report.json` |
| **`L2-Y700-Audit`** | 真机 `TB323FU`（Mac `"$ADB"` 单机，`~95 min`） | CLI 探针（`gta4_day1_probe` `60` 矩阵 + 双域 ACL）、**`y700VvlAudit`（Khronos GitHub Android `.so` + Sync 校验）**、**`S00..S35` 36 分片自动 ADB 机器人**、全量 `.g4vk` PSO 采集 | 真机 `vvl_error/sync>0`、`CreateImage_fail>0`、子矩形裁切、`SSIM<0.92 / PSNR<28dB`、任一 `scrThread` 失败/强推作弊、`Taxi Bug>0` | `l2_y700_audit_report.json` + 全量 `.g4vk` |
| **`L3-Y700-Perf`** | 真机 `TB323FU`（降温队列 + 11.2 节 SOP） | 拔线 1 Hz `Eco < 6.5W`、`Balanced < 7.0W`、`Bypass Turbo 90 FPS`（`|I_batt|<50mA`）、`VK_GOOGLE_display_timing` 呈现间隔、`AudioFocus`/`Noisy`、热恢复 `<20ms`、**4h 连续耐力压测** | 合成 `est_watts`、超档位功耗/温度上限、`60FPS P99>17.5ms/P99.9>25ms/max>34ms/jank>2/min`、`pso_misses>0`、`[VK_TILE_DEMOTE]>0`、`PSS>3.8GiB`、`PSS_slope>16MiB/hr`、`Vk_slope>8MiB/hr`、`crash_free<99.5%` | `l3_y700_signed_report.json` |

---

## 第 8 章：「超越商业上线水准 & 超越 PC 原版」六大技术突破工程实施方案（专为拯救者 Y700 五代定制）

在清零第 2 章全部 P0/P1 商业差距后，本方案进一步依托 **`TB323FU`（SM8850P Oryon 2+6 + Adreno 840 Vulkan 1.4 + 8.8" `3040×1904` 165Hz HDR 屏 + 双 `aw-haptic-hv` + Dolby Atmos + 双 USB-C 旁路供电）** 独有硬件红利，打造**全面超越 PC 原版与常规商业移植水准**的六大技术突破。

### 8.1 视觉突破：真 `Heap[2]` 三槽混合装包 + `Local-Read` 融合、外围 `FDM`、主机级+光照与 HDR10

1. **真 `Heap[2]`（`14.24 MiB`）三槽混合装包 + `VK_KHR_dynamic_rendering_local_read` 融合**：将瞬态 G-Buffer（`kTransientMask = 0x13`：{`GBR0`, `GBR1`, `GBR1_copy`}）严格缩至 `guest_w×guest_h`（`1520×952` 单槽 `5.52 MiB`，2 槽 `11.04 MiB` 进 `Heap[2]` + 1 槽留 `Type[9]`；`1702×1066` 优先放 1–2 槽）。仅当 **Phase 0 Spike 2** 证实驱动 `0x8034A01F` 暴露 `Type[10]` / `VK_QCOM_tile_shading` 时启用，否则干净回落 `Type[9]` + 外围 `FDM`；不论哪条路径均保持 `[VK_TILE_DEMOTE] == 0`。
2. **安全外围注视点 `FDM`**：在 Tier 0/1 几何、天空与植被通道默认启用外围 `2×1`/`2×2`（中心 `1×1` 保锐、UI/阴影全分辨率）的 `VK_EXT_fragment_density_map`（视驱情况联动 `VK_QCOM_fragment_density_map_offset`），零感知损失白赚 `12–18%` 片段填充率。
3. **主机级+（Console+）三部曲视觉增强**：融合 PC + Xbox 360 优势——体积阳光光束、修正偏移消除 **`star_junction_day` 主角面部竖向阴影条纹**的柔化级联阴影、FP32 水深/折射与高分环境立方体贴图、调优后的 TLAD 胶片噪点与 TBoGT 夜店多光源泛光。
4. **真 2-Pass `SGSR v2` + 可选 `HDR10`**：将 `g_sgsr2_mv_img` 与历史缓冲精确缩至 `guest_w×guest_h` 省下 `11–22 MiB`，补充动态车辆/NPC 物体运动矢量消除快甩拖影；利用 Y700 面板 `hdrCapabilities=[1,2,3]` / **`750 nit`** 峰值亮度提供可选 `HDR10` / `scRGB` 色调映射。
5. **全三部曲 `2,354+` 着色器预热清单**：打包发布经实测验证的 `.g4spv`（含 `443+` 变体）+ 全 `S00..S35` 采集的 `.g4vk` PSO 配方清单（强绑定 `driverVersion + pipelineCacheUUID[16]`），实现 8 核并行预编译且首入任意任务 **`pso_misses == 0`**。

### 8.2 帧率与能效突破：统一运行档位包络表（动态刷新率、真旁路校验与 `90 FPS` 主狂暴档）

> [!NOTE]
> **全项目唯一温度、功耗与刷新率契约**（与 [`y700_gates_v2.json`](../y700_gates_v2.json) 100% 同步；废弃 v1.1 中硬编码 `modeId=5/4/1`、未实测的 `5.2–6.2 W` 断言与不切实际的“城区稳 120 FPS”承诺）。

| 运行模式 | 触发与硬件校验条件 | 屏幕刷新策略（动态匹配 `3040×1904`） | CPU 调度与温控滞回 | 渲染与超分规格 | 量化验收目标（11.2 节 `25±1°C / 200 nits` SOP） |
| :--- | :--- | :---: | :--- | :--- | :--- |
| **电池节能档（`Eco`）** | 电池供电 / 手动 Eco | 动态匹配 **`60.00 Hz`** + `setFrameRate(FIXED_SOURCE)` | `ADPF` HintSession 主导 + 软 `0x3F` worker 隔离；`soc_c` 滞回 `75°C↑ / 70°C↓` | `SGSR v1`（`1520×952 → 3040×1904`）+ `Heap[2]`(条件)/`Type[9]` + `FDM` + `8× AF` + `ShadowQuality=1` + PGO/BOLT | 1 Hz 电量计均值 **`< 6.5 W`**（Spike 1 预案 `< 7.0 W`）、`60 FPS`、`P99 <= 17.5 ms`、`batt_c < 36.0°C`、`skin_c < 38.0°C`、`soc_c <= 78.0°C` |
| **均衡掌机档（`Balanced`）** | 默认插电 / `PLUGGED_SUPPLEMENTAL_DRAIN` | 动态匹配 **`60.00 Hz`**（或 `120 Hz 2:1` `display_timing`） | `ADPF` 3 线程动态调频；`soc_c` 滞回 `78°C↑ / 73°C↓` | `SGSR v2`（`1702×1066 → 3040×1904`）+ `FDM` + `16× AF` + `ShadowQuality=2` | **`< 7.0 W`** 稳态包络、`60 FPS`、`P99 <= 17.5 ms`、`batt_c < 37.5°C`、`skin_c < 40.0°C`、`soc_c <= 80.0°C` |
| **旁路狂暴档（`Bypass Turbo`）** | **须硬件实证 `BYPASS_ACTIVE`（`|I_batt| < 50 mA` 且放电 `< 0.25 W`）** | 主档动态匹配 **`90.00 Hz`**（**`120 Hz` 仅限室内/轻载上限**；若 DRS `<50%` 持续 `3s` 或热裕量 `<0.85` 自动阶梯降至 `60 Hz`） | `ADPF` 放宽预算，保留硬热滞回 `80°C↑ / 75°C↓` | `SGSR v2` + `16× AF` + `2048²` 软阴影 + `HDR10` 可选（**前置 `GAP-P1-17` 90Hz 物理验证**） | 主档 **`90 FPS`**（`P99 <= 12.5 ms`）、`batt_c < 36.0°C`、`skin_c < 41.0°C`、`soc_c <= 82.0°C` |

### 8.3 8.8 英寸平板交互突破：陀螺仪+Flick-Stick、轮盘、直按电话键盘与秒级剧集切换

1. **统一 `TouchProfile` + 陀螺仪 + Flick-Stick**：彻底打通 `gyroSensSeek`/`gyroMode` 与局内配置，新增右手快速甩视角 Flick-Stick + 200Hz 陀螺仪精瞄组合，射击体验比肩原生手柄大作。
2. **武器与 23 电台径向轮盘**：长按触发居中右拇指的半透明径向轮盘（直接复用 [`rage_font.cpp#L227-L251`](../../runtime/native_overrides/rage_font.cpp#L227-L251) 的全部 **23 个电台名**），一滑切枪/切歌。
3. **直按 `3×4` 手机数字键盘**：联动 `CPhoneInfo state=5` 自动弹出带 `0–9 * # 拨号/挂断` 的实体比例键盘，支持一键输入作弊码或拨通好友特殊能力。
4. **6 类小游戏智能触控模式**：针对保龄球（滑动抛球）、台球（双指蓄力）、飞镖（微调投掷）、高尔夫（节奏挥杆）、掰手腕（双指连点保护）与 TBoGT 夜店热舞（双侧节拍区）自动切换上下文手势。
5. **实体手柄无缝热切换与 22px 圆角安全区**：接入物理手柄瞬间自动隐藏虚拟按键并切至对应键位提示（覆盖全部 5 个 WTD）；拔除秒回触控。全部 HUD/触控控件遵守 `getRoundedCorner()` `>=28px` 安全内缩。
6. **启动器直选与自动秒级进程重启剧集切换器（`DEC-05 = B` 已锁定）**：在启动器与局内菜单提供 `IV <-> TLAD <-> TBoGT` 一键切换——点击后先原子落盘当前存档，再自动触发干净的进程重启并在 `~1.5–2s` 内直入目标剧集，确保 4 GiB 内存空间 **100% 清零、零跨剧集残留或泄漏隐患**。

### 8.4 音频与双 `aw-haptic-hv` HD 立体触感突破

1. **Dolby Atmos (`dap`) 空间音效与 `-1.0 dBTP` 真峰值净空**：为耳机玩家提供 OpenAL Soft `ALC_SOFT_HRTF` 开关；在 `dap` 总线前植入 `-1.0 dBTP` 软膝限幅器，确保 RPG 连爆与重机枪齐射清脆有力不泵浦、不削波。
2. **Independence FM 一键导入器**：基于 Android SAF（Storage Access Framework）提供目录选择与 `Music/GTA4_IFM` 快捷映射，玩家拖入 MP3/FLAC 即可在游戏第 20 号电台播放。
3. **真双 `aw-haptic-hv` 立体 HD 触感**：通过 `VibratorManager.getVibratorIds()` 分别绑定左/右线性马达，把 `XInputSetState(wLeftMotorSpeed, wRightMotorSpeed)` 与 `gta4_rumble_ctx_t`（`GUNFIRE`/`EXPLOSION`/`ENGINE_ROTOR`/`PHONE_RING`）映射到 `CombinedVibration.startParallel()`——左轮压路肩仅震左侧、右侧中弹仅震右侧，换弹与手机按键采用 crisp `PRIMITIVE_CLICK`/`THUD` 瞬态波形。

### 8.5 AOT 编译器与 Oryon 2+6 微架构突破

1. **ARMv9 `rcpc3`（`LDAPR`/`STLR`）x86-TSO 强固与 Top-150 RAGE + `scrThread` VM NEON 扩展**：先完成 `GAP-P0-13` 内存序审计与 litmus 门禁，再基于 [`host_pc/main.c#L60-L149`](../../host_pc/main.c#L60-L149) `SIGPROF` 剖析器在现有 `120 AOT + 5 CRT` 覆盖基础上扩展约 `30–50` 个最热点帧（核心突破：**`scrThread::Run` 字节码直通解释器**、Bullet 宽相/GJK、`grmGeometry` 蒙皮包围盒）。
2. **跨分块 Hot-ABI 寄存器直传**：对无取地址且定参（`__thiscall`/`__fastcall`/`__cdecl`）的叶子与热点函数生成影子 ABI，直接将 `eax/ecx/edx/ebx/esi/edi/xmm0..3` 映射至 AAPCS64 `x1..x6`/`v0..v3`，配合 `-ffixed-x28` 与 ThinLTO 促成跨分块内联。
3. **`simpleperf` 门控的 `128 KiB` `__ehdr_start` 相对偏移压缩 IC（`T1` / `RC-24` 修正）**：SM8850P Oryon 实为 **`192 KiB L1I + 96 KiB L1D`（每簇共享 `12 MiB L2`）**，因此必须先用 `simpleperf` 实测 `L1-dcache-load-misses` 确认 IC 表系瓶颈后再实施压缩（`16 B`/组、每 64 B 缓存行 4 组、相对 `__ehdr_start` 偏移兼容 BOLT `.text.cold` 拆分）。
4. **真机全三部曲 PGO + `llvm-bolt` 闭环**：直接激活 [`android/app/src/main/cpp/CMakeLists.txt#L50-L92`](../../android/app/src/main/cpp/CMakeLists.txt#L50-L92) 已预埋的编译/链接选项，用 Y700 实机 5 分钟混合剖面驱动 `llvm-bolt -reorder-blocks=ext-tsp -reorder-functions=hfsort+ -split-functions -icf=1`，**紧致对齐 Oryon `192 KiB` L1I 缓存行并强制归档未 strip `.so` 与 `build-id` 符号映射**。

### 8.6 开箱即用产品化突破

1. **三步 BYOG 引导向导**：选择游戏目录 → 一键轻量化 L0 校验（独立标示 IV / TLAD / TBoGT 就绪与 `MANAGE_EXTERNAL_STORAGE` 权限引导）→ 自动进入预热界面，全程 **`< 10 秒`** 无门槛上手。
2. **8 核 `< 3 秒` 并行 PSO 预热界面**：直观进度条与管线计数动画（预编缓存命中时瞬间进场，驱动 OTA 致 `pipelineCacheUUID` 失效后优雅提示重建时长）。
3. **外部防崩事务型存档保险柜**：以 **`<GameDir>/_y700_userdata/saves/`** 为规范化外部主库（卸载重装/换签不丢档），结合唯一 `.tmp` + `fsync` 4 步原子写、滚动 5 份 `.bak` 快照、一键导出 PC 兼容存档（`GTA4_SAVE_PORTABLE_RAW=1`）与损坏自检回滚。
4. **干净合规本地构建与崩溃符号化管线**：零硬编码私钥、`SVE_TOTAL == 0`、`THIRD_PARTY_NOTICES.md`、`sigaction` 原生崩溃面包屑转储 + `build-id` 符号归档。

---

---

## 第 11 章：工程风险登记册、功耗/温控标准测量规程（SOP）与 `v1.1 → v2.0` 评审闭环追踪矩阵

### 11.1 工程风险登记册（Risk Register `RISK-01..RISK-10`）

| 风险 ID | 风险描述 | 概率 | 影响 | 早期预警信号（关联 Spike / 门禁） | 降级与应急预案（Contingency Plan） |
| :--- | :--- | :---: | :---: | :--- | :--- |
| **`RISK-01`** | **电池 `Eco` 档硬件实测功耗无法压至 `< 6.5 W`**（此前全是合成功耗） | **中-高** | 高 | Phase 0 Spike 1 实测基准 `> 7.5 W` | 依次启用 `60Hz` 动态匹配 → `FDM` → `SGSR v1` `1398×876` → `PGO/BOLT`；若仍因面板/SoC 底噪略高，依决策放宽至 **`< 7.0 W`** 预案上限并记录热稳态时长 |
| **`RISK-02`** | **驱动 `0x8034A01F` 永久拒绝 `Type[10]`（`Heap[2]`）与 `tile_shading`** | **中-高** | 中 | Phase 0 Spike 2 返回 `type_ok=0` 或无扩展 | 依 `DEC-02` 干净回落 `Type[9]`（`LAZILY_ALLOCATED`）+ 默认外围 `FDM` 省带宽；保持 `[VK_TILE_DEMOTE] == 0` |
| **`RISK-03`** | **ARM64 弱内存序/自旋外提导致偶发死锁或踩踏** | **中** | **极高** | `L1-Mac` / 真机 litmus 失败或随机挂起 | 用 `GTA4_STRICT_TSO=1` 二分定位；将该函数/模块纳入 `LDAPR`/`STLR` 强序白名单并补回归用例 |
| **`RISK-04`** | **城区 `Bypass Turbo 90 FPS` 热裕量不足**（`14.5 ms` @ `46%` DRS） | **高** | 中 | Phase E 城区连续掉帧或 `soc_c > 80°C` | 触发自动阶梯回落（DRS `<50%` 持续 `3s` 或 `thermal_headroom < 0.85` → 降 `60 Hz`）；明确 `120 Hz` 仅限室内/轻载 |
| **`RISK-05`** | **`S00..S35` 分片因物理/交通随机性产生误报（已通过检查点架构消解）** | **低** | 中 | `L2-Y700-Audit` 出现重试通过 | 已废除模拟开车寻路 AI，改为 **154 存档空投检查点 + 固定相机/流式轨迹 + 内存传感器断言**；重试通过仍强制标 `FLAKY_QUARANTINE` 不静默掩盖 |
| **`RISK-06`** | **单台 Y700 `TB323FU` 真机成 `L2/L3` 唯一单点与吞吐瓶颈** | **中** | 中 | 排队等待降温耗时过长（`L2` 约 `95 min`） | 将逻辑/NEON/Metal/ELF/ISA 预验前置至 `L0-Mac` / `L1-Mac`；`L2/L3` 在夜间批跑并自动监控冷却至 `batt<=31°C / soc<=42°C` |
| **`RISK-07`** | **ZUI / 系统 OTA 更新导致驱动版本或 `modeId` 变更** | **中** | 中 | `pipelineCacheUUID` 变化或刷新率不匹配 | 动态刷新率查找消除 `modeId` 依赖；缓存头校验 UUID 失配即安全清空并显示重建进度条 |
| **`RISK-08`** | **换签卸载重装意外清空 `filesDir` 玩家存档** | **低** | **极高** | 未执行 `migrate_y700_userdata.sh` | 在 `build_apk.sh` 与文档强卡检查点；正式切换存档主库至 `<GameDir>/_y700_userdata/saves/` |
| **`RISK-09`** | **`DEC-04` 停用 `update/` 着色器与 `FusionFix` `.sco` 脚本失配** | **低-中** | 中 | `S00..S35` 特定手机/小游戏脚本异常 | 在 `GAP-P1-19` 逐一验证 `13+11+12` 个 `.sco`；若某脚本依赖 `.asi` 私有渲染特性，按需回退原版 `.sco` 或原生补接口 |
| **`RISK-10`** | **Android 16 `MANAGE_EXTERNAL_STORAGE` 权限被拒或 FUSE 退化** | **低** | 中 | `pread` 吞吐 `< 500 MB/s` 或打开失败 | 启动时做直读 I/O 探测与友好权限引导页，绝不退回高延迟 SAF 逐文件读取游戏包 |

### 11.2 Y700 真机功耗、温控与帧步调标准测量规程（SOP — Pure-Mac `"$ADB"` 执行）

每次 `Phase 0 Spike 1`、`Phase E` 与 `L3-Y700-Perf` 签收**必须从 Mac `bash` 执行 `source tools/android/_env.sh` 并使用 `"$ADB"`，严格遵循以下 7 步可复现规程**（任何偏离须写入报告 `sop_deviations[]`）：

1. **环境条件**：室温 **`24.0–26.0°C`**（基准 `25.0°C`），平放桌面无散热背夹遮挡，禁用手机保护壳，开启飞行模式（或关闭蓝牙/后台同步，记录 Wi-Fi 状态）。
2. **显示与音频**：关闭自动亮度，手动校准屏幕亮度至 **`200 nits`**（记录系统亮度百分比），扬声器音量 **`50%`**（或记录有线/蓝牙耳机负载）。
3. **冷启动降温门禁**：开始测试前必须静置等待 **`batt_c <= 31.0°C` 且 `soc_c <= 42.0°C`**（HIL 脚本自动轮询阻断，不达标不启动）。
4. **预热与采样窗口**：先运行目标场景 **`900 s`（15 分钟）** 达热稳态，再开启正式记录窗口 **`900 s`（15 分钟）**（另在 Phase F 执行 `4` 小时耐力压测，跳过前 `30 min` 预热取线性斜率）。
5. **电量计 1 Hz 采样与单位/极性校核**：每秒读取 `/sys/class/power_supply/battery/current_now` 与 `voltage_now`（**严禁静默退回 `CURRENT_AVERAGE`**），自动归一化 `µA`/`mA` 与放电正负号并断言合理区间 **`[0.5, 25.0] W`**；报告均值、中位数、95 分位及起止电量百分比交叉核验（`ΔmAh × V_avg / Δt` 偏差应 `< 10%`）。
6. **旁路供电校验**：插电测 `Bypass Turbo` 时同步记录 `current_now`；**仅当持续 60s `|I_batt| < 50 mA` 且放电 `< 0.25 W` 时标为 `BYPASS_ACTIVE`**，否则标为 `PLUGGED_SUPPLEMENTAL_DRAIN`（无效于 Turbo 认证）。
7. **帧步调采集**：从 `VK_GOOGLE_display_timing` 提取实际呈现间隔 `ΔactualPresentTime` 计算 `P99`、`P99.9`、`max`、`jank/min`（`>25 ms` @ 60Hz / `>18 ms` @ 90Hz）与连续掉帧次数，与 CPU 帧耗时分列记录。

### 11.3 `v1.1 → v2.0` 工程评审意见闭环追踪矩阵

| 评审意见章节 | 核心问题 | v2.0 闭环落点（章节 / GAP / JSON 键） | 状态 |
| :--- | :--- | :--- | :---: |
| **§一.1** | 无工期估算、负责人、关键路径 | 第 9.1–9.2 节（总 `65` 人日、4 类负责人、关键路径与前置依赖） | ✅ |
| **§一.2** | 无风险登记册与前置可行性验证 | 第 9.2 节 **Phase 0（3 项 Spike）** + 第 11.1 节 **`RISK-01..10`** | ✅ |
| **§一.3** | `Phase C/D` 与 `PGO/BOLT` 依赖倒置 | 第 9.1 节重绘 7 阶段 DAG（`C & D → E [PGO/BOLT + 最终功耗签收] → F`） | ✅ |
| **§一.4** | 无 SSOT、CI、WSL2 diff/`sim-kit` 失步 | **`GAP-P0-14`** + `Phase 0 WP-0.1` + `y700_gates_v2.json` | ✅ |
| **§一.5** | 失效 Windows 绝对盘符 `file://` 链接 | 全文 **`252` 条仓库链接转相对路径、`23` 条外部链接转环境变量（`0` 残留盘符链接）** | ✅ |
| **§二** | **漏掉 P0：x86-TSO → ARM64 弱内存序** | **`RC-23`** + **`GAP-P0-13`** + **3.2.1 节** + **`DEC-09`** + **`L1-ARM64`** | ✅ |
| **§三.1** | Oryon 缓存误写为 `192 KiB L1D / 128 KiB L1I` | **`RC-24`** + 文首/3.3/8.5 节统一修正为 **`192 KiB L1I + 96 KiB L1D` + `12 MiB L2`**（`simpleperf` 门控） | ✅ |
| **§三.2** | 16 KB 对齐不应定为 P0（`extractNativeLibs="true"`） | `RC-18` + `GAP-P0-07` **降级为 `GAP-P2-11`** + **`DEC-10`** | ✅ |
| **§三.3** | `Heap[2]` 3 槽容量误算及 `tile_shading` 未核实 | 4.3 节精确 3 槽预算表 + `VkTileMemoryRequirementsQCOM` 规范 + Spike 2 探测 | ✅ |
| **§三.4** | `FPCR` `AH\|FIZ\|NEP` 不可全局开启 | 3.2 节与 `GAP-P1-08` 强制**边界作用域保存/恢复**（`fpcr_host_leak == 0`） | ✅ |
| **§三.5** | 不要硬编码 `modeId=5/4/1` | 文首/5.4/8.2/`DEC-03` 全改为动态刷新率匹配 + `setFrameRate(FIXED_SOURCE)` | ✅ |
| **§三.6** | 旁路检测误判（`batt_w=3.940W`）与 120FPS 不现实 | **`RC-25`** + 5.4/8.2/11.2 节（`|I_batt| < 50 mA` + `Bypass Turbo` 主档回调 `90 FPS`） | ✅ |
| **§三.7** | CPU 硬绑核应让位于 `ADPF` | 5.4/8.2 节改为 **`ADPF` HintSession 主导 + 软 `0x3F` worker 隔离** | ✅ |
| **§三.8** | `DEC-01` 换签卸载丢存档 | **`RC-26`** + `GAP-P0-11` + 5.3 节 `migrate_y700_userdata.sh` 与外部存档保险库 | ✅ |
| **§四** | 门禁定义误报/不可测（P99、SOP、四象限、环境混淆、真机 VVL、4h 耐力） | **`docs/y700_gates_v2.json`** + 7.1–7.4 节 + **`y700VvlAudit` 真机同步校验** + **11.2 节 SOP** | ✅ |
| **§五.1–5** | 手写清单、中文/`CReplay`/`FusionFix`、90Hz 物理、机器人设计、`L1-ARM64` | **4.7–4.8 节** + **6.5 节** + **7.2.1 节** + **`GAP-P1-17/19`** + **`L1-ARM64`** | ✅ |
| **§六** | 崩溃收集、内存/`onTrimMemory`、存储 I/O、缓存 UUID、法务/许可证、就绪度公式 | **1.1 节公式** + **5.5 节** + **`GAP-P1-18`** + **`GAP-P2-12`** + 文首个人 BYOG 法务声明 | ✅ |
| **§七** | 文档内部不一致（121/120/119+3、4608/4512、`[VK_TILE_DEMOTE]`、SoC 温度阈值） | 1.1/3.3 统一覆盖口径；文首标注 `4608 OPP / 4512 实测步进`；4.3 澄清 `DEMOTE` 语义；8.2 统一三档温度表 | ✅ |

### 11.4 `v2.0 → v2.1` 纯 Mac + 真机 Y700 精简修订追踪矩阵

| 修订维度 | v2.0 原状 | v2.1 终态（`DEC-11`） | 同步落点 |
| :--- | :--- | :--- | :--- |
| **宿主与仿真架构** | Mac/Windows/WSL2 + Dozen + Lavapipe + `y700-sim-kit` + `qemu-aarch64` | **纯 Apple Silicon Mac (`Darwin arm64`) + 真实 `TB323FU`** | `DEC-11`, `y700_gates_v2.json` `2.1.0` |
| **活跃差距总数** | `13 P0 + 19 P1 + 11 P2 = 43` | **`12 P0 + 19 P1 + 11 P2 = 42`**（`GAP-P0-02` 废止，`GAP-P0-14` 重塑） | Ch 1.1, Ch 2.1, Ch 2.4 |
| **门禁层级** | 5 级（含 `L1-x64`、`L1-ARM64`、`L2` WSL2 并行） | **4 级（`L0-Mac → L1-Mac → L2-Y700-Audit → L3-Y700-Perf`）** | Ch 7, `y700_gates_v2.json` |
| **真机 VVL 验证层** | 未说明来源 | 明确 **NDK 28.2 不自带**，须从 Khronos GitHub Android `arm64-v8a` release 拉取 | `GAP-P0-01`, Ch 4.2, Phase 0 `M0.2.7` |
| **Mac `generated/chunks/` 实证** | 沿用旧 WSL2 断言 | **`256/256` 已含 `x28` 守卫、`120` `_orig`、`34,220` `GTA4_CALL_IC` `unique=4096` `max=0xFFF`** | `RC-13`, `GAP-P0-04`, Ch 3.1, Ch 3.3 |
| **Mac 脚本与 `_env.sh` 陷阱** | 未记录 | 显式标注 `_env.sh:179-180,191-199`（`ADB` 别名 + `zsh`）、`build_android_arm64.sh:32-33,158`、`build_apk.sh:290`、Bash 3.2 懒解析正则扫描 | `GAP-P0-14`, Ch 3.1, Phase 0 `M0.1/M0.2` |
| **Phase 0 里程碑标签** | `[OFFLINE-HOST]`/`[Y700-HIL]`/`[WSL2-LINUX]`/`[EXIT-GATE]`（45 项） | **`[MAC-HOST]`/`[Y700-DEVICE]`/`[EXIT-GATE]`（46 项，100% 1:1 双射）** | [`phases/PHASE0_实施方案与里程碑清单.md`](../phases/PHASE0_实施方案与里程碑清单.md) |
| **三部曲 154 份存档语料库** | 仅引用 `profile/SGTA410..414`（`5` 份旧通关档） | **接入外部 3 份 `.7z`（`154/154` TCE v57 校验、`0` 重复、`36/36` 前导映射、`SGTA400` 暂存、4 条在线分叉缺口）** | Ch 2.1 `GAP-P0-12`, Ch 6.1(3), Ch 7.2, `DEC-08`, `y700_gates_v2.json` `save_corpus`, Phase 0 `M0.1.8/M0.5.7/M0.7.9` |

---

> *文档定版（**v2.1 纯 Mac + 真机 Y700 精简版**，共 11 章，`11/11` 架构决策已锁定，机器可读门禁契约同步固化于 [`y700_gates_v2.json`](../y700_gates_v2.json) `schema_version: "2.1.0"`）。后续执行任何 Phase 0–F 提交须同步更新第 1.1/2 章台账并附带 L0–L3 实测 JSON 哈希。*
