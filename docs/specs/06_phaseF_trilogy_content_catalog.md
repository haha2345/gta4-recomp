# 专题 06（对应 Phase F）：《GTA IV：完整版》三部曲全磁盘资产对账与零遗漏任务/小游戏/电台内容总目录

> 所属总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | 玩家进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 6 章：【专项四】「全内容 100% 实证闭环」——《GTA IV：完整版》三部曲全磁盘资产精确对账与零遗漏可玩内容验证总目录

### 6.1 全磁盘资产精确对账（`Grand Theft Auto IV-TCE`（`$GTA4_GAME_DIR`））

#### （1）顶层目录与文件总数（`0` 遗漏）

| 目录 / 根文件 | 文件数 | 字节数（B） | 体积（GiB） | 关键构成备注 |
| :--- | ---: | ---: | ---: | :--- |
| `pc/` | `1,098` | `14,295,497,003` | `13.3137` | 音效 RPF `39` 个、地图、动画、贴图 `105` 个 `.wtd`、音频配置 `11` 文件（`2,787,798 B`） |
| `TLAD/` | `278` | `3,967,816,171` | `3.6953` | EP1 音效 RPF `3` 个、视频 `2` 个 `.bik`、地图、贴图 `25` 个 `.wtd`、音频配置 `7` 文件（`470,529 B`） |
| `TBoGT/` | `377` | `3,327,591,503` | `3.0991` | EP2 音效 RPF `3` 个、视频 `2` 个 `.bik`、地图、贴图 `52` 个 `.wtd`、音频配置 `8` 文件（`603,828 B`） |
| `common/` | `3,885` | `71,665,310` | `0.0667` | `data/`（`3,035` 文件，`42,806,148 B`）、`shaders/`（`612` `.fxc`）、`text/american.gxt` |
| `update/` | `134` | `121,127,154` | `0.1128` | `GTAIV.EFLC.FusionFix/`（`6` 文件，`95,117,312 B`）、`common/`（`110`）、`pc/`（`8`）、`TLAD/`（`5`）、`TBoGT/`（`5`） |
| `movies/` | `5` | `10,780,124` | `0.0100` | 本体 5 个电视/雪花 `.bik` 文件 |
| `test_saves/` | `7` | `9,605,362` | `0.0089` | `ControlMap.dat`、`ProfileSettings`、`SGTA410..SGTA414` |
| `plugins/` | `8` | `5,562,452` | `0.0052` | 3 个 `.asi`（`GTA4.CHS.asi`、`GTAIV.EFLC.FusionFix.asi`、`RP6.HandheldCore.asi`）、`.cfg`/`.ini`、`GTA4.CHS/{char_table.dat 14,072B, whm_table.dat 780,676B, custom_translations.json 1,574B}` |
| `tools/` | `142` | `195,370,302` | `0.1820` | 遗留 RP6 工具与日志 |
| `;` 与 `R=`（残留空目录） | `0` | `0` | `0.0000` | `;` 为空目录；`R=` 内仅含空路径 `R=/mnt`（只读审计未清理） |
| 根目录文件 | `22` | `268,037,441` | `0.2496` | `GTAIV.exe`（`$GTA4_GAME_DIR/GTAIV.exe`）（`28,225,536 B`）、`MiSans.zip`（`227,880,072 B`）、`MiSans_Latin.zip`（`3,480,193 B`）、DLL/EXE/BAT/日志 |
| **合计** | **`5,956`** | **`22,273,052,820`** | **`20.7434`** | **零漏算** |

#### （2）归档、脚本、贴图、着色器、视频、文本与测试存档核验

- **`.rpf`（`49` 个，`10,185,330,688 B`）**：**`4` 个 `RPF2`**（`pc/data/game.rpf`、`{,TLAD/,TBoGT/}pc/models/cdimages/playerped.rpf`）+ **`45` 个 `RPF3`**（全部位于 `*/pc/audio/sfx/`：IV `39` [`6,690,766,848 B`]、TLAD `3` [`1,851,123,712 B`]、TBoGT `3` [`1,617,235,968 B`]，含 **`27` 个 `radio_*.rpf`**）。**全部 `49/49` 的 `enc=0xFFFFFFFF`（AES 加密 TOC）**。*（`04_test_and_acceptance.md` 误称全部 49 个都是 `RPF3`。）*
- **`.img`（`260` 个，`10,174,423,040 B`，`0` 未对齐）**：**`10` 个未加密 IMG v3**（`magic=0xA94E2A52, ver=3`：`paths.img`×3、`common/data/cdimages/navgen_script.img` [1 项]、6 个 FusionFix IMG）与 **`250` 个 AES 加密 IMG v3**。
- **`script*.img` 与 `.sco`**：全部 **8** 个基础脚本包（`{,TLAD/,TBoGT/}common/data/cdimages/{script,script_network}.img` 及 `{,TLAD/}pc/data/cdimages/scripttxds.img`）均为 AES 加密（无密钥无法直接枚举内部 `.sco`）；仅 3 个未加密 FusionFix 覆写包可读出以下 `.sco` 列表：
  - `IV/GTAIV.FusionFix.img`（`23` 项，**`13 .sco`**）：`ambblkhawk`, `bell7`, `brucie2`, `finale2`, `gunlockup`, `gunlockupct`, `pool_game`, `puzzle`, `spcellphonecalling`, `spcellphonemain`, `spcellphonenetwork`, `spcellphonetutorial`, `tollbooth`。
  - `TLAD/TLAD.FusionFix.img`（`16` 项，**`11 .sco`**）：`air_hockey`, `ambblkhawk`, `gunlockup`, `gunlockupct`, `pool_game`, `pool_table`, `puzzle`, `spcellphonecalling`, `spcellphonemain`, `spcellphonenetwork`, `tollbooth`。
  - `TBOGT/TBOGT.FusionFix.img`（`59` 项，**`12 .sco`**）：`air_hockey`, `ambblkhawk`, `ambbusker`, `gunlockup`, `gunlockupct`, `manhat_heli_tours`, `pool_game`, `puzzle`, `spcellphonecalling`, `spcellphonemain`, `spcellphonenetwork`, `tollbooth`。
- **`.wtd`（`192` 个，`88,574,172 B`）**：**`192/192` 有效 `RSC05`（ver=8）且 zlib 解压 `len(raw)==v_size+p_size`**（`pc/textures` `105`、`TBoGT/pc/textures` `52`、`TLAD/pc/textures` `25`、`update/pc/textures` `7`、`update/TBoGT/pc/textures` `2`、`update/TLAD/pc/textures` `1`）。
- **`.fxc`（`715` 个，`27,284,316 B`）**：**`715/715` 合法 `b'rgxa'` 魔数**（`common/shaders/{win32_30,win32_30_atidx10,win32_30_low_ati,win32_30_nv6,win32_30_nv7,win32_30_nv8}` 各 `102` + `update/common/shaders/win32_30` `103`；SHA-1 精确去重见 4.5 节）。
- **`.bik`（`9` 个，`899,766,008 B`，全 `BIKi`）**：

| 文件路径 | 字节数 | 分辨率 | 帧数 | 帧率（FPS） | 时长（s） | 回归覆盖现状 |
| :--- | ---: | :---: | ---: | :---: | ---: | :---: |
| `movies/CNT.bik` | `2,247,960` | `360×240` | `623` | `30.00` | `20.8` | 仅基础检查 |
| `movies/burgershot_nosound.bik` | `1,649,320` | `256×192` | `951` | `30.00` | `31.7` | 仅基础检查 |
| `movies/static.bik` | `2,386,924` | `360×240` | `623` | `27.30` | `22.8` | 仅基础检查 |
| `movies/static_nosound.bik` | `2,247,960` | `360×240` | `623` | `30.00` | `20.8` | 仅基础检查 |
| `movies/weazel.bik` | `2,247,960` | `360×240` | `623` | `30.00` | `20.8` | 仅基础检查 |
| `TLAD/movies/CNTep1.bik` | `285,978,040` | `512×384` | `28,873` | `29.97` | `963.4` | 🔴 未测 |
| `TLAD/movies/weazelep1.bik` | `213,640,724` | `512×384` | `21,700` | `29.97` | `724.1` | 🔴 未测 |
| `TBoGT/movies/CNTep2.bik` | `206,300,852` | `512×384` | `21,079` | `29.97` | `703.3` | 🔴 未测 |
| `TBoGT/movies/weazelep2.bik` | `183,066,268` | `512×384` | `18,399` | `29.97` | `613.9` | 🔴 未测 |

  *4 部 EFLC 长时电视节目共 `889.0 MB`，占全部 Bink 体积的 **`98.8%`**，`run_trilogy_regression.py` 的 `R7` 路线完全遗漏。*
- **`.gxt`（共 `7` 个，非 6 个）**：`common/text/american.gxt`（`5,218,436 B`, 524 表 / 59,637 词条）、`update/common/text/american.gxt`（`2,978,172 B`, 524 / 59,634）、`TLAD/common/text/american.gxt`（`1,437,364 B`, 142 / 18,557）、`update/TLAD/common/text/american.gxt`（`820,620 B`, 142 / 18,557）、`TBoGT/common/text/american.gxt`（`1,812,252 B`, 163 / 23,911）、`update/TBoGT/common/text/american.gxt`（`995,460 B`, 163 / 23,910）及 **`update/common/text/americanFF.gxt`**（`1,972 B`, v4/16-bit/`TKEY` 头 / 0 `TABL` — FusionFix 覆写包，被 `verify_gta4_assets.py` 忽略）。
- **`test_saves/`（未加密 `SAVE` v`0x39=57`, `BLOCK` 块）精确指纹表**：

| 文件名 | 字节数 | SHA-256 前缀 | 所属剧集 | UTF-16LE@16（`SAVE@12`）真实标题 | 关键纠偏备注 |
| :--- | ---: | :---: | :---: | :--- | :--- |
| `ControlMap.dat` | `756` | `8581b109...` | — | 二进制键位映射 | 需纳入原子写保护 |
| `ProfileSettings` | `1,032` | `38000000...` | — | 二进制配置档案 | 需纳入原子写保护 |
| `SGTA410` | `1,982,878` | `a894f32bcce6` | **IV** | **`'主线剧情完成'`**（原始 `3b4ebf7e6752c5608c5b10620000`） | ✅ 非乱码 |
| `SGTA411` | `1,874,830` | `fa490c7f74a7` | **TLAD** | `'TLAD - TLAD Complete'` | ⚠️ `R2` 误标 `iv` |
| `SGTA412` | `1,977,934` | `de535bf609d2` | **IV** | `'Story Complete'` | `r3_heli`/`star_junction_day` 源 |
| `SGTA413` | `1,874,830` | `8ca49c215532` | **TLAD** | `'TLAD - «\x9d\x96\x95\x9c\x92 TLAD \x95\x8e\x90\x93\x9e¦\x93\x9b'` | ✅ **非重复**（与 `SGTA411` 仅同大小、不同哈希）；⚠️ `R4` 误标 `iv` |
| `SGTA414` | `1,893,102` | `cd5fdad10f36` | **TBoGT** | `'TBoGT - «½¶µ¼² TBoGT ½¾¼·²³»'` | ⚠️ `R5` 误标 `tlad`；`R6` 正确 |

#### （3）外部三部曲 154 份完整 `.7z` 存档语料库（`save_corpus`，`DEC-08` 托管，零入库 / 零进 APK）

本机 `${GTA4_SAVE_CORPUS_DIR:-..}` 现已齐备 3 份未加密 TCE v1.2.0.59 `SAVE` v57（`u32[0]==0x39`、`b"SAVE"@12`、`32` 段 `BLOCK` 链、`END\0`、`u32@(len-8)` 字节和校验 `delta==0`）完整存档归档，**原生由 macOS `/usr/bin/bsdtar` 零依赖读取（严禁使用 `7z` CLI，严禁将原始 `.7z` 或 `1.9 MB` 存档二进制提交入 git 或打入 APK）**：

| 剧集 | 归档文件名（精确字面量） | 条目范围 / 数量 | 单档大小 (B) / `unk8` | 100% 完成档 / SHA-256 前缀 / UTF-16LE 标题 | 相对 `profile/` 对比 | 说明文件与作者笔误 |
| :---: | :--- | :---: | :---: | :--- | :--- | :--- |
| **IV** | `GTA4全任务100%存档.7z` | `Backup/SGTA401..SGTA4102`（`102`） | `1,982,878` / `0xfe1f` | `SGTA4102` / `a894f32bcce6` / `'主线剧情完成'` | ✅ 与 `profile/SGTA410` **SHA-256 完全一致** | `使用说明.txt`、`存档说明.txt`（`76` 编号重复：`SGTA476` 卡车大盗、`SGTA477` `'Pegorino的威严'`） |
| **TLAD** | `GTA4失落与诅咒100%全任务存档.7z` | `TLAD-Backup/SGTA401..SGTA424`（`24`） | `1,879,774` / `0x996f` | `SGTA424` / `b699ad5a3719` / `'TLAD - TLAD完成'` | ⚠️ `0` 匹配（`profile/SGTA411,413` 为旧 pre-TCE `tail_len=20` 格式，语料大 **`+4,944 B`**） | `使用说明.txt`（复制笔误写“102号为100%”，实为 `SGTA424`）、`存档说明.txt` |
| **TBoGT** | `'GTA4夜生活之曲全金牌全任务100%存档 .7z'`（**`.7z` 前含尾随空格！**） | `TBoGT-Backup/SGTA401..SGTA428`（`28`） | `1,898,046` / `0xab47` | `SGTA428` / `1cc46cd9a0ea` / `'TBoGT - TBoGT完成'`（**100% + 全金牌 + 笼斗**） | ⚠️ `0` 匹配（`profile/SGTA414` 为旧 pre-TCE `tail_len=20` 格式，语料大 **`+4,944 B`**） | `使用说明.txt`、`全金牌要求.txt`（#18 误标为任务 3 实为 4）、`存档说明.txt`（`18` 编号重复：`SGTA418`/`SGTA419`） |

- **全量校验与主键规则**：`154/154` 存档均通过 `u32[0]==0x39`、`u32[4]==len(data)`、`b"SAVE"@12`、`32` 段 `BLOCK` 链、`END\0`、精确字节和 `dcsum==0`，**`0` 组重复 SHA-256**。因 `IV/SGTA492..4102`（`'主线剧情完成'`）、`TLAD/SGTA422..424`（`'TLAD - TLAD完成'`）、`TBoGT/SGTA426..428`（`'TBoGT - TBoGT完成'`）存在同名标题，索引清单主键强制为 **`(episode, slot, sha256)`**（严禁仅靠标题索引）。
- **前导存档铁律与 `★`/`★★★` 分支覆盖度**：每份存档 `SGTA4xx` 记录**完成任务 `xx` 之后的即时状态**，故任务分片必须加载目标任务**之前**的紧邻前导存档（无第 0 任务存档的开局使用 `CLEAN_NEW_GAME`：`S00` *The Cousins Bellic*、`S19` *Clean and Serene*、`S25` *I Luv LC*）。作者单周目选择为：IV 饶恕 Ivan（`★11`，前导 `IV/SGTA410`）、Cherise（`★37`，`IV/SGTA436`）、Clarence（`★48`，`IV/SGTA447`），杀 Playboy X（`★★★40/41`，`IV/SGTA440`），杀 Derrick（`★★★70`，`IV/SGTA469`），处决 Darko（`88`，`IV/SGTA487`），选 **Revenge**（`★★★89`，`IV/SGTA489` → `SGTA490..492`）；`★60` *Late Checkout*（`IV/SGTA459`）仅含非主线可选厨房击杀；TLAD 饶恕 Brian Jeremy（`★14`，`TLAD/SGTA413`）。以下 **4 条未预存分叉后分支**（已登记入 `y700_gates_v2.json` `save_corpus.uncovered_post_choice_branches`）必须从前导存档**在线实时分叉**：
  1. `Kill Dwayne`（Holland Play）— 自 `IV/SGTA440`（`'Holland死局...'`）实时分叉；
  2. `Kill Francis`（Blood Brothers）— 自 `IV/SGTA469`（`'死亡隧道'`）实时分叉；
  3. `Kill Brian Jeremy`（*Bad Standing*）— 自 `TLAD/SGTA413`（`'TLAD - 落暮'`）实时分叉；
  4. **`Deal finale ("finalea")`**（*If the Price is Right* → *A Revenger's Tragedy*）— 自 `IV/SGTA489`（`'最后一件事...'`）实时分叉。
- **16 槽位上限、`SGTA400` 暂存器与已核实代码陷阱**：
  - RAGE `L_01259670` 仅扫描 `SGTA400..SGTA414`（`SGTA415` 映射至槽 `0`），`SGTA416..SGTA4102` 不可直读。规划新增纯 Python 3 stdlib + `/usr/bin/bsdtar`（**argv 列表调用，禁用 `shell=True`**，字面量硬编码 `'GTA4夜生活之曲全金牌全任务100%存档 .7z'`）脚本 `tools/qa/index_trilogy_save_corpus.py`：生成 `docs/baselines/trilogy_save_corpus_manifest.json`，并在 `--stage`/`--stage-save` 时清空目标目录既有 `SGTA400..415`、提取目标存档至 `SGTA400`（mtime `+2s`）并自 `$GTA4_GAME_DIR/tools/test_saves/profile` 拷贝 `ControlMap.dat` 与 `ProfileSettings`（`CLEAN_NEW_GAME` 保留零 `SGTA4*` 文件）。
  - > [!WARNING]
    > **已核实的 4 处代码陷阱**：(1) [`MainActivity.kt#L2539-L2548`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2539-L2548) 收到 `load_save=off` 时打印 `"scene save missing: off"` 并省略 `GTA4_LOAD_SAVE`；(2) [`rage_fixes.cpp#L2079`](../../runtime/rage_fixes/rage_fixes.cpp#L2079) 的 `parse_load_save_slot("off")` 若被直接传入将落回 `-1`（自动续档！）；(3) [`MainActivity.kt#L2578-L2591`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2578-L2591) 将越界文件名重映射至 `SGTA400`（mtime `+2s`）时不清理陈旧 `SGTA400..414` 亦不拷贝 `ControlMap.dat`/`ProfileSettings`（由 [`rage_fixes.cpp#L2226-L2252`](../../runtime/rage_fixes/rage_fixes.cpp#L2226-L2252) 显式固定 `slot=0` 缓解）；(4) [`jni_bridge.cpp#L647-L660`](../../android/app/src/main/cpp/jni_bridge.cpp#L647-L660) 将 `stdout`/`stderr` 重定向至 logcat 标签 **`GTA4Native`**（非 `GTA4_Runtime`），自动载档实证日志为 `[rage_fixes] Direct save autoload: pinned slot=0 save_ep=<0|1|2> pushes=<N> at frame=#<F>`。

---

### 6.2 零遗漏三部曲全部主线任务目录与引擎风险矩阵

> 以下清单**完整枚举每一项命名主线任务**，零省略号、零合并隐藏。

#### （1）《GTA IV》本体全部主线任务（`23 + 14 + 36 + 18 = 91` 拆分 / `90` 合并；单周目因 Deal/Revenge 互斥为 `89` 拆分 / `88` 合并）

| # | 章节 | 英文官方任务名 | 分支 / 引擎风险标签 | 对应 `S00..S35` 分片 | 关键验证点 |
| :-: | :--- | :--- | :--- | :---: | :--- |
| 1 | Broker/Dukes | *The Cousins Bellic* | `[RISK: 首启过场/流式/载入切换]` | `S00` | `CLoadingScreens` + `"roman1"` 完成 |
| 2 | Broker/Dukes | *It's Your Call* | 常规主线 | `S00`–`S15` | 手机接听教学 + 驾车 AI |
| 3 | Broker/Dukes | *Three's a Crowd* | 常规主线 | `S00`–`S15` | 服装店室内触发 + 导航 |
| 4 | Broker/Dukes | *Bleed Out* | 常规主线 | `S00`–`S15` | 近战锁定与反击物理 |
| 5 | Broker/Dukes | *First Date* | 常规主线 | `S18` | 保龄球小游戏启动与结算（约会活动） |
| 6 | Broker/Dukes | *Easy Fare* | 常规主线 | `S01` | 甩警通缉圈与车辆受损 |
| 7 | Broker/Dukes | *Jamaican Heat* | 常规主线 | `S01` | 掩体射击教学 + 爆头判定 |
| 8 | Broker/Dukes | *Bull in a China Shop* | 常规主线 | `S01` | 玻璃破碎粒子与投掷物 |
| 9 | Broker/Dukes | *Hung Out to Dry* | 常规主线 | `S01` | 追车碰撞物理 |
| 10 | Broker/Dukes | *Clean Getaway* | `[RISK: 地铁/洗车场室内]` | `S01` | `CInteriorInst` 洗车场与地铁切换 |
| 11 | Broker/Dukes | *Ivan the Not So Terrible* | **`[CHOICE: 处决/饶恕 Ivan]`** | `S15` | 全局抉择位域写入与存档持久化 |
| 12 | Broker/Dukes | *Concrete Jungle* | 常规主线 | `S01` | 室内多 NPC 枪战 |
| 13 | Broker/Dukes | *Shadow* | 常规主线 | `S01` | 潜行尾随与破门室内 |
| 14 | Broker/Dukes | *Logging On* | `[RISK: Tw@ 浏览器 + whm_table.dat 光标]` | `S02` | `CWebBrowser` 渲染与中文词表命中 |
| 15 | Broker/Dukes | *Uncle Vlad* | 常规主线 | `S01` | 酒吧室内追逐 + 处决过场 |
| 16 | Broker/Dukes | *Crime and Punishment* | 常规主线 | `S03` | 警车切入与拦截 AI |
| 17 | Broker/Dukes | *Do You Have Protection?* | 常规主线 | `S01` | 室内目标交互 |
| 18 | Broker/Dukes | *Final Destination* | 常规主线 | `S06` | 高架地铁站追击 |
| 19 | Broker/Dukes | *No Love Lost* | 常规主线 | `S19` | 摩托高速追逐与转向 |
| 20 | Broker/Dukes | *Rigged to Blow* | 常规主线 | `S01` | 限时炸弹载具稳定性 |
| 21 | Broker/Dukes | *The Master and the Molotov* | 常规主线 | `S01` | Perestroika 室内 + 火焰粒子 |
| 22 | Broker/Dukes | *Russian Revolution* | 常规主线 | `S01` | 大规模仓库枪战 + 警车增援 |
| 23 | Broker/Dukes | *Roman's Sorrow* | `[RISK: Act I 结局火灾/Bohan 切换]` | `S01` | 安全屋火灾粒子 + 跨区流式 |
| 24 | Bohan/早期 Algonquin | *Search and Delete* | `[RISK: LCPD 警车电脑数据库]` | `S03` | `CPoliceComputer` 检索 UI |
| 25 | Bohan/早期 Algonquin | *Easy as Can Be* | 常规主线 | `S05` | 车辆脱困追逐 |
| 26 | Bohan/早期 Algonquin | *Out of the Closet* | `[RISK: Love-Meet 网页约会]` | `S04` | `CWebBrowser` DOM 交互与邮件 |
| 27 | Bohan/早期 Algonquin | *No. 1* | `[RISK: 高速竞速流式加载]` | `S05` | `pgStreamer` 高速无缺页 |
| 28 | Bohan/早期 Algonquin | *Escuela of the Streets* | 常规主线 | `S07` | 尾随车辆 + 仓库枪战 |
| 29 | Bohan/早期 Algonquin | *Street Sweeper* | 常规主线 | `S07` | 巷战 AI 寻路 |
| 30 | Bohan/早期 Algonquin | *The Puerto Rican Connection* | `[RISK: 高架地铁追逐]` | `S06` | `CTrain` 跟踪与高架流式 |
| 31 | Bohan/早期 Algonquin | *Luck of the Irish* | 常规主线 | `S07` | 狙击掩护视角与准星 |
| 32 | Bohan/早期 Algonquin | *Blow Your Cover* | `[RISK: 室内枪战 + 3★ 通缉]` | `S07` | 公寓楼道室内 + `CWanted==3` |
| 33 | Bohan/早期 Algonquin | *The Snow Storm* | `[RISK: 废弃医院室内 + 船只逃生]` | `S07`/`S13` | 医院室内 + `CBoat` 切换 |
| 34 | Bohan/早期 Algonquin | *Have a Heart* | 常规主线 | `S07` | 车内对话音频 + 后备箱状态 |
| 35 | Bohan/早期 Algonquin | *Deconstruction for Beginners* | 常规主线 | `S07` | 工地垂直多层狙击 |
| 36 | Bohan/早期 Algonquin | *Photo Shoot* | `[RISK: 3D 手机拍照 GetRenderTargetData]` | `S08` | 手机拍照输出非黑图像 |
| 37 | Bohan/早期 Algonquin | *Ruff Rider* | **`[CHOICE: 处决/饶恕 Cherise]`** | `S15` | 抉择位域与随机角色解锁条件 |
| 38 | Algonquin | *Undress to Kill* | 常规主线 | `S35` | 脱衣舞厅室内多目标 |
| 39 | Algonquin | *The Holland Play* | **`[CHOICE: Dwayne vs Playboy X]`** | `S15` | 抉择奖励（安全屋 vs 援兵能力） |
| 40 | Algonquin | *Call and Collect* | 常规主线 | `S08` | 手机呼叫识别目标 |
| 41 | Algonquin | *Final Interview (Pt. 1)* | 显式拆分（前半） | `S04` | 律所网页投递简历预约 |
| 42 | Algonquin | *Final Interview (Pt. 2)* | 显式拆分（后半） | `S04` | 律所室内暗杀与逃离 |
| 43 | Algonquin | *Holland Nights* | **`[CHOICE: 处决/饶恕 Clarence]`** | `S15` | 抉择位域与随机角色解锁条件 |
| 44 | Algonquin | *Lure* | `[RISK: 狙击镜击碎电视]` | `S10` | `CCamera` 开镜 + 电视破碎触发 |
| 45 | Algonquin | *Blood Brothers* | **`[CHOICE: Derrick vs Francis]`** | `S15` | 抉择分支与通缉消除能力 |
| 46 | Algonquin | *Undertaker* | 常规主线 | `S09` | 护送灵车高强度追战 |
| 47 | Algonquin | *Harboring a Grudge* | 常规主线 | `S09` | 港区集装箱枪战 + 炸车 |
| 48 | Algonquin | *Waste Not Want Knots* | 常规主线 | `S09` | 工厂室内 + 队友 AI |
| 49 | Algonquin | *Three Leaf Clover* | `[RISK: 自由银行室内 + 5★ 枪战/物理/内存峰值 + 地铁逃脱]` | `S09` | 堆/流式峰值 + **`0` Taxi Bug** |
| 50 | Algonquin | *Hostile Negotiation* | 常规主线 | `S09` | 废弃仓库救人质枪战 |
| 51 | Algonquin | *Wrong is Right* | 常规主线 | `S04` | 网页邮箱查阅与追车 |
| 52 | Algonquin | *Portrait of a Killer* | `[RISK: LCPD 警车照片检索]` | `S03` | `CPoliceComputer` 照片上传 |
| 53 | Algonquin | *Dust Off* | `[RISK: 直升机追逐]` | `S11` | `CHeli` 飞行追踪流式 |
| 54 | Algonquin | *Paper Trail* | `[RISK: 直升机驾驶/RPG 射击]` | `S11` | 陀螺仪辅瞄 + 空中火箭 |
| 55 | Algonquin | *Weekend at Florian's* | 常规主线 | `S09` | 车辆跟随 + 过场表情 |
| 56 | Algonquin | *Hating the Haters* | 常规主线 | `S09` | 公园追逐 + 摩托枪战 |
| 57 | Algonquin | *Union Drive* | 常规主线 | `S09` | 中央公园飙车撞击 |
| 58 | Algonquin | *Buoys Ahoy* | `[RISK: 船只物理/water.fx 水面着色]` | `S13` | `CBoat` 航行与 `water.fx` VTF |
| 59 | Algonquin | *A Long Way to Fall* | 常规主线 | `S12` | 公寓电梯与楼顶战斗 |
| 60 | Algonquin | *Taking in the Trash* | 常规主线 | `S09` | 垃圾车驾驶与后尾射击 |
| 61 | Algonquin | *Meltdown* | 常规主线 | `S09` | 时代广场周边高压追车 |
| 62 | Algonquin | *Museum Piece* | `[RISK: Libertonian 博物馆室内]` | `S12` | 大型博物馆室内光照与阴影 |
| 63 | Algonquin | *No Way on the Subway* | `[RISK: 地铁隧道]` | `S06` | 隧道暗光摩托追逐 |
| 64 | Algonquin | *Late Checkout* | `[RISK: 酒店室内/电梯]` | `S12` | 电梯 Z 坐标单调推进 |
| 65 | Algonquin | *Smackdown* | 常规主线 | `S03` | 警车拦截与汽车炸毁 |
| 66 | Algonquin | *Babysitting* | 常规主线 | `S13` | 海上快艇与火箭筒直升机 |
| 67 | Algonquin | *Tunnel of Death* | `[RISK: Booth 隧道 + RPG + 密集车流]` | `S14` | 隧道碰撞/爆炸/布娃娃峰值 |
| 68 | Algonquin | *Actions Speak Louder than Words* | 常规主线 | `S14` | 定时炸弹潜行安装 |
| 69 | Algonquin | *I Need Your Clothes Your Boots and Your Motorcycle* | 常规主线 | `S19` | 高速摩托追击与特技 |
| 70 | Algonquin | *I'll Take Her* | 常规主线 | `S04` | 网页购车 + 绑架方向盘争夺 |
| 71 | Algonquin | *Ransom* | `[RISK: 3D 手机拍照 GetRenderTargetData]` | `S08` | 手机拍照发彩信回传校验 |
| 72 | Algonquin | *She's a Keeper* | 常规主线 | `S09` | 绑架追车保护目标 |
| 73 | Algonquin | *Diamonds Are a Girl's Best Friend* | 常规主线 | `S09` | 港口多方枪战交换 |
| 74 | Alderney/双结局 | *Truck Hustle* | `[RISK: 卡车车顶布娃娃攀爬]` | `S14` | `fragInstNMGta` 车顶物理稳定 |
| 75 | Alderney/双结局 | *Catch the Wave* | 常规主线 | `S13` | 码头突袭与快艇追逐 |
| 76 | Alderney/双结局 | *Trespass* | 常规主线 | `S14` | 废弃工厂多层推进 |
| 77 | Alderney/双结局 | *To Live and Die in Alderney* | 常规主线 | `S14` | 街区伏击与隧道逃生 |
| 78 | Alderney/双结局 | *Pegorino's Pride* | 常规主线 | `S10` | 屋顶狙击掩护视角 |
| 79 | Alderney/双结局 | *Payback* | 常规主线 | `S14` | 餐馆外围高速追杀 |
| 80 | Alderney/双结局 | *Flatline* | 常规主线 | `S12` | 医院室内潜入拔管 |
| 81 | Alderney/双结局 | *Pest Control* | 常规主线 | `S14` | 车队伏击与多车爆炸 |
| 82 | Alderney/双结局 | *Entourage* | 常规主线 | `S14` | 护送伏击与警车突围 |
| 83 | Alderney/双结局 | *Dining Out* | 常规主线 | `S12` | 餐厅室内厨房枪战 |
| 84 | Alderney/双结局 | *Liquidize the Assets* | 常规主线 | `S14` | 炸毁多辆货车火焰粒子 |
| 85 | Alderney/双结局 | *That Special Someone* | **`[CHOICE: 处决/饶恕 Darko]`** | `S15` | 机场停机坪过场与抉择标志 |
| 86 | Alderney/双结局 | *One Last Thing* | **`[CHOICE: Deal 交易 vs Revenge 复仇]`** | `S15` | 双结局总分岔点存档校验 |
| 87 | Alderney/双结局 | *If the Price is Right* | `[DEAL 分支]` | `S15` | 港口交货突袭 |
| 88 | Alderney/双结局 | *A Dish Served Cold* | `[REVENGE 分支]` | `S15` | 货轮船舱刺杀 Dimitri |
| 89 | Alderney/双结局 | *Mr. and Mrs. Bellic* | 常规主线（双分支共经） | `S15` | 教堂婚礼过场分支差异 |
| 90 | Alderney/双结局 | *A Revenger's Tragedy* | `[DEAL 结局 — RISK: 快艇 + 60FPS 直升机登机连打 QTE]` | `S16` | `"finalea"` QTE 脉冲展宽达标 |
| 91 | Alderney/双结局 | *Out of Commission* | `[REVENGE 结局 — RISK: 越野摩托跳板 + 60FPS 直升机登机连打 QTE]` | `S16` | `"finaleb"` QTE 脉冲展宽达标 |

#### （2）《TLAD 失落与诅咒》全部主线任务（共 `22` 个）

| # | 英文官方任务名 | 引擎风险标签 | 对应 `S00..S35` 分片 | 关键验证点 |
| :-: | :--- | :--- | :---: | :--- |
| 1 | *Clean and Serene* | `[RISK: 60FPS 摩托编队转向 + 胶片噪点着色器]` | `S19` | `CBike` 侧滑角 + 噪点 FX |
| 2 | *Angels in America* | 常规主线 | `S20` | 摩托帮派追逐 |
| 3 | *It's War* | 常规主线 | `S20` | 多波次飞车党枪战 |
| 4 | *Action/Reaction* | `[RISK: 爆炸/布娃娃 + 俱乐部室内]` | `S20` | 爆炸粒子 + 俱乐部室内 |
| 5 | *Liberty City Choppers* | 常规主线 | `S20` | 偷车追逐 AI |
| 6 | *Bad Cop Drop* | `[RISK: 高速追逐 + 流式加载]` | `S20` | 高速跨区无缺页 |
| 7 | *Buyer's Market* | 常规主线 | `S20` | 废弃建筑突围 |
| 8 | *Politics* | 常规主线 | `S20` | 暗杀与车队拦截 |
| 9 | *Coming Down* | 常规主线 | `S20` | 公寓营救枪战 |
| 10 | *Off Route* | `[RISK: 囚车/地铁隧道]` | `S21` | 囚车驾驶与隧道光影 |
| 11 | *This Shit's Cursed* | 常规主线 | `S20` | 掩护射杀飞车党 |
| 12 | *Hit the Pipe* | 常规主线 | `S20` | 管炸弹（Pipe Bomb）投掷爆破 |
| 13 | *End of Chapter* | `[RISK: 大规模飞车党 AI + 60FPS 物理]` | `S20` | 群战 AI 与帧时间稳定 |
| 14 | *Bad Standing* | 常规主线 | `S20` | 追杀逃亡摩托 |
| 15 | *Heavy Toll* | 常规主线 | `S20` | 收费站多车爆破伏击 |
| 16 | *Marta Full of Grace* | 常规主线 | `S20` | 机场接应高速突围 |
| 17 | *Shifting Weight* | 常规主线 | `S20` | 后座霰弹枪掩护射击 |
| 18 | *Diamonds in the Rough* | 常规主线 | `S20` | 钻石交易突袭 |
| 19 | *Collector's Item* | 常规主线 | `S21` | Libertonian 博物馆前哨战 |
| 20 | *Was It Worth It?* | `[RISK: Libertonian 博物馆室内 + 枪战]` | `S21` | 博物馆室内光照与通缉逃离 |
| 21 | *Roman's Holiday* | 常规主线 | `S20` | 绑架过场与车内对话 |
| 22 | *Get Lost* | `[FINALE — RISK: Alderney 监狱突袭 + 重度爆炸 + 俱乐部火灾粒子]` | `S22` | 火焰粒子 + 结局字幕标志 |

#### （3）《TBoGT 夜生活之曲》全部主线任务（共 `26` 个 + 6 维重玩评分）

| # | 英文官方任务名 | 引擎风险标签 | 对应 `S00..S35` 分片 | 关键验证点 |
| :-: | :--- | :--- | :---: | :--- |
| 1 | *I Luv LC* | `[RISK: 首启过渡/夜店外景]` | `S25` | 剧集首启渲染与夜店霓虹 |
| 2 | *Practice Swing* | `[RISK: 高尔夫挥杆小游戏]` | `S25` | 高尔夫挥杆条与击球物理 |
| 3 | *Chinese Takeout* | 常规主线 | `S26` | 室内潜入与多楼层枪战 |
| 4 | *Momma's Boy* | `[RISK: L.C. Cage Fighters 地下笼斗]` | `S26` | 笼斗回合制与近战判定 |
| 5 | *Corner Kids* | 常规主线 | `S27` | 码头帮派伏击 |
| 6 | *Clocking Off* | 常规主线 | `S27` | 巷战掩护与撤离 |
| 7 | *Bang Bang* | `[RISK: 粘性炸弹投掷与多爆]` | `S27` | 粘弹附着与批量引爆 |
| 8 | *Blog This!...* | 常规主线 | `S29` | 驾驶威胁目标车内物理 |
| 9 | *Frosting on the Cake* | 常规主线 | `S27` | 钻戒交易 + 高压汽车追战 |
| 10 | *Boulevard Baby* | `[RISK: 夜店热舞节拍 + 香槟]` | `S26` | 热舞节奏同步与多光源泛光 |
| 11 | *...Blog This!* | `[RISK: 高空跳伞开伞]` | `S29` | `CParachute` 开伞与落地 |
| 12 | *Not So Fast* | 常规主线 | `S28` | 博物馆屋顶追逐 + 直升机 |
| 13 | *No. 3* | 常规主线 | `S27` | 隧道高速跑车竞速 |
| 14 | *Sexy Time* | `[RISK: Buzzard 武装直升机火箭/机枪]` | `S28` | `CHeli` 武器切换与海面爆炸 |
| 15 | *High Dive* | `[RISK: 摩天楼跳伞]` | `S29` | 高层塔楼室内 + 跳伞 |
| 16 | *Caught with Your Pants Down* | `[RISK: APC 装甲车火炮破坏]` | `S27` | `CTank` APC 火炮物理与通缉 |
| 17 | *Kibbutz Number One* | 常规主线 | `S28` | 港口突袭 + 快艇追逐 |
| 18 | *This Ain't Checkers* | `[RISK: 铁人三项跳伞/快艇/竞速切换]` | `S30` | 三段载具无缝衔接 |
| 19 | *Going Deep* | 常规主线 | `S27` | 地下车库粘弹埋伏 |
| 20 | *Dropping In* | `[RISK: 高楼跳伞]` | `S29` | 玻璃幕墙坠落 + 跳伞 |
| 21 | *In the Crosshairs* | 常规主线 | `S27` | 屋顶伏击与 AA-12 爆炸弹 |
| 22 | *For the Man Who Has Everything* | `[RISK: 地铁车顶附着战斗]` | `S28` | 列车车顶附着与直升机对抗 |
| 23 | *Ladies' Night* | 常规主线 | `S28` | 直升机低空跟踪 |
| 24 | *Ladies Half Price* | 常规主线 | `S28` | 港区码头多波次火拼 |
| 25 | *Party's Over* | 常规主线 | `S26` | 夜店室内最终围剿 |
| 26 | *Departure Time* | `[FINALE — RISK: 机场跑道流式 + 追击喷气客机 + 结局字幕]` | `S30` | 跑道流式 + 结局字幕标志 |

- **TBoGT 100% 任务重玩（Mission Replay）6 项评分维度**：① `Time`（耗时）；② `Player Damage`（玩家受损）；③ `Accuracy`（命中率）；④ `Headshots`（爆头数）；⑤ `Vehicle Damage`（载具受损）；⑥ `Mission-Specific Objectives`（任务专属目标）。

---

### 6.3 零遗漏支线、随机角色、女友/好友与能力、小游戏、场所、23 电台、武器、载具、区域与收集品总目录

#### （1）全部 `19` 名随机角色（`14 IV + 2 TLAD + 3 TBoGT`）

| # | 剧集 | 角色名 | 相遇次数 | 解锁前置 / 备注 | 对应分片 |
| :-: | :---: | :--- | :---: | :--- | :---: |
| 1 | IV | Brian Meech | `×3` | Broker/Dukes 早期主线 | `S17` |
| 2 | IV | Badman | `×1` | *Shadow* 后解锁 | `S17` |
| 3 | IV | Mel | `×1` | *Do You Have Protection?* 后解锁 | `S17` |
| 4 | IV | Ilyena Faustin | `×1` | *The Master and the Molotov* 后解锁 | `S17` |
| 5 | IV | Hossan Ramzy | `×1` | *The Puerto Rican Connection* 后解锁 | `S17` |
| 6 | IV | Sara | `×2` | Algonquin 南端夜间/日间 | `S17` |
| 7 | IV | Pathos | `×2` | Star Junction 附近 | `S17` |
| 8 | IV | Jeff Harlingford | `×3` | Algonquin 中部 | `S17` |
| 9 | IV | Cherise Glover | `×1` | **`[CHOICE]`** *Ruff Rider* 饶恕条件 | `S15`/`S17` |
| 10 | IV | Marnie Allen | `×2` | *Three Leaf Clover* 后解锁 | `S17` |
| 11 | IV | Eddie Low | `×2` | Alderney 夜间连环事件 | `S17` |
| 12 | IV | Ivan Bytchkov | `×1` | **`[CHOICE]`** *Ivan the Not So Terrible* 饶恕条件 | `S15`/`S17` |
| 13 | IV | Clarence Little | `×1` | **`[CHOICE]`** *Holland Nights* 饶恕条件 | `S15`/`S17` |
| 14 | IV | Gracie Ancelotti | `×1` | *Diamonds Are a Girl's Best Friend* 后解锁 | `S17` |
| 15 | TLAD | Dave Grossman | `×1` | TLAD 主线推进后解锁 | `S23` |
| 16 | TLAD | Malc | `×2` | TLAD 摩托护航事件 | `S23` |
| 17 | TBoGT | Arnaud | `×2` | TBoGT Algonquin | `S31` |
| 18 | TBoGT | Margot | `×2` | TBoGT 主线推进后解锁 | `S31` |
| 19 | TBoGT | Daisy Cash-Cooze | `×1` | TBoGT Alderney 街头 | `S31` |

#### （2）全部女友与好友及特殊能力（`5` IV 女友 + `5 IV / 2 TLAD / 2 TBoGT` 好友）

| 类型 | 剧集 | 姓名 | 网名 / 关联 | 解锁特殊能力 | 对应分片 |
| :--- | :---: | :--- | :--- | :--- | :---: |
| 女友 | IV | Michelle | 主线剧情 | 无（剧情角色 Karen） | `S18` |
| 女友 | IV | Kate McReary | Packie 妹妹 | 无（关系结局分支） | `S18` |
| 女友 | IV | Carmen Ortiz | `SoBoHoe` | **回复生命值**（电话呼叫） | `S18` |
| 女友 | IV | Kiki Jenkins | `LawChick` | **清除至多 `3★` 通缉** | `S18` |
| 女友 | IV | Alexandra Chilton | `Liberated Woman` | **服装店全品 `5 折`** | `S18` |
| 好友 | IV | Roman Bellic | 表哥 | **免费出租车接送** | `S18` |
| 好友 | IV | Little Jacob | 牙买加军火 | **移动军火货车折扣** | `S18` |
| 好友 | IV | Brucie Kibbutz | 健身狂 | **直升机接送** | `S18` |
| 好友 | IV | Packie McReary | 爱尔兰帮 | **汽车炸弹安装** | `S18` |
| 好友 | IV | Dwayne Forge | **`[CHOICE]`** 存活 | **2 名帮派小弟支援** | `S15`/`S18` |
| 好友 | TLAD | Terry Thorpe | 军火商 | **TLAD 移动军火货车** | `S23` |
| 好友 | TLAD | Clay Simons | 飞车党 | **摩托配送 + 帮派援兵** | `S23` |
| 好友 | TBoGT | Armando Torres | 军火商 | **TBoGT 移动军火货车** | `S31` |
| 好友 | TBoGT | Henrique Bardas | 载具商 | **载具配送 + 帮派援兵** | `S31` |

#### （3）全部开放世界差事、小游戏、娱乐与室内场所/商店

- **开放世界差事与挑战**：
  - IV：警用电脑 **`30`** 名通缉犯（Most Wanted）+ 治安维持（Current Crimes）；Little Jacob **`10`** 次送药；Brucie **`10`** 辆出口车 + **`9`** 场街头赛车；Stevie **`30`** 辆偷车短信；**`9`** 份暗杀合约。
  - TLAD：**`25+`** 帮派战（Gang Wars）、**`5`** 个 Stubbs 脏活、**`10`** 辆 Angus 偷车、**`12`** 场摩托竞速。
  - TBoGT：**`25`** 场毒品战（Drug Wars）、**`8`** 个夜店管理任务、**`15`** 处定点跳伞（Base Jumps）、**`3`** 场铁人三项（Triathlons）。
- **小游戏**：保龄球（Bowling）、台球（Pool）、飞镖（Darts）、街机 `QUB3D`、TLAD 空气曲棍球（Air Hockey）、TLAD 掰手腕（Arm Wrestling）、TLAD 高低牌（Hi-Lo Cards）、TBoGT 高尔夫（Golf）、TBoGT 拼酒香槟（Champagne）、TBoGT 夜店热舞（*Maisonette 9* / *Hercules*）及 VIP/保镖管理、L.C. Cage Fighters 地下笼斗。
- **演出/媒体/系统交互**：Split Sides 脱口秀（Ricky Gervais / Katt Williams）、Perestroika 歌舞厅、游戏内电视（`Weazel`/`CNT`/Burger Shot + EP1/EP2 `512×384` Bink 长片）、Tw@ 网吧（`100+` 网页、邮件、Love-Meet、AutoEroticar、ZiT 识曲）、3D 手机（拍照、拨号作弊码、日程、主题/铃声、离线多人菜单守卫）。
- **场所与商店**：脱衣舞俱乐部（*Honkers*、*Triangle Club*）、快餐/餐厅（*Burger Shot*、*Cluckin' Bell*、*69th Street Diner*、*Superstar Café*）、酒吧（*Comrades*、*Lucky Winkles*、*Steinway Beer Garden*、*Homebrew Café*）、服装店（*Russian Shop*、*Modo*、*Perseus*）、武器店（3 处地下军火店 + 移动军火货车）。

#### （4）全部 `23` 个可播放电台（核对 [`rage_font.cpp#L227-L251`](../../runtime/native_overrides/rage_font.cpp#L227-L251)）+ `4` 个支撑 RPF = `27` `radio_*.rpf`

| 编号 | 电台名称 | 类别 / 备注 | 对应分片 |
| :-: | :--- | :--- | :---: |
| 1 | The Beat 102.7 | 嘻哈 / Hip-Hop | `S33` |
| 2 | The Classics 104.1 | 经典嘻哈 | `S33` |
| 3 | Electro-Choc | 电子舞曲 | `S33` |
| 4 | Fusion FM | 融合爵士 | `S33` |
| 5 | IF99 - International Funk | 放克 | `S33` |
| 6 | JNR - Jazz Nation Radio 108.5 | 爵士 | `S33` |
| 7 | The Journey | 氛围 / 环境音乐 | `S33` |
| 8 | K109 The Studio | 迪斯科 | `S33` |
| 9 | L.C.H.C. - Liberty City Hardcore | 硬核朋克 / 金属 | `S33` |
| 10 | Liberty Rock Radio 97.8 | 经典摇滚 | `S33` |
| 11 | Massive B Soundsystem 96.9 | 舞厅雷鬼 | `S33` |
| 12 | PLR - Public Liberty Radio | 脱口秀 | `S33` |
| 13 | Radio Broker | 另类摇滚 | `S33` |
| 14 | San Juan Sounds | 拉丁 / 雷击顿 | `S33` |
| 15 | Tuff Gong Radio | 雷鬼 | `S33` |
| 16 | The Vibe 98.8 | R&B / 灵魂乐 | `S33` |
| 17 | Vladivostok FM | 东欧流行 / 电子 | `S33` |
| 18 | WKTT - We Know The Truth | 保守派脱口秀 | `S33` |
| 19 | Integrity 2.0 | Lazlow 脱口秀 | `S33` |
| 20 | Independence FM | **用户自定义音轨（SAF 导入）** | `S33` |
| 21 | Self-Actualization FM | EFLC 环境电子 | `S33` |
| 22 | Vice City FM | EFLC 80 年代流行 | `S33` |
| 23 | RamJam FM | EFLC 雷鬼 | `S33` |

*4 个支撑 RPF 归档（合计 `23 + 4 = 27` 个 `radio_*.rpf`）*：`radio_adverts`、`radio_news`、`radio_weather`、`radio_extratracks`。

#### （5）全三部曲完整武器库

| 武器类别 | IV 本体 | TLAD 新增 | TBoGT 新增 |
| :--- | :--- | :--- | :--- |
| **近战** | 徒手、棒球棍、匕首 | 台球杆（Pool Cue） | — |
| **手枪** | Glock 17、Desert Eagle（Combat Pistol） | Automatic 9mm | .44 Pistol |
| **冲锋枪** | Micro-SMG、MP5（SMG） | — | Assault SMG、Gold SMG |
| **霰弹枪** | Pump Shotgun、Combat Shotgun | Sawed-Off Shotgun、Assault Shotgun | AA-12（普通弹 + **爆炸弹**） |
| **突击步枪** | AK-47、M4（Carbine Rifle） | — | — |
| **狙击枪** | M40A1（Sniper Rifle）、PSG-1（Combat Sniper） | — | DSR-1（Advanced Sniper） |
| **重武器** | RPG | 榴弹发射器（Grenade Launcher） | 榴弹发射器、M249（Advanced MG） |
| **投掷 / 装备** | 手雷、燃烧瓶 | 土制管炸弹（Pipe Bomb） | 粘性炸弹（Sticky Bomb）、降落伞（Parachute） |

#### （6）世界区域、载具类别、天气与收集品

- **区域与主要室内**：Broker、Dukes、Bohan、Algonquin、Alderney、Colony/Happiness/Charge 岛；地铁系统、机场、医院、安全屋、Libertonian 博物馆、自由女神像心脏、自由银行。
- **载具类别**：汽车、摩托、快艇、直升机（含 Buzzard 武装直升机）、地铁乘坐、出租车乘客视角、APC 装甲车。
- **天气与通缉**：全套 24 小时时间周期与天气状态；6★ 通缉高压混乱与 Euphoria/Bullet 布娃娃及车体形变。
- **收集品**：IV 本体 **`200` 只飞鼠（Flying Rats）+ `50` 处飞车特技（Stunt Jumps）**；**TLAD 共享自由城同一套 `200` 只飞鼠与 `50` 处飞车特技（无独立 TLAD 收集品）**；TBoGT **`50` 只海鸥（Seagulls）**。

---

### 6.4 当前测试矩阵覆盖度诚实审计（`< 3%`）、工具盲区与 5 份过时 RP6 文档对账

- **覆盖率真相**：真机 Y700 基线 = **4 IV + 1 TLAD + `0` TBoGT**；WSL2 仿真矩阵 = **5 IV + 1 TLAD + `0` TBoGT**（`run_y700_multiscene.sh:180` 的 `r6_eflc` 从未运行）。`offline_trilogy_shim.c:966-1020` 仅支持 7 个定点 `GTA4_QA_SCENE` 传送点，零主线推进、零分支选择、零小游戏/电话/TV/电台切换/剧集热切换——真实可玩内容实证覆盖率 **`< 3%`**。
- **6 大 QA/资产工具盲区汇总**：
  1. 历史 `y700_parallel_runner.py#L306`（`$Y700_SIM_KIT/tools/y700_parallel_runner.py#L306`）, `#L403`（`$Y700_SIM_KIT/tools/y700_parallel_runner.py#L403`）（**已依 `DEC-11` 退役**）：仅判断 `rc == 0 and not timed_out`，忽略 `963` 行 VVL Error、`CreateImage_fail=3`、音频 underrun 与黑屏；5 个历史 Dozen 分片均跑在 `VK_INSTANCE_LAYERS=""`、`benchmark_txt_written: 0`、`rp6_sim: false` 下。
  2. `y700_compare_and_calibrate.py#L913`（`$Y700_SIM_KIT/tools/y700_compare_and_calibrate.py#L913`）：末尾无条件 **`return 0`**。
  3. [`run_all_local_gates.sh#L317-L357`](../../tools/qa/run_all_local_gates.sh#L317-L357)：硬编码 `18/18` 与 `"overall_passed": True`，并校验过期 `"ALL 84 SMOKE TESTS PASSED"`（[`smoke_test.c#L77-L79`](../../host_pc/smoke_test.c#L77-L79) 实际为 `85` 跨平台 / `86` Metal）。
  4. [`run_trilogy_regression.py#L61-L199`](../../tools/qa/run_trilogy_regression.py#L61-L199)：`L199` 引用不存在路径 `tools/test_saves/profile`；`R2`/`R4`/`R5` 三条路线存档错配；`--target host` 仅跑 `--boot-verify-only --headless`；`R7` 遗漏 4 部 EFLC `.bik`。
  5. [`run_y700_multiscene.sh#L172-L188`](../../tools/android/run_y700_multiscene.sh#L172-L188), [`#L489-L491`](../../tools/android/run_y700_multiscene.sh#L489-L491)：将 `r4_city` 误绑 TLAD 存档 `SGTA413`，且依赖盲点击 `adb shell input tap 1520 950` 与固定 `sleep`。
  6. [`verify_gta4_assets.py`](../../tools/asset_check/verify_gta4_assets.py)：忽略 `americanFF.gxt`、跳过 `250/260` 加密 IMG 与 `49/49` 加密 RPF 的 TOC、仅查 3 字节 `b"BIK"` 头、跳过 `715` `.fxc` 与 `26` 个音频配置 `.dat15/.dat16/.dat12`。
- **5 份过时 RP6 文档精确正则对账表（对 `Y700/TB323FU/SM8850/Adreno 840` 命中数全为 `0`）**：

| 文档 | `RP6\|Retroid`（忽略大小写） | 广义硬件正则（`RP6/SD8G2/Adreno 740/5.5 英寸/SM8550` 等） | 主要过时内容 |
| :--- | :---: | :---: | :--- |
| [`archive_rp6_legacy/IMPLEMENTATION_PLAN.md`](../archive_rp6_legacy/IMPLEMENTATION_PLAN.md) | **`31`** | `38` | 旧 `33,928` 函数 / `2,288,812` 指令 / `84` smoke（已归档） |
| [`archive_rp6_legacy/drafts/01_recomp_and_perf.md`](../archive_rp6_legacy/drafts/01_recomp_and_perf.md) | **`9`** | `7` | 旧 `33,928` / `2,288,812`（已归档） |
| [`archive_rp6_legacy/drafts/02_gfx_media_and_fixes.md`](../archive_rp6_legacy/drafts/02_gfx_media_and_fixes.md) | **`13`** | `23` | 旧 Adreno 740 / RP6 图形策略（已归档） |
| [`archive_rp6_legacy/drafts/03_rp6_55inch_ui_ux.md`](../archive_rp6_legacy/drafts/03_rp6_55inch_ui_ux.md) | **`43`** | `45` | RP6 5.5 英寸 `1080p` 交互方案（已归档） |
| [`archive_rp6_legacy/drafts/04_test_and_acceptance.md`](../archive_rp6_legacy/drafts/04_test_and_acceptance.md) | **`40`** | `33` | 旧 `84` smoke；误称全部 49 个 RPF 为 `RPF3`（已归档） |

### 6.5 数据驱动全内容目录提取器与遗漏子系统对账（`GAP-P2-10` / `GAP-P1-19`）

1. **从“手写清单”升级为“资产数据驱动提取”**：新增 `tools/qa/extract_trilogy_catalog.py`，在本地运行期使用 BYOG 密钥（**永不提交入库**）解析全部 `7` 个 `.gxt`、加密 `script*.img` 与 `CStats` 完成度枚举，输出 `trilogy_catalog.json` 作为 `S00..S35` 唯一核对基线；任务/收集品验收优先对比游戏内置统计页 `CStats::GetPercentageCompleted() == 100.0f`（含 `200` 飞鼠、`50` 特技、`50` 海鸥及全部好友/女友/差事计数）。
2. **补齐 v1.1 遗漏的子系统检查项**：
   - **原生中文化（`GTA4.CHS`）全链验证**：因 ARM64 无法加载 x86 `GTA4.CHS.asi`，确认全部文字走 [`rage_font.cpp#L883-L1267`](../../runtime/native_overrides/rage_font.cpp#L883-L1267) `gta4_font_load_chs_tables()` 原生直读 `whm_table.dat`（`780,676 B`）与 `custom_translations.json`；自动化校验全部 `7` 个 `.gxt`（含 `americanFF.gxt`）+ `whm_table.dat` 码点在 MiSans 图集中 **`0` 缺字/豆腐块**。
   - **PC 视频编辑器 / `CReplay`**：[`rage_hotspots_neon.cpp#L2793-L2845`](../../runtime/native_overrides/rage_hotspots_neon.cpp#L2793-L2845) 默认安全禁用后台录制（`0x01AF0EB8=0`, `0x01B86953=0`）以省内存/CPU；必须在 `S34` 确认进入暂停菜单对应页签时**不崩溃、提示清晰**（非目标：不移植后台回放视频编辑器）。
   - **暂停菜单全页签与设置持久化**：`S34` 增测 `Map`、`Brief`、`Stats`、`Controls`、`Audio`、`Display`、`Graphics`、`Game` 全 8 页签切换与修改后原子重启保留。
   - **全集作弊码（Phone Cheats）**：`S34` 经 `3×4` 手机拨号盘验证代表性生命/护甲/武器/天气/通缉/载具作弊码并确保无异常崩溃或存档标志误写。

---
