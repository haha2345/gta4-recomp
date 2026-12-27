# Phase 0 超细工程实施方案与全量里程碑防漏清单（v2.1 纯 Mac + 真机 Y700 精简版）

> [!IMPORTANT]
> **文档定位、基线锚点、`DEC-11` 架构简化与链接约定**
> - **上游总方案**：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md)（**v2.1 纯 Mac + 真机 Y700 精简版**）
> - **机器可读门禁契约**：[y700_gates_v2.json](../y700_gates_v2.json)（`schema_version: "2.1.0"`，`architecture_model: "pure_mac_plus_real_y700"`，`baseline_commit: 529148ed0a7e687129ebf5f524ab11f20057b4d4`，`docs_head: f8f64a1`）
> - **`DEC-11` 架构收敛宣言**：**彻底退役 Windows 编译、WSL2、Dozen、Lavapipe、`y700-sim-kit` 仿真器与 Linux `qemu-aarch64`**。100% 的静态重编译（Lift）、交叉编译、APK 打包、编排调度与自动化测试均从本机 **Apple Silicon Mac (`Darwin arm64`)** 直接面向 **真实 Lenovo Legion Y700 五代 (`TB323FU`)** 执行（辅以 Mac 原生 ARM64 `gta4_host --backend=metal` / 单测作快速离线预验证）。历史 WSL2 / `y700-sim-kit` 数据仅作历史溯源，**不再纳管任何仿真器代码**；仅将真实 `TB323FU` 基线指标提炼至 `docs/baselines/y700_real_7630def_baseline.json`。
> - **目标硬件**：Lenovo Legion Y700 Gen 5（`TB323FU`，`SM8850P` Oryon 2+6 `192 KiB L1I + 96 KiB L1D` / `12 MiB L2`，`Adreno (TM) 840` 驱动 `0x8034A01F`，Android 16 API 36，NDK `28.2.13676358`，出厂 4 KB 内核页 + `extractNativeLibs="true"`，**个人 BYOG 单机用途，严禁对外分发 lifted/编译产物**）。
> - **当前本地执行环境（Darwin arm64）**：Apple clang 17、`cmake` 4.5.1、`ninja` 1.13.2、`meson` 1.12.1、`pkg-config` 2.5.1、OpenJDK `17.0.18`、`python3` 3.13.15（纯 stdlib）、Android SDK（`android-36`、`build-tools/36.1.0`）、NDK `28.2.13676358`（`darwin-x86_64/bin` **含 `llvm-bolt` 92 MB，但无 `libVkLayer_khronos_validation.so`**，须由 Khronos GitHub Android `arm64-v8a` release 独立拉取）。
> - **Mac 关键环境陷阱（`source tools/android/_env.sh` + `"$ADB"`）**：`platform-tools/adb` 不在默认 `$PATH`；且当前 [tools/android/_env.sh](../../tools/android/_env.sh#L191-L199) 导出的是 `ADB_BIN` 而非 `ADB`（`M0.1.3` 修复并保护 `L179-180` 的 `zsh` 未引号通配符）。**所有 `[Y700-DEVICE]` 命令必须显式在 `bash` 中 `source tools/android/_env.sh` 并使用 `"$ADB"`**，严禁裸调 `adb`。
> - **可移植路径约定**（本文件位于 `docs/phases/`）：
>   - `docs/` 下文件使用 `../`（如 `../y700_gates_v2.json`）
>   - 仓库根目录文件使用 `../../`（如 `../../CMakeLists.txt`）
>   - 仓库外兄弟目录与设备路径统一使用环境变量：`$GTA4_GAME_DIR`、`$Y700_TABLET_PACK`、`$Y700_SIM_KIT`（仅历史只读来源）、`$Y700_GAME_DIR`、`${ANDROID_NDK_HOME}`（**零盘符绝对路径，零个人目录硬编码，零断链**）
>   - **待创建交付物**在文本中仅用反引号路径表示，不写成 Markdown 超链接，确保当前静态链接检查 **`0` 断链**。
> - **防重复 ID 说明**：全量机器可解析原子复选框 **`- [ ] M0.x.y [TAG] ...`** **仅在第 0.3 节出现一次**（共 **46 项**，与第 4.3 节 `phase0-registry` 严格 **1:1 双射**）；第 3 节使用 `### 3.x` 展开工程规格。

---

## 第 0 节：Phase 0 执行防漏 5 条铁律与全局里程碑进度总控看板

### 0.1 Phase 0 执行防漏 5 条铁律

1. **铁律一：纯 Mac + 真机三态隔离（Strict 3-Tag Separation）** — 仅允许 `[MAC-HOST]`、`[Y700-DEVICE]`、`[EXIT-GATE]` 三类标签，严禁在任何父里程碑 `M0.x` 内混编标签；彻底清零 `[OFFLINE-HOST]`、`[WSL2-LINUX]`、`[Y700-HIL]` 旧标签。
2. **铁律二：单框单责与 BSD/macOS 确定性验证（Atomic & Darwin-Safe Gate）** — 每个 `- [ ] M0.x.y` 仅对应 **1 个交付物**、**1 条确定性命令**（禁 `...` 占位符、禁 `|| true` 吞失败、禁个人路径硬编码、禁 Linux 专属工具如 `sha256sum`/`stat -c`/`readlink -f`/`nproc` 及 Bash 4+ `${var,,}`；一律用 `shasum -a 256`、`stat -f '%z'`、`sysctl -n hw.ncpu` 与显式 `bash`），**明确通过阈值**、**唯一证据文件回填槽**与**失败回滚步骤**。
3. **铁律三：零伪造遥测与零作弊（Zero Fake Watts & Zero Mission Cheats）** — 严禁用 `EstimateSm8850pBypassBoardWatts()` 合成公式 `est_watts` 或静默 `CURRENT_AVERAGE` 回退通过任何门禁；Spike 3A 严禁向 `scrThread` 局部变量、`0x02249B3Cu` 全局区或 `0x01B6923Cu`（`OnAMissionFlag`）执行任何写入。
4. **铁律四：证据不可变与防循环哈希（Immutable Evidence & Acyclic Sealing）** — 所有勾选为 `[x]` 的里程碑必须具备落盘证据文件，满足 `tools/qa/verify_phase0_completion.py` 的 JSON 断言与 `shasum -a 256` 校验；`sha256sums.txt` 显式排除自身与终审自输出 `phase0_audit_final.json`。
5. **铁律五：阶段边界收敛（Phase 0 Scope Discipline）** — Phase 0 只解决 **v2.1 SSOT、纯 Mac 工具链/环境修复、漂移登记与 3 项可行性 Spike**；实际 ARM64 构建/Lift 漂移修复留待 Phase B `WP-B1`，私钥轮换与旧脚本迁移留待 Phase A `WP-A1/A2`，避免范围蔓延与日间自阻塞。

### 0.2 父里程碑进度总控表（`M0.1`–`M0.8` — 共 `46` 项原子复选框）

| 父里程碑 | 环境标签 | 范围与对应总方案工作包 | 原子项数 | 当前状态 | 前置依赖 | 核心退出判据 |
| :---: | :---: | :--- | :---: | :---: | :---: | :--- |
| **`M0.1`** | `[MAC-HOST]` | v2.1 SSOT 基线/Tag、`_env.sh` `ADB` 别名与 `zsh` 守卫、真机基线提炼、根卫生、Mac 原生 ISA 脚本、漂移清单、**154 份三部曲存档语料索引**（`WP-0.1`, `GAP-P0-14`, `DEC-08`） | **8** | `✅ 8/8` | 无 | `v2.1-phase0-mac-base` tag 存在；`y700_real_7630def_baseline.json` 无仿真代码；`trilogy_save_corpus_manifest.json` `154/154` + `36` 分片映射 |
| **`M0.2`** | `[MAC-HOST]` | `L0-Mac`（含 Bash 4+ 正则/Linux-ism 审计）、`L1-Mac` 原生（`smoke_test` 86、`NEON`、`Metal boot`）+ NDK 静态 ELF + APK 就绪 + Khronos VVL 预检 + 降温包装 `--dry-run` | **8** | `✅ 8/8` | `M0.1` | `new_darwin_linuxism_hits==0`、`bash4_syntax_hits==0`、`tracked_new_secret_hits==0`；`smoke_test` 86/86；`SVE/MOPS/CSSC==0` |
| **`M0.3`** | `[MAC-HOST]` | Spike 1 遥测重标、禁静默 `CURRENT_AVERAGE`、共享分类器 + 单测、断电 JSONL 环日志、shell 采集脚本、`libgta4recomp.so` 编译校验（`WP-0.2`） | **6** | `✅ 6/6` | `M0.1.3`, `M0.1.6` | `est_watts=` 生效；共享分类器单测 0 警告全绿；`libgta4recomp.so` `SVE=0 MOPS=0 CSSC=0` |
| **`M0.4`** | `[MAC-HOST]` | Spike 2 `day1_y700_probe.cpp` 扩展（`VkDevice` + `tile_shading` + `60` 矩阵 + 3 槽实绑）与 NDK 编译校验（`WP-0.3`） | **2** | `✅ 2/2` | `M0.1.3`, `M0.1.6` | 全量结构体/CLI 就位；`gta4_day1_probe` `SVE=0 MOPS=0 CSSC=0` |
| **`M0.5`** | `[MAC-HOST]` | Spike 3A/3B VA 审计表、零锁 D3D9 遥测 + 4 flush 点 + `dxvk_env` 白名单、单测、零作弊 `roman1` 自动驾驶、macOS `--test-window` 双跑、**三部曲 TCE v57 存档 Mac 兼容性**（`WP-0.3`, `DEC-08`） | **7** | `✅ 7/7` | `M0.1`（`M0.5.7` 依赖 `M0.1.8`+`M0.2.4`） | `verified>=10` / `to_locate>=6`；`guest_mission_flag_writes==0`；双 JSON + `3/3` 剧集 `Direct save autoload` 落盘有效 |
| **`M0.6`** | `[MAC-HOST]` | 防漏自动审计器 `verify_phase0_completion.py`（纯 stdlib，`MAC-HOST\|Y700-DEVICE\|EXIT-GATE\|ALL`）、正/负单测与离线自检 | **3** | `✅ 3/3` | `M0.1` | `unittest` 全绿；`registry_bijection_ok==true`；`invalid_checked_count==0` |
| **`M0.7`** | `[Y700-DEVICE]` | `TB323FU` 真机全量在环验证（均经 `source tools/android/_env.sh` + `"$ADB"`）：降温门禁、双域 ACL、Spike 1 预武装就绪+免触控 65s 旁路跃迁（31m 拔线热稳态延期 `WP-E3`）、Spike 2 `60` 矩阵、Spike 3B/3A 真机、**三部曲 TCE v57 存档真机兼容性** | **9** | `✅ 9/9` | `M0.2`–`M0.5` + 真机连接（`M0.7.9` 依赖 `M0.1.8`+`M0.7.1`） | `PowerSopRingRecorder` 预武装与真旁路 65s 状态机实测；`60` 项 `Heap[2]` 矩阵与 `tile_shading` 定案；真机 D3D9/S00/`3/3` 剧集存档落盘 |
| **`M0.8`** | `[EXIT-GATE]` | 9 项关键决策与风险冻结、BSD `shasum -a 256` 非循环 `sha256sums.txt` 封装、`verify_phase0_completion.py --scope ALL --strict` 终审封板 | **3** | `✅ 3/3` | `M0.6` + `M0.7` | 9 决策键含 `evidence_sha256`；`0` 未勾项、`0` 哈希失配、`0` 断言失败 |
| **合计** | — | **`MAC-HOST`: 34 \| `Y700-DEVICE`: 9 \| `EXIT-GATE`: 3** | **46** | **`46/46 (100.0%)`** | — | **仅当 `M0.8.3` 返回退出码 `0` 方可进入 Phase A** |

### 0.3 全量原子里程碑复选框清单（机器可读单一事实源）

#### `M0.1` [MAC-HOST] — v2.1 SSOT 基线、`_env.sh` 修复、真机基线提炼与 Mac 仓库卫生

- [x] `M0.1.1` [MAC-HOST] 提交 v2.1 三份核心文档至 git SSOT — 交付物：`docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md`, `docs/y700_gates_v2.json`, `docs/phases/PHASE0_实施方案与里程碑清单.md` | 验证命令：`python3 -m json.tool docs/y700_gates_v2.json >/dev/null && test -z "$(git status --short docs/)"` | 通过阈值：exit `0`；JSON 合法、`schema_version == "2.1.0"` 且 `docs/` 无未提交更改 | 证据回填槽：`docs/phases/evidence/phase0/m0_1_1_ssot_commit.txt` | 回滚：`git reset --soft HEAD~1`
- [x] `M0.1.2` [MAC-HOST] 在 v2.1 SSOT 提交上打基线标签 `v2.1-phase0-mac-base` — 交付物：git ref `refs/tags/v2.1-phase0-mac-base` | 验证命令：`git rev-parse --verify refs/tags/v2.1-phase0-mac-base >/dev/null` | 通过阈值：exit `0`（缺 tag 时退出 `128`） | 证据回填槽：`docs/phases/evidence/phase0/m0_1_2_tag.txt` | 回滚：`git tag -d v2.1-phase0-mac-base`
- [x] `M0.1.3` [MAC-HOST] 修复 `tools/android/_env.sh`：保护 `L179-180`（`kotlin-compiler-*.jar`、`kotlin-stdlib-*.jar`）免受 `zsh` 未引号通配符报错，并导出 `ADB="${ADB:-$ADB_BIN}"`、`ADB_BIN`、`NDK_TOOLCHAIN_BIN`、`KOTLIN_COMPILER_JAR`、`KOTLIN_STDLIB_JAR`、`GTA4_ANDROID_API`、`GTA4_BUILD_TOOLS_VER` — 交付物：`tools/android/_env.sh` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; for v in ADB ADB_BIN NDK_TOOLCHAIN_BIN KOTLIN_COMPILER_JAR KOTLIN_STDLIB_JAR GTA4_ANDROID_API GTA4_BUILD_TOOLS_VER; do test -n "${!v}"; done; test -x "$ADB"' && zsh -c 'set -e; source tools/android/_env.sh; test -x "$ADB"'` | 通过阈值：exit `0`；`bash -u` 与 `zsh` 均干净加载、7 项环境变量均已导出且 `"$ADB"` 可执行 | 证据回填槽：`docs/phases/evidence/phase0/m0_1_3_env_sh_check.txt` | 回滚：`git checkout -- tools/android/_env.sh`
- [x] `M0.1.4` [MAC-HOST] 从 `$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/` 与 `$Y700_TABLET_PACK` 提炼纯真机 `TB323FU` 指标（含 Dec 24–25 `<=1920x1200` `type_ok=1` + `VK_QCOM_tile_shading=YES`、Dec 26 `7630def` `3040x1904` `type_ok=0` + `batt_w=3.940W` + `soc_c=94.6°C` 与 5 张真机 PNG `shasum -a 256` 摘要，**零仿真器代码拷贝**）至 `docs/baselines/y700_real_7630def_baseline.json` — 交付物：`docs/baselines/y700_real_7630def_baseline.json` | 验证命令：`python3 -c "import json; d=json.load(open('docs/baselines/y700_real_7630def_baseline.json')); exp={'y700_bench_iv':'5e9eaff0d2c8bc319ddd315fce20586e710f2b0856d8a008b01ad596a51fe52e','y700_r1_dock':'7436a27e08f19e976eb2e4e025c97d8b0ee6083fee7fc7331cd31f187948360a','y700_r2_rain':'832e5f9a98947b183d6f51f9c81b65bd1e229422a2f2520d7fdbfc4872763d7e','y700_r3_heli':'ea231273f118a72c4def7084eac0d04023827f26250cc4ddc27492bb7c6e1bb7','y700_star_junction_day':'40de0bf25e50f10a93802cd6b6315a1843fb54783cdc95c3f9a948d9646b283d'}; assert d['png_sha256']==exp and d['dec24_25_heap2_probe']['type_ok']==1 and d['dec24_25_heap2_probe']['vk_qcom_tile_shading_exposed'] is True and d['dec26_7630def_baseline']['type_ok']==0 and d['dec26_7630def_baseline']['star_junction_day_batt_w']==3.94"` | 通过阈值：exit `0`；双时段真实硬件数据与 5 条 PNG 摘要精确吻合 | 证据回填槽：`docs/baselines/y700_real_7630def_baseline.json` | 回滚：`git rm -f docs/baselines/y700_real_7630def_baseline.json`
- [x] `M0.1.5` [MAC-HOST] 清理根目录 7 个陈旧未跟踪 `.o`/`.log` 文件并更新 `.gitignore`（严禁忽略 `docs/phases/evidence/phase0/` 下 JSON/log/txt 证据） — 交付物：`.gitignore`（及删除 `dzn_check_d3d9.log`, `gta4_dxvk_selftest_d3d9.log`, `gta4_host_d3d9.log`, `null.o`, `rage_fixes.o`, `smoke_test_d3d9.log`, `vfs_hud_scaler.o`） | 验证命令：`test -z "$(find . -maxdepth 1 \( -name '*.o' -o -name '*.log' \))" && ! git check-ignore -q docs/phases/evidence/phase0/phase0_audit_final.json && ! git check-ignore -q docs/phases/evidence/phase0/m0_1_1_ssot_commit.txt` | 通过阈值：exit `0`；根目录 `0` 个 `.o`/`.log` 且证据目录未误忽略 | 证据回填槽：`docs/phases/evidence/phase0/m0_1_5_root_clean.txt` | 回滚：`git checkout -- .gitignore`
- [x] `M0.1.6` [MAC-HOST] 新增纯 Mac 原生 BSD 安全 ISA 审计脚本 `tools/qa/check_y700_arm64_isa.sh`（通过 `source tools/android/_env.sh` + `"$NDK_TOOLCHAIN_BIN/llvm-objdump"` 检查 `SVE=0 MOPS=0 CSSC=0`，零 `sha256sum`/`stat -c`/`nproc`） — 交付物：`tools/qa/check_y700_arm64_isa.sh` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; bash -n tools/qa/check_y700_arm64_isa.sh && ! grep -nE "sha256sum|stat -c|readlink -f|\bnproc\b" tools/qa/check_y700_arm64_isa.sh'` | 通过阈值：exit `0`；语法合法且零 Linux 专属 CLI | 证据回填槽：`docs/phases/evidence/phase0/m0_1_6_isa_script_check.txt` | 回滚：`git rm -f tools/qa/check_y700_arm64_isa.sh`
- [x] `M0.1.7` [MAC-HOST] 固化 Mac 构建/Lift 漂移与退役脚本清单 `docs/phases/phase0_mac_build_and_lift_drift.json`（涵盖 `gta4_lift.py` 缺 `0x012AC1E0`、IC 掩码 `0x0FFF` vs `cpu.h:137` `16384u` 与 `cpu.h:7` 旧注释、`build_lifted.sh`、`build_android_arm64.sh:32-33,158`、`build_apk.sh:290,480-482`、Bash 4+ `${1,,}`/`${libtype,,}`、NDK 缺 VVL `.so` 及 4 项退役脚本） — 交付物：`docs/phases/phase0_mac_build_and_lift_drift.json` | 验证命令：`python3 -c "import json; d=json.load(open('docs/phases/phase0_mac_build_and_lift_drift.json')); assert len(d['drift_items'])>=9 and len(d['retired_scripts'])>=4"` | 通过阈值：exit `0`；精确记录全部漂移（含 `file:line`）与退役脚本清单 | 证据回填槽：`docs/phases/phase0_mac_build_and_lift_drift.json` | 回滚：`git rm -f docs/phases/phase0_mac_build_and_lift_drift.json`
- [x] `M0.1.8` [MAC-HOST] 新增纯 Python 3 stdlib 存档语料索引/暂存脚本 `tools/qa/index_trilogy_save_corpus.py`（argv 列表调用 `/usr/bin/bsdtar -xOf`，禁用 `shell=True` 与 `7z` CLI，字面量保留 `'GTA4夜生活之曲全金牌全任务100%存档 .7z'` 尾随空格，原始 `.7z`/存档永不入 git/APK；须在 `gta4-recomp/` 根目录运行以使 `${GTA4_SAVE_CORPUS_DIR:-..}` 指向父目录）并生成 `docs/baselines/trilogy_save_corpus_manifest.json`（前置 `M0.1.1`） — 交付物：`tools/qa/index_trilogy_save_corpus.py`, `docs/baselines/trilogy_save_corpus_manifest.json` | 验证命令：`python3 -m py_compile tools/qa/index_trilogy_save_corpus.py && python3 tools/qa/index_trilogy_save_corpus.py --corpus-dir "${GTA4_SAVE_CORPUS_DIR:-..}" --out docs/baselines/trilogy_save_corpus_manifest.json && python3 -c "import json; d=json.load(open('docs/baselines/trilogy_save_corpus_manifest.json')); assert d['total_saves']==154 and d['integrity_ok']==154 and d['block_chain_ok']==154 and d['checksum_ok']==154 and d['duplicate_sha256_groups']==0 and len(d['shard_bindings'])==36"` | 通过阈值：exit `0`；`154/154` 有效（`32` `BLOCK`、`dcsum==0`）、`0` 重复 SHA-256、`36` 分片全映射（含 `S00`/`S19`/`S25` `CLEAN_NEW_GAME` 与 4 条在线分叉缺口） | 证据回填槽：`docs/baselines/trilogy_save_corpus_manifest.json` | 回滚：`git rm -f tools/qa/index_trilogy_save_corpus.py docs/baselines/trilogy_save_corpus_manifest.json`

#### `M0.2` [MAC-HOST] — `L0-Mac` 静态门禁与 `L1-Mac` 原生 + NDK 就绪校验

- [x] `M0.2.1` [MAC-HOST] 新增 `L0-Mac` 静态门禁脚本 `tools/qa/run_l0_ci.sh`（校验 `y700_gates_v2.json` `2.1.0`、强制 `tracked_new_secret_hits==0` 并将既有 `RC-17` 标 `WARN-PHASE-A-PENDING`、**使用显式正则 `\$\{[^}]*(,,|\^\^)\}|mapfile|readarray|declare -A` 检测 Bash 4+ 语法**、分离 `new_darwin_linuxism_hits==0` 与已知漂移 `WARN-PHASE-A-OR-B-PENDING`） — 交付物：`tools/qa/run_l0_ci.sh` | 验证命令：`bash -n tools/qa/run_l0_ci.sh && bash tools/qa/run_l0_ci.sh --json docs/phases/evidence/phase0/m0_2_1_l0_report.json` | 通过阈值：exit `0`；`gates_valid==true && tracked_new_secret_hits==0 && new_darwin_linuxism_hits==0 && bash4_new_hits==0` | 证据回填槽：`docs/phases/evidence/phase0/m0_2_1_l0_report.json` | 回滚：`git rm -f tools/qa/run_l0_ci.sh`
- [x] `M0.2.2` [MAC-HOST] 编译（`CMakeLists.txt:328` 当前未构建）并运行 Mac 原生 ARM64 `smoke_test`（Apple Metal 预期 `86` 项） — 交付物：`build/macos_host/smoke_test` 运行日志 | 验证命令：`cmake --build build/macos_host --target smoke_test -j && GTA4_HEADLESS_D3D9=1 ALSOFT_DRIVERS=null ./build/macos_host/smoke_test "$GTA4_GAME_DIR" | tee docs/phases/evidence/phase0/m0_2_2_macos_smoke.log && grep -q 'ALL 86 SMOKE TESTS PASSED' docs/phases/evidence/phase0/m0_2_2_macos_smoke.log` | 通过阈值：exit `0`；stdout 含 `ALL 86 SMOKE TESTS PASSED` | 证据回填槽：`docs/phases/evidence/phase0/m0_2_2_macos_smoke.log` | 回滚：`rm -f build/macos_host/smoke_test`
- [x] `M0.2.3` [MAC-HOST] 运行 Mac 原生 ARM64 `gta4_neon_override_test` 差分测试 — 交付物：`docs/phases/evidence/phase0/m0_2_3_neon_override.log` | 验证命令：`./build/macos_host/gta4_neon_override_test | tee docs/phases/evidence/phase0/m0_2_3_neon_override.log` | 通过阈值：exit `0`；`0` 覆盖失败 | 证据回填槽：`docs/phases/evidence/phase0/m0_2_3_neon_override.log` | 回滚：N/A（只读运行）
- [x] `M0.2.4` [MAC-HOST] 运行 Mac 原生 ARM64 `gta4_host --backend=metal --boot-verify-only --headless` PE 启动校验（声明不含 Bionic/`-ffixed-x28`/Vulkan） — 交付物：`docs/phases/evidence/phase0/m0_2_4_macos_boot_verify.log` | 验证命令：`GTA4_HEADLESS_D3D9=1 ALSOFT_DRIVERS=null ./build/macos_host/gta4_host --backend=metal --boot-verify-only --headless "$GTA4_GAME_DIR" | tee docs/phases/evidence/phase0/m0_2_4_macos_boot_verify.log` | 通过阈值：exit `0`；干净完成 PE 启动校验 | 证据回填槽：`docs/phases/evidence/phase0/m0_2_4_macos_boot_verify.log` | 回滚：N/A（只读运行）
- [x] `M0.2.5` [MAC-HOST] 新增并执行 `tools/qa/audit_android_arm64_elf.sh` 对 APK 内 `libgta4recomp.so` 调用 **`tools/qa/check_y700_arm64_isa.sh`** + `llvm-nm` 弱符号/Bionic 冲突静态审计 — 交付物：`tools/qa/audit_android_arm64_elf.sh`, `docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; bash -n tools/qa/audit_android_arm64_elf.sh && grep -q "tools/qa/check_y700_arm64_isa.sh" tools/qa/audit_android_arm64_elf.sh && bash tools/qa/audit_android_arm64_elf.sh build/android_arm64/gta4-recomp-y700.apk --json docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json'` | 通过阈值：exit `0`；`sve==0 && mops==0 && cssc==0 && bionic_collisions==0` | 证据回填槽：`docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json` | 回滚：`git rm -f tools/qa/audit_android_arm64_elf.sh`
- [x] `M0.2.6` [MAC-HOST] Mac APK 打包工具链就绪核查（经 `source tools/android/_env.sh` 导出变量 + `shutil.which` 核验 `aapt2`/`d8`/`zipalign`/`apksigner`/`android.jar`/`JAVA_HOME`/`KOTLIN_COMPILER_JAR`/`KOTLIN_STDLIB_JAR`/`llvm-bolt`/`libgta4_lifted_arm64.a`/`build/assets/*`） — 交付物：`docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; python3 -c "import json,os,pathlib,shutil; tools={k:shutil.which(k) for k in (\"aapt2\",\"d8\",\"zipalign\",\"apksigner\")}; android_jar=f\"{os.environ[\"ANDROID_SDK_ROOT\"]}/platforms/android-{os.environ[\"GTA4_ANDROID_API\"]}/android.jar\"; req_files=[android_jar,os.environ[\"KOTLIN_COMPILER_JAR\"],os.environ[\"KOTLIN_STDLIB_JAR\"],os.environ[\"NDK_TOOLCHAIN_BIN\"]+\"/llvm-bolt\",\"build/android_arm64/libgta4_lifted_arm64.a\",\"build/assets/rp6_buttons.pak\",\"build/assets/rp6_font_metrics.bin\",\"build/assets/rp6_fonts.pak\"]; miss=[k for k,v in tools.items() if not v]+[p for p in req_files if not p or not pathlib.Path(p).exists()]; d={\"ready\": len(miss)==0, \"java_home\": os.environ.get(\"JAVA_HOME\",\"\"), \"tools\": tools, \"android_jar\": android_jar, \"missing\": miss}; open(\"docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json\",\"w\").write(json.dumps(d,indent=2)); assert not miss, miss"'` | 通过阈值：exit `0`；`ready==true` 且 `missing==[]` | 证据回填槽：`docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json` | 回滚：`rm -f docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json`
- [x] `M0.2.7` [MAC-HOST] 新增 Khronos `Vulkan-ValidationLayers` Android `arm64-v8a` 官方外部拉取脚本并仅做离线 `--dry-run`（NDK 28.2 不自带 `libVkLayer_khronos_validation.so`，严禁在离线 `M0.2` 联网下载） — 交付物：`tools/android/fetch_khronos_vvl_android.sh` | 验证命令：`bash -n tools/android/fetch_khronos_vvl_android.sh && bash tools/android/fetch_khronos_vvl_android.sh --dry-run --json docs/phases/evidence/phase0/m0_2_7_vvl_fetch_dryrun.json` | 通过阈值：exit `0`；输出官方 GitHub Android `arm64-v8a` release URL/tag 与 `sha256` 校验槽且 `downloaded==false` | 证据回填槽：`docs/phases/evidence/phase0/m0_2_7_vvl_fetch_dryrun.json` | 回滚：`git rm -f tools/android/fetch_khronos_vvl_android.sh`
- [x] `M0.2.8` [MAC-HOST] 新增 `L2/L3` 降温门禁包装脚本 `tools/android/y700_hil_cooldown_wrapper.sh`（读取 `y700_gates_v2.json`，经 `source tools/android/_env.sh` + `"$ADB"` 调用）并通过 `--dry-run` — 交付物：`tools/android/y700_hil_cooldown_wrapper.sh` | 验证命令：`bash -n tools/android/y700_hil_cooldown_wrapper.sh && bash tools/android/y700_hil_cooldown_wrapper.sh --dry-run --gates docs/y700_gates_v2.json` | 通过阈值：exit `0`；输出 `batt_c_max=31.0 soc_c_max=42.0`（非 `--dry-run` 无设备必非零退出） | 证据回填槽：`docs/phases/evidence/phase0/m0_2_8_cooldown_dryrun.log` | 回滚：`git rm -f tools/android/y700_hil_cooldown_wrapper.sh`

#### `M0.3` [MAC-HOST] — Spike 1 真实功耗遥测、真旁路分类器与 SOP 预备

- [x] `M0.3.1` [MAC-HOST] 将 `[RP6_TELEM]` 中 `EstimateSm8850pBypassBoardWatts()` 输出从 `watts=` 重标为 `est_watts=` 并新增 `real_batt_w`/`watts_source`/`power_class` — 交付物：`android/app/src/main/cpp/jni_bridge.cpp` | 验证命令：`python3 -c "s=open('android/app/src/main/cpp/jni_bridge.cpp').read(); assert 'est_watts=%.3f' in s and 'real_batt_w=%.3f' in s and 'watts=%.3f bypass=' not in s"` | 通过阈值：exit `0`；`0` 处旧 `watts=%.3f bypass=` 格式串 | 证据回填槽：`docs/phases/evidence/phase0/m0_3_1_relabel.log` | 回滚：`git checkout -- android/app/src/main/cpp/jni_bridge.cpp`
- [x] `M0.3.2` [MAC-HOST] 移除 `MainActivity.kt` 中静默 `CURRENT_AVERAGE` 覆盖并经 `nativeUpdateBatteryTelemetry` 传递 `currentSource`/`sampleMonotonicNs`/`voltageAgeMs` — 交付物：`android/app/src/main/java/com/gta4recomp/MainActivity.kt`, `android/app/src/main/cpp/jni_bridge.cpp` | 验证命令：`python3 -c "s=open('android/app/src/main/java/com/gta4recomp/MainActivity.kt').read(); assert 'curUa = avg' not in s and 'voltageAgeMs' in s and 'currentSource' in s"` | 通过阈值：exit `0`；`CURRENT_AVERAGE` 绝不覆写 `curUa` 且携带新鲜度字段 | 证据回填槽：`docs/phases/evidence/phase0/m0_3_2_bm_source.log` | 回滚：`git checkout -- android/app/src/main/java/com/gta4recomp/MainActivity.kt android/app/src/main/cpp/jni_bridge.cpp`
- [x] `M0.3.3` [MAC-HOST] 抽离共享 `power_telemetry_classifier.{h,cpp}`（`uA/mA` + `uV/mV` + 放电符号归一化 + 60s `BYPASS_ACTIVE` 状态机）供 `jni_bridge.cpp` 与单测共用 — 交付物：`android/app/src/main/cpp/power_telemetry_classifier.{h,cpp}`, `android/app/src/main/cpp/CMakeLists.txt`, `tools/qa/test_power_classifier.cpp` | 验证命令：`clang++ -std=c++20 -O2 -Wall -Wextra -Werror android/app/src/main/cpp/power_telemetry_classifier.cpp tools/qa/test_power_classifier.cpp -Iandroid/app/src/main/cpp -o /tmp/test_pwr_cls && /tmp/test_pwr_cls` | 通过阈值：exit `0`；0 警告，覆盖 `0.317W/3.940W→PLUGGED_SUPPLEMENTAL_DRAIN`、`30mA/60s→BYPASS_ACTIVE`、`est→gate_valid=false`、`voltage_age_ms>5000` 标记 | 证据回填槽：`docs/phases/evidence/phase0/m0_3_3_classifier_test.log` | 回滚：`git checkout -- android/app/src/main/cpp/CMakeLists.txt android/app/src/main/cpp/jni_bridge.cpp && git rm -f android/app/src/main/cpp/power_telemetry_classifier.{h,cpp} tools/qa/test_power_classifier.cpp`
- [x] `M0.3.4` [MAC-HOST] 实现零锁 1 Hz 端侧 JSONL 环形记录器（`power_sop_*` Intent 预武装、`plugged==0` 稳态 3s 触发计时）与 Schema 校验脚本 — 交付物：`android/app/src/main/cpp/jni_bridge.cpp`, `android/app/src/main/java/com/gta4recomp/MainActivity.kt`, `tools/qa/validate_telemetry_schema.py` | 验证命令：`python3 tools/qa/validate_telemetry_schema.py --self-test --gates docs/y700_gates_v2.json` | 通过阈值：exit `0`；拒绝缺 `real_batt_w`/仅 `est_watts` 行，接受完整 `CURRENT_NOW` + `voltage_age_ms` 行 | 证据回填槽：`docs/phases/evidence/phase0/m0_3_4_jsonl_schema_selftest.json` | 回滚：`git checkout -- android/app/src/main/cpp/jni_bridge.cpp android/app/src/main/java/com/gta4recomp/MainActivity.kt && git rm -f tools/qa/validate_telemetry_schema.py`
- [x] `M0.3.5` [MAC-HOST] 新增 `tools/android/y700_power_sop_capture.sh`（Wi-Fi ADB `shell` 域 1 Hz sysfs 采样，经 `source tools/android/_env.sh` + `"$ADB"`，读取 `y700_gates_v2.json`）并通过 `--dry-run` — 交付物：`tools/android/y700_power_sop_capture.sh` | 验证命令：`bash -n tools/android/y700_power_sop_capture.sh && bash tools/android/y700_power_sop_capture.sh --dry-run --gates docs/y700_gates_v2.json` | 通过阈值：exit `0`；打印 `warmup_s=900 steady_s=900 batt_c_max=31.0 soc_c_max=42.0` | 证据回填槽：`docs/phases/evidence/phase0/m0_3_5_sop_script_dryrun.log` | 回滚：`git rm -f tools/android/y700_power_sop_capture.sh`
- [x] `M0.3.6` [MAC-HOST] 使用 Mac NDK 编译校验 `libgta4recomp.so`（含 `jni_bridge.cpp` + `power_telemetry_classifier.cpp`）并调用 **`tools/qa/check_y700_arm64_isa.sh`**（前置 `M0.1.3`, `M0.1.6`） — 交付物：`/tmp/gta4_p0_so_build/libgta4recomp.so` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; cmake -G Ninja -S android/app/src/main/cpp -B /tmp/gta4_p0_so_build -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_shared -DGTA4_LINK_RUNTIME=ON -DGTA4_LINK_LIFTED_ARCHIVE=ON -DGTA4_ENABLE_SDL2=ON -DGTA4_ENABLE_OPENAL=ON -DGTA4_ENABLE_DXVK_NATIVE=ON -DGTA4_ENABLE_FFMPEG=ON -DGTA4_ENABLE_ZLIB_NG=ON -DGTA4_ENABLE_THINLTO=OFF -DGTA4_ENABLE_BOLT=OFF -DGTA4_ENABLE_ADRENOTOOLS=OFF -DGTA4_ARM64_ISA_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4" && cmake --build /tmp/gta4_p0_so_build --target gta4recomp -j && bash tools/qa/check_y700_arm64_isa.sh /tmp/gta4_p0_so_build/libgta4recomp.so'` | 通过阈值：exit `0`；输出 `[PASS] libgta4recomp.so: SVE=0 MOPS=0 CSSC=0` | 证据回填槽：`docs/phases/evidence/phase0/m0_3_6_libgta4recomp_isa.log` | 回滚：`rm -rf /tmp/gta4_p0_so_build`

#### `M0.4` [MAC-HOST] — Spike 2 `day1_y700_probe.cpp` 扩展与 NDK 交叉编译

- [x] `M0.4.1` [MAC-HOST] 扩展 `tools/android/day1_y700_probe.cpp` 支持无头 `VkDevice`、`tile_memory_heap`/`tile_shading` 结构体、`4×5×3=60` 矩阵与 `3→2→1` 槽实绑测试及 `--tile-matrix-json` — 交付物：`tools/android/day1_y700_probe.cpp` | 验证命令：`python3 -c "s=open('tools/android/day1_y700_probe.cpp').read(); req=['VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM','VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_PROPERTIES_QCOM','VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM','--tile-matrix-json','vkAllocateMemory','vkBindImageMemory','VK_FORMAT_B10G11R11_UFLOAT_PACK32','VK_FORMAT_R16G16B16A16_SFLOAT']; missing=[k for k in req if k not in s]; assert not missing, missing"` | 通过阈值：exit `0`；全部必需扩展结构体、格式与 CLI 均已接线 | 证据回填槽：`docs/phases/evidence/phase0/m0_4_1_probe_src_check.log` | 回滚：`git checkout -- tools/android/day1_y700_probe.cpp`
- [x] `M0.4.2` [MAC-HOST] 使用 Mac NDK `android35-clang++`（`+nosve`）交叉编译 `gta4_day1_probe` 并调用 **`tools/qa/check_y700_arm64_isa.sh`**（前置 `M0.1.3`, `M0.1.6`） — 交付物：`build/android_arm64/gta4_day1_probe` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; mkdir -p build/android_arm64 && "$NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang++" -O2 -std=c++20 -Wall -Wextra -Werror -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 tools/android/day1_y700_probe.cpp -ldl -o build/android_arm64/gta4_day1_probe && bash tools/qa/check_y700_arm64_isa.sh build/android_arm64/gta4_day1_probe'` | 通过阈值：exit `0`；输出 `[PASS] gta4_day1_probe: SVE=0 MOPS=0 CSSC=0` | 证据回填槽：`docs/phases/evidence/phase0/m0_4_2_probe_isa.log` | 回滚：`rm -f build/android_arm64/gta4_day1_probe`

#### `M0.5` [MAC-HOST] — Spike 3A & 3B VA 审计、实现、单测与 macOS Metal 实跑

- [x] `M0.5.1` [MAC-HOST] 产出严格分离 `verified` 与 `to_locate` 的 `S00` `"roman1"` 客户机 VA 审计表 — 交付物：`docs/phases/phase0_s00_va_audit.json` | 验证命令：`python3 -m json.tool docs/phases/phase0_s00_va_audit.json >/dev/null && python3 -c "import json; d=json.load(open('docs/phases/phase0_s00_va_audit.json')); assert {'verified','to_locate'}.issubset(d) and len(d['verified'])>=10 and len(d['to_locate'])>=6"` | 通过阈值：exit `0`；`verified>=10` 且含 `source_file:line`，`to_locate>=6` 且含 `"status":"TO_LOCATE"` | 证据回填槽：`docs/phases/phase0_s00_va_audit.json` | 回滚：`git rm -f docs/phases/phase0_s00_va_audit.json`
- [x] `M0.5.2` [MAC-HOST] 实现零锁 `_Atomic uint64_t` D3D9 API 遥测（`d3d9_api_telem.h`、21 类 SB、21 类 Query、`Gamma`、CPU 遮挡、4 flush 点、`dxvk_env` 白名单） — 交付物：`runtime/d3d9_bridge/d3d9_api_telem.h`, `runtime/d3d9_bridge/d3d9_shim.c`, `runtime/d3d9_bridge/vulkan_adreno_ops.cpp`, `runtime/native_overrides/rage_vis_neon.cpp`, `host_pc/main.c`, `android/app/src/main/cpp/jni_bridge.cpp` | 验证命令：`cmake --build build/macos_host --target gta4_host -j && nm build/macos_host/gta4_host | grep -q gta4_d3d9_api_telem_dump_json && grep -q GTA4_D3D9_API_TELEM_JSON android/app/src/main/cpp/jni_bridge.cpp` | 通过阈值：exit `0`；符号导出且白名单包含 `GTA4_D3D9_API_TELEM_JSON` | 证据回填槽：`docs/phases/evidence/phase0/m0_5_2_build.log` | 回滚：`git checkout -- runtime/d3d9_bridge/d3d9_shim.c runtime/d3d9_bridge/vulkan_adreno_ops.cpp runtime/native_overrides/rage_vis_neon.cpp host_pc/main.c android/app/src/main/cpp/jni_bridge.cpp && git rm -f runtime/d3d9_bridge/d3d9_api_telem.h`
- [x] `M0.5.3` [MAC-HOST] 新增 CMake 注册单测 `tests/d3d9_api_telem_test.c` 验证 SB 掩码、Query/cap probe、`Gamma` 与零 selftest 污染 — 交付物：`tests/d3d9_api_telem_test.c`, `CMakeLists.txt` | 验证命令：`cmake --build build/macos_host --target d3d9_api_telem_test -j && ./build/macos_host/d3d9_api_telem_test` | 通过阈值：exit `0`；`0` 断言失败 | 证据回填槽：`docs/phases/evidence/phase0/m0_5_3_telem_unit.log` | 回滚：`git checkout -- CMakeLists.txt && git rm -f tests/d3d9_api_telem_test.c`
- [x] `M0.5.4` [MAC-HOST] 实现零作弊 `S00` `"roman1"` 自动驾驶原型 `runtime/qa/qa_autopilot.{h,c}`（仅虚拟 XInput + 运行时写守卫计数器） — 交付物：`runtime/qa/qa_autopilot.h`, `runtime/qa/qa_autopilot.c`, `CMakeLists.txt`, `host_pc/main.c` | 验证命令：`cmake --build build/macos_host --target gta4_host -j && ! grep -nE "(wr(8|16|32|64)|gta4_safe_wr|memcpy).*(01B6923C|02249B3C|025454DC|GTA4_VA_.*(MISSION|SCRIPT|GLOBAL)|scr_local|mission_passed)" runtime/qa/qa_autopilot.c` | 通过阈值：exit `0`；编译通过且静态反作弊扫描 `0` 命中 | 证据回填槽：`docs/phases/evidence/phase0/m0_5_4_autopilot_build.log` | 回滚：`git checkout -- CMakeLists.txt host_pc/main.c && git rm -f runtime/qa/qa_autopilot.h runtime/qa/qa_autopilot.c`
- [x] `M0.5.5` [MAC-HOST] 在 macOS 上用 `--backend=metal --test-window`（非 `--headless`）采集 Spike 3B D3D9 API 遥测 JSON — 交付物：`docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json` | 验证命令：`GTA4_HEADLESS_D3D9=0 GTA4_D3D9_API_TELEM_JSON=docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json GTA4_SKIP_INTRO=1 ./build/macos_host/gta4_host --backend=metal --test-window --episode=iv --max-frames 1800 --save-dir /tmp/gta4_p0_s3b_save --docs-dir /tmp/gta4_p0_s3b_docs --writable-dir /tmp/gta4_p0_s3b_rw "$GTA4_GAME_DIR" && python3 -c "import json; d=json.load(open('docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json')); assert d['frames']>=100 and 'stateblock' in d and 'gamma' in d and 'queries' in d and 'cpu_occluders' in d"` | 通过阈值：exit `0`；`frames>=100` 且四大遥测区块完整落盘 | 证据回填槽：`docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json` | 回滚：`rm -f docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json`
- [x] `M0.5.6` [MAC-HOST] 在 macOS 上用 `--backend=metal --test-window` 与空存档目录运行 Spike 3A `S00` `"roman1"` 原型 — 交付物：`docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json` | 验证命令：`GTA4_HEADLESS_D3D9=0 GTA4_QA_AUTOPILOT=roman1 GTA4_QA_AUTOPILOT_JSON=docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json GTA4_SKIP_INTRO=1 ./build/macos_host/gta4_host --backend=metal --test-window --episode=iv --save-dir /tmp/gta4_p0_s3a_save --docs-dir /tmp/gta4_p0_s3a_docs --writable-dir /tmp/gta4_p0_s3a_rw "$GTA4_GAME_DIR" && python3 -c "import json; d=json.load(open('docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json')); assert d['new_game_clean'] is True and d['guest_mission_flag_writes']==0 and d['roman1_seen_frame']>0"` | 通过阈值：exit `0`；干净 New Game、`guest_mission_flag_writes==0`、`roman1_seen_frame>0`（显式标 `waypoint_source`） | 证据回填槽：`docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json` | 回滚：`rm -f docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json`
- [x] `M0.5.7` [MAC-HOST] 暂存并在 Mac 原生 Metal `--test-window` 上验证三部曲 TCE v57 语料存档自动载入兼容性（`IV/SGTA4102` `save_ep=0`, `TLAD/SGTA424` `save_ep=1`, `TBoGT/SGTA428` `save_ep=2` → 独立目录 `SGTA400`；前置 `M0.1.8`, `M0.2.4`） — 交付物：`docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json` | 验证命令：`bash -c 'set -euo pipefail; test -n "${GTA4_GAME_DIR:-}" && test -d "$GTA4_GAME_DIR/tools/test_saves/profile"; for spec in iv:SGTA4102:0 tlad:SGTA424:1 tbogt:SGTA428:2; do IFS=: read -r ep slot ep_id <<< "$spec"; d="/tmp/gta4_p0_save_${ep}"; rm -rf "$d" && mkdir -p "$d"; python3 tools/qa/index_trilogy_save_corpus.py --corpus-dir "${GTA4_SAVE_CORPUS_DIR:-..}" --stage-save "${ep}:${slot}" --out-dir "$d" --profile-src "$GTA4_GAME_DIR/tools/test_saves/profile"; GTA4_HEADLESS_D3D9=0 GTA4_SKIP_INTRO=1 GTA4_LOAD_SAVE=SGTA400 ./build/macos_host/gta4_host --backend=metal --test-window --episode="$ep" --max-frames 480 --save-dir "$d" --docs-dir "/tmp/gta4_p0_docs_${ep}" --writable-dir "/tmp/gta4_p0_rw_${ep}" "$GTA4_GAME_DIR" > "/tmp/gta4_p0_save_${ep}.log" 2>&1; done; python3 -c "import json,pathlib,re; exp={\"iv\":0,\"tlad\":1,\"tbogt\":2}; res={}; [res.__setitem__(ep, {\"pinned\": bool(re.search(rf\"Direct save autoload: pinned slot=0 save_ep={eid}\\b\", t)), \"fatal\": bool(re.search(r\"SIGSEGV|SIGILL|SIGBUS|FATAL|Assertion failed\", t))}) for ep,eid in exp.items() for t in [pathlib.Path(f\"/tmp/gta4_p0_save_{ep}.log\").read_text(errors=\"replace\")]]; ok=all(v[\"pinned\"] and not v[\"fatal\"] for v in res.values()); pathlib.Path(\"docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json\").write_text(json.dumps({\"env\":\"macos_metal\",\"episodes\":res,\"pass\":ok},indent=2)); assert ok, res"'` | 通过阈值：exit `0`；`pass==true`（3/3 剧集均输出 `Direct save autoload: pinned slot=0 save_ep=<0|1|2>` 且 `0` 致命/断言失败） | 证据回填槽：`docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json` | 回滚：`rm -f docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json`

#### `M0.6` [MAC-HOST] — 防漏自动审计器 `verify_phase0_completion.py` 与自测

- [x] `M0.6.1` [MAC-HOST] 实现纯 Python stdlib 防漏自动审计脚本 `tools/qa/verify_phase0_completion.py`（仅支持 `MAC-HOST|Y700-DEVICE|EXIT-GATE|ALL` 与 `schema_version == "2.1.0"`） — 交付物：`tools/qa/verify_phase0_completion.py` | 验证命令：`python3 -m py_compile tools/qa/verify_phase0_completion.py && python3 tools/qa/verify_phase0_completion.py --help >/dev/null` | 通过阈值：exit `0`；零第三方 pip 依赖且支持 `MAC-HOST|Y700-DEVICE|EXIT-GATE|ALL` | 证据回填槽：`docs/phases/evidence/phase0/m0_6_1_py_compile.log` | 回滚：`git rm -f tools/qa/verify_phase0_completion.py`
- [x] `M0.6.2` [MAC-HOST] 新增 `tests/test_verify_phase0_completion.py` 覆盖退出码 `0/1/2/3` 正负例（缺文件/篡改 SHA/断言失败/双射失配/`--strict` 未勾/坏 JSON） — 交付物：`tests/test_verify_phase0_completion.py` | 验证命令：`python3 -m unittest tests/test_verify_phase0_completion.py -v` | 通过阈值：exit `0`；100% 用例 PASS | 证据回填槽：`docs/phases/evidence/phase0/m0_6_2_unittest.log` | 回滚：`git rm -f tests/test_verify_phase0_completion.py`
- [x] `M0.6.3` [MAC-HOST] 对本文档运行非严格离线审计验证 `1:1` 注册表双射与已勾项证据零错误 — 交付物：`docs/phases/evidence/phase0/phase0_audit_mac_host.json` | 验证命令：`python3 tools/qa/verify_phase0_completion.py --plan docs/phases/PHASE0_实施方案与里程碑清单.md --gates docs/y700_gates_v2.json --scope MAC-HOST --json-out docs/phases/evidence/phase0/phase0_audit_mac_host.json` | 通过阈值：exit `0`；`registry_bijection_ok==true && invalid_checked_count==0` | 证据回填槽：`docs/phases/evidence/phase0/phase0_audit_mac_host.json` | 回滚：`rm -f docs/phases/evidence/phase0/phase0_audit_mac_host.json`

#### `M0.7` [Y700-DEVICE] — `TB323FU` 真机在环验证（全部经 `source tools/android/_env.sh` + `"$ADB"`）

- [x] `M0.7.1` [Y700-DEVICE] 在线执行冷启动降温门禁校验（`ro.product.model==TB323FU`, `batt_c<=31.0`, `soc_c<=42.0`） — 交付物：`docs/phases/evidence/phase0/m0_7_1_cooldown_live.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" get-state >/dev/null && bash tools/android/y700_hil_cooldown_wrapper.sh --check-only --gates docs/y700_gates_v2.json --out docs/phases/evidence/phase0/m0_7_1_cooldown_live.json'` | 通过阈值：exit `0`；`TB323FU` 且 `batt_c<=31.0 && soc_c<=42.0` | 证据回填槽：`docs/phases/evidence/phase0/m0_7_1_cooldown_live.json` | 回滚：N/A（只读探针）
- [x] `M0.7.2` [Y700-DEVICE] 探测 ADB `shell`（uid 2000）对 `power_supply/{battery,usb}`、`kgsl-3d0/gpubusy` 与 `thermal_zone*` 的可读权限及放电符号 — 交付物：`docs/phases/evidence/phase0/m0_7_2_shell_sysfs_acl.txt` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" shell "for p in /sys/class/power_supply/battery/current_now /sys/class/power_supply/battery/voltage_now /sys/class/power_supply/battery/status /sys/class/power_supply/battery/temp /sys/class/power_supply/usb/online /sys/class/power_supply/usb/current_now /sys/class/power_supply/usb/voltage_now /sys/class/kgsl/kgsl-3d0/gpubusy; do if [ -r \"\$p\" ]; then printf \"OK %s=%s\n\" \"\$p\" \"\$(head -n1 \"\$p\")\"; else printf \"DENIED %s\n\" \"\$p\"; fi; done" | tee docs/phases/evidence/phase0/m0_7_2_shell_sysfs_acl.txt && test -s docs/phases/evidence/phase0/m0_7_2_shell_sysfs_acl.txt'` | 通过阈值：exit `0`；完整记录每节点 ACL、原始单位与未插电放电符号 | 证据回填槽：`docs/phases/evidence/phase0/m0_7_2_shell_sysfs_acl.txt` | 回滚：N/A（只读探针）
- [x] `M0.7.3` [Y700-DEVICE] 验证 `untrusted_app`（`com.gta4recomp`）实测遥测、`avc: denied` 拒绝记录、`CURRENT_NOW` 与 `voltage_age_ms` — 交付物：`docs/phases/evidence/phase0/m0_7_3_app_sysfs_acl.log` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" logcat -d -s GTA4JNI GTA4_Telemetry | grep -E "RP6_TELEM|avc:.*denied|SYSFS_ACL" | tee docs/phases/evidence/phase0/m0_7_3_app_sysfs_acl.log && grep -q "RP6_TELEM" docs/phases/evidence/phase0/m0_7_3_app_sysfs_acl.log'` | 通过阈值：exit `0`；明确记录应用域可读节点与 `current_source==CURRENT_NOW` | 证据回填槽：`docs/phases/evidence/phase0/m0_7_3_app_sysfs_acl.log` | 回滚：N/A（只读探针）
- [x] `M0.7.4` [Y700-DEVICE] 执行 Spike 1 端侧 1 Hz `PowerSopRingRecorder` 预武装与 `CURRENT_NOW` + `voltage_age_ms` 自动就绪验证（`方案A`：免人工双 USB-C 拔线，31 分钟断电热稳态实测正式延期至 Phase E `WP-E3`） — 交付物：`docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" get-state >/dev/null && test -n "${Y700_GAME_DIR:-}" && bash tools/android/y700_power_sop_capture.sh --mode eco_prearm_check --game-dir "$Y700_GAME_DIR" --out docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl --gates docs/y700_gates_v2.json && python3 tools/qa/validate_telemetry_schema.py --input docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl --mode eco_prearm_check --gates docs/y700_gates_v2.json'` | 通过阈值：exit `0`；`TB323FU` 端侧输出 `[POWER_SOP] Armed`（`warmup_s=900, capture_s=900, phase=ARMED_WAITING_UNPLUG`）、`>=5` 条 `100%` `CURRENT_NOW` 样本、`voltage_age_ms p95<=5000ms` 且显式标记 `DEFERRED_31MIN_UNPLUG_TO_PHASE_E_WP_E3`（零伪造 `est_watts`） | 证据回填槽：`docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl` | 回滚：`rm -f docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl`
- [x] `M0.7.5` [Y700-DEVICE] 执行 Spike 1 **插电免触控 65s** 1 Hz `PLUGGED_SUPPLEMENTAL_DRAIN` → `BYPASS_ACTIVE` 状态机跃迁自动验证（`方案A`：免人工开关旁路 UI，手动关/开旁路对照延期至 Phase E `WP-E3`） — 交付物：`docs/phases/evidence/phase0/spike1_bypass_check.jsonl` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" get-state >/dev/null && bash tools/android/y700_power_sop_capture.sh --mode bypass_check --auto-65s --out docs/phases/evidence/phase0/spike1_bypass_check.jsonl --gates docs/y700_gates_v2.json && python3 tools/qa/validate_telemetry_schema.py --input docs/phases/evidence/phase0/spike1_bypass_check.jsonl --mode bypass_check --gates docs/y700_gates_v2.json && python3 -c "import json; lines=[json.loads(x) for x in open(\"docs/phases/evidence/phase0/spike1_bypass_check.jsonl\") if x.strip()]; assert len(lines)>=65 and sum(1 for r in lines if r[\"power_class\"]==\"PLUGGED_SUPPLEMENTAL_DRAIN\")>=55 and sum(1 for r in lines if r[\"power_class\"]==\"BYPASS_ACTIVE\")>=1"'` | 通过阈值：exit `0`；`<60s` 窗口严格判 `PLUGGED_SUPPLEMENTAL_DRAIN`（`0` 提前误判），持续 `>=60s` 满足 `|I_batt|<50mA && discharge_w<0.25W` 后自动跃迁 `BYPASS_ACTIVE` | 证据回填槽：`docs/phases/evidence/phase0/spike1_bypass_check.jsonl` | 回滚：`rm -f docs/phases/evidence/phase0/spike1_bypass_check.jsonl`
- [x] `M0.7.6` [Y700-DEVICE] 推送并运行 `gta4_day1_probe --tile-matrix-json` 获取驱动 `0x8034A01F` 全量 `60` 配置矩阵与 `tile_shading` 能力 — 交付物：`docs/phases/evidence/phase0/spike2_tile_matrix.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" push build/android_arm64/gta4_day1_probe /data/local/tmp/gta4_day1_probe && "$ADB" shell "chmod +x /data/local/tmp/gta4_day1_probe && /data/local/tmp/gta4_day1_probe --tile-matrix-json /data/local/tmp/spike2_matrix.json" && "$ADB" pull /data/local/tmp/spike2_matrix.json docs/phases/evidence/phase0/spike2_tile_matrix.json && python3 -c "import json; d=json.load(open(\"docs/phases/evidence/phase0/spike2_tile_matrix.json\")); assert len(d[\"matrix\"])==60 and \"tile_shading_features\" in d and \"tile_memory_heap_properties\" in d"'` | 通过阈值：exit `0`；精确 `60` 项矩阵、`tile_shading`/`tile_memory_heap` 结构体齐全且含 `{0,1,4}` 实绑结果 | 证据回填槽：`docs/phases/evidence/phase0/spike2_tile_matrix.json` | 回滚：`bash -c 'source tools/android/_env.sh; "$ADB" shell rm -f /data/local/tmp/gta4_day1_probe /data/local/tmp/spike2_matrix.json'`
- [x] `M0.7.7` [Y700-DEVICE] 真机运行 Spike 3B D3D9 API 遥测（含 IV 典型玩法与暂停菜单亮度调节）并拉取 JSON — 交付物：`docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" shell am force-stop com.gta4recomp && "$ADB" shell am start -W -n com.gta4recomp/.MainActivity --es gameDir "$Y700_GAME_DIR" --es episode iv --es load_save off --ez skip_intro true --ez autoLaunch true --es dxvk_env "GTA4_MAX_RUN_SECS=120;GTA4_D3D9_API_TELEM_JSON=$Y700_GAME_DIR/_y700_userdata/telemetry/spike3b_y700_d3d9_telem.json" && sleep 135 && "$ADB" pull "$Y700_GAME_DIR/_y700_userdata/telemetry/spike3b_y700_d3d9_telem.json" docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json && python3 -c "import json; d=json.load(open(\"docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json\")); assert d[\"env\"]==\"y700_device\" and d[\"frames\"]>=300 and \"guest_requested_occlusion_query\" in d[\"queries\"]"'` | 通过阈值：exit `0`；`frames>=300` 且明确回答 `OCCLUSION`/`Gamma`/`StateBlock` 实际调用 | 证据回填槽：`docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json` | 回滚：`rm -f docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json`
- [x] `M0.7.8` [Y700-DEVICE] 真机运行 Spike 3A `S00` `"roman1"` 零作弊自动驾驶（隔离空档，零盲点屏幕）并拉取 JSON — 交付物：`docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" shell am force-stop com.gta4recomp && "$ADB" shell am start -W -n com.gta4recomp/.MainActivity --es gameDir "$Y700_GAME_DIR" --es episode iv --es load_save off --ez skip_intro true --ez autoLaunch true --es dxvk_env "GTA4_MAX_RUN_SECS=260;GTA4_QA_AUTOPILOT=roman1;GTA4_QA_AUTOPILOT_JSON=$Y700_GAME_DIR/_y700_userdata/telemetry/spike3a_y700_s00_roman1.json" && sleep 275 && "$ADB" pull "$Y700_GAME_DIR/_y700_userdata/telemetry/spike3a_y700_s00_roman1.json" docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json && python3 -c "import json; d=json.load(open(\"docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json\")); assert d[\"env\"]==\"y700_device\" and d[\"new_game_clean\"] is True and d[\"guest_mission_flag_writes\"]==0 and d[\"pass\"] is True"'` | 通过阈值：exit `0`；真机有机通关 `"roman1"` 且 `guest_mission_flag_writes==0` | 证据回填槽：`docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json` | 回滚：`rm -f docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json`
- [x] `M0.7.9` [Y700-DEVICE] 暂存并在真实 `TB323FU` 上经 `"$ADB"` 验证三部曲 TCE v57 语料存档自动载入兼容性（`IV/SGTA4102`, `TLAD/SGTA424`, `TBoGT/SGTA428` → `SGTA400`，实测验证 `+4,944 B` `TLAD`/`TBoGT` 格式；前置 `M0.1.8`, `M0.7.1`） — 交付物：`docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json` | 验证命令：`bash -c 'set -euo pipefail; source tools/android/_env.sh; "$ADB" get-state >/dev/null; test -n "${GTA4_GAME_DIR:-}" && test -d "$GTA4_GAME_DIR/tools/test_saves/profile"; trap '\''"$ADB" shell rm -f "$Y700_GAME_DIR/test_saves/SGTA400_iv" "$Y700_GAME_DIR/test_saves/SGTA400_tlad" "$Y700_GAME_DIR/test_saves/SGTA400_tbogt" || true'\'' EXIT; for spec in iv:SGTA4102:0 tlad:SGTA424:1 tbogt:SGTA428:2; do IFS=: read -r ep slot ep_id <<< "$spec"; d="/tmp/gta4_p0_y700_save_${ep}"; rm -rf "$d" && mkdir -p "$d"; python3 tools/qa/index_trilogy_save_corpus.py --corpus-dir "${GTA4_SAVE_CORPUS_DIR:-..}" --stage-save "${ep}:${slot}" --out-dir "$d" --profile-src "$GTA4_GAME_DIR/tools/test_saves/profile"; "$ADB" push "$d/SGTA400" "$Y700_GAME_DIR/test_saves/SGTA400_${ep}" >/dev/null; "$ADB" logcat -c; "$ADB" shell am force-stop com.gta4recomp; "$ADB" shell am start -W -n com.gta4recomp/.MainActivity --es gameDir "$Y700_GAME_DIR" --es episode "$ep" --es load_save "SGTA400_${ep}" --ez skip_intro true --ez autoLaunch true --es dxvk_env "GTA4_MAX_RUN_SECS=90"; sleep 105; "$ADB" logcat -d -s GTA4Native:I GTA4JNI:I DEBUG:F AndroidRuntime:E > "/tmp/gta4_p0_y700_save_${ep}.log"; done; python3 -c "import json,pathlib,re; exp={\"iv\":0,\"tlad\":1,\"tbogt\":2}; res={}; [res.__setitem__(ep, {\"pinned\": bool(re.search(rf\"Direct save autoload: pinned slot=0 save_ep={eid}\\b\", t)), \"fatal\": bool(re.search(r\"SIGSEGV|SIGILL|SIGBUS|FATAL|ANR in com\\.gta4recomp|Assertion failed\", t))}) for ep,eid in exp.items() for t in [pathlib.Path(f\"/tmp/gta4_p0_y700_save_{ep}.log\").read_text(errors=\"replace\")]]; ok=all(v[\"pinned\"] and not v[\"fatal\"] for v in res.values()); pathlib.Path(\"docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json\").write_text(json.dumps({\"env\":\"y700_device\",\"episodes\":res,\"pass\":ok},indent=2)); assert ok, res"'` | 通过阈值：exit `0`；`pass==true`（3/3 剧集均在 `GTA4Native` 输出 `Direct save autoload: pinned slot=0 save_ep=<0|1|2>` 且 `0` `SIGSEGV|SIGILL|SIGBUS|FATAL|ANR|Assertion failed`） | 证据回填槽：`docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json` | 回滚：`bash -c 'source tools/android/_env.sh; "$ADB" shell rm -f "$Y700_GAME_DIR/test_saves/SGTA400_iv" "$Y700_GAME_DIR/test_saves/SGTA400_tlad" "$Y700_GAME_DIR/test_saves/SGTA400_tbogt"'`

#### `M0.8` [EXIT-GATE] — 决策冻结、BSD `shasum -a 256` 非循环封存与终审放行

- [x] `M0.8.1` [EXIT-GATE] 冻结全部 9 项 Phase 0 决策与风险状态至 `phase0_decision_log.json`（每项绑定 `evidence_sha256`） — 交付物：`docs/phases/evidence/phase0/phase0_decision_log.json` | 验证命令：`python3 -c "import json; d=json.load(open('docs/phases/evidence/phase0/phase0_decision_log.json')); req={'heap2_tile_memory_active','vk_qcom_tile_shading_active','occlusion_query_issued_positive','gamma_ramp_lut_active','eco_watts_target','bypass_active_verified','gates_v2_ssot_locked','s00_bot_flaky_risk_status','single_device_hil_cooldown_verified'}; assert req.issubset(d['decisions']) and all(len(d['decisions'][k].get('evidence_sha256',''))==64 for k in req)"` | 通过阈值：exit `0`；9 键齐备且均附 64 位 SHA-256 证据摘要 | 证据回填槽：`docs/phases/evidence/phase0/phase0_decision_log.json` | 回滚：`rm -f docs/phases/evidence/phase0/phase0_decision_log.json`
- [x] `M0.8.2` [EXIT-GATE] 使用 BSD `shasum -a 256` 生成非循环 `sha256sums.txt`（显式排除 `sha256sums.txt` 与自输出 `phase0_audit_final.json`）并自校验 — 交付物：`docs/phases/evidence/phase0/sha256sums.txt` | 验证命令：`(cd docs/phases/evidence/phase0 && find . -type f ! -name 'sha256sums.txt' ! -name 'phase0_audit_final.json' | LC_ALL=C sort | xargs shasum -a 256 > sha256sums.txt) && (cd docs/phases/evidence/phase0 && shasum -a 256 -c sha256sums.txt >/dev/null)` | 通过阈值：exit `0`；`0` 循环哈希且 100% 校验通过 | 证据回填槽：`docs/phases/evidence/phase0/sha256sums.txt` | 回滚：`rm -f docs/phases/evidence/phase0/sha256sums.txt`
- [x] `M0.8.3` [EXIT-GATE] 执行全作用域 `--strict` 终审并产出终版审计报告 `phase0_audit_final.json` — 交付物：`docs/phases/evidence/phase0/phase0_audit_final.json` | 验证命令：`python3 tools/qa/verify_phase0_completion.py --plan docs/phases/PHASE0_实施方案与里程碑清单.md --gates docs/y700_gates_v2.json --evidence-dir docs/phases/evidence/phase0 --scope ALL --strict --json-out docs/phases/evidence/phase0/phase0_audit_final.json` | 通过阈值：exit `0`；`0` 未勾项、`0` 缺失/无效证据、`0` SHA-256 失配、`0` 断言失败 | 证据回填槽：`docs/phases/evidence/phase0/phase0_audit_final.json` | 回滚：`rm -f docs/phases/evidence/phase0/phase0_audit_final.json`

---

## 第 1 节：双向防漏追踪矩阵

### 1.1 正向追踪（v2.1 总方案要求 → `M0.x.y` 原子里程碑）

| v2.1 总方案条目 | 来源章节 / 键名 | 对应 Phase 0 里程碑 | 覆盖验证方式 |
| :--- | :--- | :--- | :--- |
| **`WP-0.1` / `GAP-P0-14` / `DEC-11`** | Ch 2.1 / Ch 9.2 / Ch 10 | `M0.1.1`–`M0.1.8`, `M0.2.1`–`M0.2.8` | v2.1 SSOT、`_env.sh` 修复、纯 Mac 基线提炼、154 份存档语料索引、Bash 4+/Linux-ism 审计、4 车道（`L0-Mac`/`L1-Mac`/`L2-Y700`/`L3-Y700`）预备、APK 就绪与 Khronos VVL 预检 |
| **`WP-0.2`（Spike 1）** | Ch 5.4 / Ch 9.2 | `M0.3.1`–`M0.3.6`, `M0.7.1`–`M0.7.5`, `M0.8.1` | `est_watts` 重标、禁 `CURRENT_AVERAGE` 静默回退、拔线预武装 JSONL、真旁路 60s 对照 |
| **`WP-0.3`（Spike 2）** | Ch 4.3 / Ch 9.2 | `M0.4.1`–`M0.4.2`, `M0.7.6`, `M0.8.1` | `day1_y700_probe` 扩展 `60` 配置矩阵、`tile_shading`/`tile_memory_heap` 探测与 3 槽实绑 |
| **`WP-0.3`（Spike 3A/3B）** | Ch 4.4 / Ch 7.2.1 / Ch 9.2 | `M0.5.1`–`M0.5.7`, `M0.7.7`–`M0.7.9`, `M0.8.1` | `S00` `"roman1"` VA 审计与零作弊原型 + D3D9 零锁遥测 + 三部曲 TCE v57 存档 Mac/Y700 自动载入兼容 |
| **`DEC-08`**（154 份存档语料） | Ch 6.1(3) / Ch 7.2 / Ch 10 | `M0.1.8`, `M0.5.7`, `M0.7.9` | 3 份 `.7z` 存档（`/usr/bin/bsdtar` 零入库索引、`'GTA4夜生活之曲全金牌全任务100%存档 .7z'` 尾随空格、`SGTA400` 暂存与 `+4,944 B` `TLAD`/`TBoGT` 兼容） |
| **`DEC-02`**（`Heap[2]`） | Ch 10 | `M0.4.1`, `M0.7.6`, `M0.8.1`（`heap2_tile_memory_active`, `vk_qcom_tile_shading_active`） | Spike 2 实测结果驱动混合装包或 `Type[9]` + `FDM` |
| **`DEC-03`**（动态刷新率/真旁路） | Ch 10 / Ch 8.2 | `M0.3.3`, `M0.7.5`, `M0.8.1`（`bypass_active_verified`） | `|I_batt| < 50 mA` 且放电 `< 0.25 W` 持续 60s 判定 |
| **`DEC-06`**（纯内置传感器功耗） | Ch 10 / Ch 11.2 | `M0.3.1`–`M0.3.5`, `M0.7.2`–`M0.7.4` | 禁 `est_watts` 过门禁；`shell` 与 `untrusted_app` ACL 双探 |
| **`DEC-10`**（`y700_gates_v2.json` SSOT） | Ch 10 | `M0.1.1`, `M0.2.1`, `M0.6.1`–`M0.6.3`, `M0.8.1`（`gates_v2_ssot_locked`） | 全部脚本直读 `docs/y700_gates_v2.json`（`2.1.0`） |
| **`RISK-01`**（`Eco < 6.5W` 可达性） | Ch 11.1 | `M0.7.4`, `M0.8.1`（`eco_watts_target`） | 实测基线 `W` 决定锁 `<6.5 W` 或启动 `<7.0 W` 预案 |
| **`RISK-02`**（`Type[10]`/`tile_shading`） | Ch 11.1 | `M0.4.1`, `M0.7.6`, `M0.8.1` | 驱动 `0x8034A01F` `60` 配置矩阵实绑结果 |
| **`RISK-05`**（`S00` 机器人稳定性） | Ch 11.1 | `M0.5.6`, `M0.7.8`, `M0.8.1`（`s00_bot_flaky_risk_status`） | macOS Metal + Y700 真机零作弊跑通并记录 `waypoint_source` |
| **`RISK-06`**（单机 Y700 吞吐瓶颈） | Ch 11.1 | `M0.2.8`, `M0.7.1`, `M0.8.1`（`single_device_hil_cooldown_verified`） | 原生 Mac 预检前置；真机自动降温阻断 |
| **11.2 节 SOP（7 步全量）** | Ch 11.2 / `measurement_sop` | `M0.2.8`, `M0.3.4`, `M0.3.5`, `M0.7.1`, `M0.7.4`, `M0.7.5` | `25±1°C` / `200 nits` / `batt<=31°C, soc<=42°C` / `900s+900s` / `1 Hz` / `[0.5,25.0] W` / `ΔmAh < 10%` |
| **`y700_gates_v2.json` 条件目标** | `spike_conditional_targets` | `M0.7.6`, `M0.7.7`, `M0.8.1` | `heap2_tile_memory_active`, `vk_qcom_tile_shading_active`, `occlusion_query_issued_positive`, `gamma_ramp_lut_active` |
| **防漏自审计与封板** | Phase 0 治理契约 | `M0.6.1`–`M0.6.3`, `M0.8.2`–`M0.8.3` | 纯 stdlib 自动校验 + BSD `shasum -a 256` 非循环封存 + `--strict` |

### 1.2 反向追踪（`M0.1`–`M0.8` → 上游锚点，零孤儿项）

| 父里程碑 | 上游锚点 | 说明 |
| :---: | :--- | :--- |
| **`M0.1`** | `WP-0.1`, `GAP-P0-14`, `DEC-08`, `DEC-10`, `DEC-11` | 纯 Mac v2.1 SSOT、`_env.sh` 修复、真机基线提炼、漂移登记与 154 份存档语料索引 |
| **`M0.2`** | `WP-0.1`, `GAP-P0-14`, `DEC-11`, `RISK-06` | `L0-Mac`（含 Bash 4+ 正则扫描）+ `L1-Mac` 原生/NDK/APK/VVL 预备 |
| **`M0.3`** | `WP-0.2`, `DEC-03`, `DEC-06`, `RISK-01`, `11.2 SOP` | Spike 1 端侧/脚本离线代码与 Mac NDK 编译验证 |
| **`M0.4`** | `WP-0.3`, `DEC-02`, `RISK-02` | Spike 2 探针代码扩展与 Mac NDK `+nosve` 编译 |
| **`M0.5`** | `WP-0.3`, `DEC-08`, `RISK-05`, `spike_conditional_targets` | Spike 3A/3B 离线审计、实现、单测与 macOS Metal `--test-window` 实跑 |
| **`M0.6`** | Phase 0 治理防漏要求 | `verify_phase0_completion.py` 与正负单测 |
| **`M0.7`** | `WP-0.2`, `WP-0.3`, `RISK-01/02/05/06`, `11.2 SOP` | `TB323FU` 全量真机在环证据采集（`source tools/android/_env.sh` + `"$ADB"`） |
| **`M0.8`** | `DEC-02/03/06/10/11`, `RISK-01/02/05/06`, Phase A Go/No-Go | 决策冻结、BSD `shasum -a 256` 封存与 `--strict` 终审放行 |

### 1.3 Phase 0 核实的 3 项关键勘误（已同步至 v2.1 总方案）

1. **勘误 A（`Heap[2]` 与 `VK_QCOM_tile_shading`）**：`$Y700_TABLET_PACK` 的 Dec 24–25 日志证实 `Type[10]`（`Heap[2]`）在驱动 `0x8034A01F` 上于 `<=1920×1200`（`fmt=58`）**已成功激活**（`1520×952` `qcom_mask=0x3` 覆盖 `79.01%`）；Dec 26 `7630def` 全员回退**仅因当时按 `3040×1904` 申请超 `14.24 MiB`**；且 **`VK_QCOM_tile_shading (v1)` 已暴露**（待 Spike 2 创建 `VkDevice` 查特征位）。
2. **勘误 B（`test_saves/` 真实路径与外部 154 份 `.7z` 存档语料）**：磁盘 `$GTA4_GAME_DIR/tools/test_saves/profile/` 含 `SGTA410`–`SGTA414` 五份**通关存档** + `ControlMap.dat` + `ProfileSettings`（**无** `roman1` 开局存档），`gta4-recomp/tools/test_saves/profile` 确实不存在。外部 `${GTA4_SAVE_CORPUS_DIR:-..}` 现已补充 3 份 `.7z` 共 **`154`** 份未加密 TCE v57 存档（含 `'GTA4夜生活之曲全金牌全任务100%存档 .7z'` 尾随空格）：`profile/SGTA410 == IV/SGTA4102`（SHA-256 完全一致），而 `profile/SGTA411..414` 为旧 pre-TCE `tail_len=20` 格式（`TLAD`/`TBoGT` 语料大 **`+4,944 B`**，须经 `M0.5.7`/`M0.7.9` 实测兼容性）。
3. **勘误 C（本机 `generated/chunks/` 真实状态，`DEC-11` 取代旧 WSL2 断言）**：本机 Mac 上 `generated/chunks/`（258 文件）**256/256 分块已含 `#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)` 守卫**（`gta4_chunk_000.c:9-12`）；`gta4_lifted_table.c` 已含 **`120`** 个 `_orig` 项（含 `L_012AC1E0_orig` @ `L44`），仅 [gta4_lift.py](../../tools/lift/gta4_lift.py#L163-L295) 缺失 `0x012AC1E0`；全 256 分块 `GTA4_CALL_IC` 为 **`34,220` 处、`unique=4096`、`min=0x0`、`max=0xfff`**（与 `gta4_lift.py:1282,1288`、`optimize_chunks_p0.py:320` 一致），而 [cpu.h](../../runtime/core/cpu.h#L137) 已设 `16384u`（`L7` 注释仍写 `"4096-slot"`）。

---

## 第 2 节：纯 Mac 工具链审计、实证台账与 `DEC-11` 纠偏记录

### 2.1 Mac 构建/Lift 漂移与退役脚本总表（固化至 `M0.1.7` → `phase0_mac_build_and_lift_drift.json`）

| # | 位置 | 实测现状（HEAD `f8f64a1`） | 目标修复阶段 | 状态 |
| :-: | :--- | :--- | :---: | :---: |
| 1 | [tools/android/_env.sh](../../tools/android/_env.sh#L179-L199) | `L191-199` 导出 `ADB_BIN` 未导出 `ADB`；`L179-180`（`kotlin-compiler-*.jar`、`kotlin-stdlib-*.jar`）未引号通配在 `zsh` 报错；`L22,28,61,94,101,116` 含 Linux 分支 | **Phase 0 `M0.1.3`**（`ADB` + `zsh`） | `FIX-IN-P0` |
| 2 | [tools/lift/gta4_lift.py](../../tools/lift/gta4_lift.py#L163-L295) | `NATIVE_DIRECT_OVERRIDES` = `119`，缺 `0x012AC1E0`（`CFont_GetStringWidth`）；`L45,69` 含 `/mnt/d/` | Phase B `WP-B1` | `TO-SYNC` |
| 3 | [gta4_lift.py](../../tools/lift/gta4_lift.py#L1282-L1288), [optimize_chunks_p0.py](../../tools/lift/optimize_chunks_p0.py#L320), [cpu.h](../../runtime/core/cpu.h#L7) | 生成端与现行 256 分块均用 `0xFFF`/`0x0FFF`（`unique=4096`），`cpu.h:137` 已是 `16384u`、`cpu.h:7` 注释陈旧 | Phase B `WP-B1` | `TO-SYNC` |
| 4 | [CMakeLists.txt](../../CMakeLists.txt#L667-L696) / [android CMakeLists.txt](../../android/app/src/main/cpp/CMakeLists.txt#L318-L328) | Linux/Android `-Wl,-u,L_*` = `0` 且 Android 无 `--whole-archive` | Phase B `WP-B1` | `TO-SYNC` |
| 5 | [tools/lift/build_lifted.sh](../../tools/lift/build_lifted.sh#L13-L175) | `/opt/dw8-venv`, `/mnt/d`, `/opt/android-ndk/current/.../linux-x86_64`, `android29-clang`, `sha256sum`, `stat -c`, `L175` 缺 `-ffixed-x28 +nosve` | Phase B `WP-B1` | `TO-SYNC` |
| 6 | [tools/android/build_android_arm64.sh](../../tools/android/build_android_arm64.sh#L32-L33) & `#L158` | `L32-33` `-mcpu=oryon-1` 分支缺 `+nosve`（NDK 28.2 回退 `L36`）；`L158` ThinLTO ON 时跳过 `.a` `SVE_TOTAL` 检查 | Phase B `WP-B1` | `TO-SYNC` |
| 7 | [tools/android/build_apk.sh](../../tools/android/build_apk.sh#L290), `#L476`, `#L480-L482` | `L290` `SVE_CNT` 仅 release 检查；`L476` `zipalign -f -p 4`（`GAP-P2-11`）；`L480-482` 硬编码 keystore/口令（`RC-17`） | Phase A `WP-A1` / Phase B | `TO-SYNC` |
| 8 | [tools/android/run_y700_multiscene.sh](../../tools/android/run_y700_multiscene.sh#L123) & [build_openal_soft.sh](../../tools/android/build_openal_soft.sh#L32) | Bash 4+ `${1,,}` / `${libtype,,}`（macOS `/bin/bash 3.2.57` `bash -n` 懒解析**不拦截**！） | Phase A `WP-A2` / Phase B | `TO-SYNC` |
| 9 | 其余脚本 Linux-isms | `build_ffmpeg.sh:14-15`, `build_openal_soft.sh:12,14,152-165`（`readlink -f`）, `build_zlib_ng.sh:12,14`, `build_sdl2_dxvk.sh:25-27,776-778`（`readlink -f`）, `fetch_turnip_drivers.sh`（`/mnt/d`, `sha256sum`, `stat -c`, `wslpath`）, `meson_dxvk_arm64.txt:5,8-11`, `run_all_local_gates.sh`, `run_official_benchmark.sh`, `run_trilogy_regression.py:23`, `ui_ergonomics_audit.py:33`, `export_gta4_cfg.py:29` | Phase A/B | `WARN-PHASE-A-OR-B-PENDING` |
| 10 | NDK `28.2.13676358` VVL 缺口 | 含 `llvm-bolt`（92 MB），**不含 `libVkLayer_khronos_validation.so`** | Phase 0 `M0.2.7` / Phase C | `EXTERNAL-FETCH` |

- **`DEC-11` 退役脚本（归入 `phase0_mac_build_and_lift_drift.json` `retired_scripts[]`，严禁纳入任何活跃门禁）**：
  1. `tools/android/setup_wsl_rtx4090_vulkan.sh`（WSL2 退役）
  2. `tools/android/run_arm64_qemu_test.sh`（Linux `qemu-aarch64` 退役）
  3. `tools/android/deploy_rp6.ps1`（Windows / RP6 退役）
  4. `tools/qa/rp6_hw_bench.py` 中的 `smoke_qemu_arm64`（`qemu-aarch64` 退役）

### 2.2 真机 `TB323FU` 既有硬件实证对账（来自 `$Y700_TABLET_PACK` 与 `$Y700_SIM_KIT` 真实日志）

- **探针源码一致**：`$Y700_TABLET_PACK/probes/day1_y700_probe.cpp` 与 [day1_y700_probe.cpp](../../tools/android/day1_y700_probe.cpp) **零差异**（479 行 / 19,671 B）。
- **驱动指纹**（`$Y700_TABLET_PACK/probes/y700_day1_probe_report.txt:6-13`）：`Adreno (TM) 840`、`vendorID=0x5143`、`deviceID=0x44050A31`、`driverID=8`、`driverVersion=0x8034A01F`、`apiVersion=1.4.295`、`conformance=1.4.1.0`、`Build: 2c410f6f5c, Ic498e7a96b, 1770922109`、`Date: 02/13/26`、`Compiler: E031.50.19.18`。
- **`VK_QCOM_*` 15 项扩展（共 183 项设备扩展）**：**`VK_QCOM_tile_shading (v1)` = YES**（`:39,75`）、**`VK_QCOM_tile_memory_heap (v1)` = YES**（`:37,78`）、**`VK_QCOM_tile_properties (v1)` = YES**（`:38,79`）；其余 12 项：`data_graph_model(v1)`, `render_pass_store_ops(v2)`, `render_pass_shader_resolve(v4)`, `ycbcr_degamma(v1)`, `fragment_density_map_offset(v2)`, `multiview_per_view_viewports(v1)`, `filter_cubic_weights(v1)`, `rotated_copy_commands(v2)`, `render_pass_transform(v4)`, `multiview_per_view_render_areas(v1)`, `image_processing(v1)`, `image_processing2(v1)`。
- **双时段真机日志对账表（提炼入 `docs/baselines/y700_real_7630def_baseline.json`）**：

| 日志档案 | 分配分辨率 / 格式 | `mr.size` / `bits` / `type_ok` / `tile_sz` | 真实结果 | `batt_w`（均标 `bypass=1 usb_w=0.000`） |
| :--- | :---: | :--- | :--- | :--- |
| **Dec 24–25** `$Y700_TABLET_PACK/logs/` (`15_final_sj.log:268-273`, `y700_star_junction_day.log:5157-5161`) | `1920×1200` `fmt=58` | `9,256,960` / `0x601` / **`1`** / `9,338,880` (`align=12288`) | **`HYBRID ACTIVE: qcom_mask=0x1 (62.55%) lazy_mask=0x12`** | `star_junction_day` max `0.317 W`（16 次 `>0.25W`） |
| **Dec 24–25** `$Y700_TABLET_PACK/logs/` (`y700_final_43_eco_r1_dock.log:4690-4696`, `y700_final_43_bench_iv.log:4938-4954`) | `1520×952` `fmt=58` | `5,931,008` / `0x601` / **`1`** / `5,898,240` (`align=12288`) | **`HYBRID ACTIVE: qcom_mask=0x3 (79.01%) lazy_mask=0x10`** | `lifecycle:9040` max `0.649 W`；`eco_r1_dock` max `0.143 W`；`bench_iv` `0.000 W` |
| **Dec 26 `7630def`** `$Y700_SIM_KIT/baselines/gta4_real_y700_7630def/`（5 份日志，历史只读来源） | `3040×1904` `fmt=58` | `23,490,560` / `0x201` / **`0`** / `0` | **`FALLBACK Type[9]`**（超 `14.24 MiB`） | `star_junction_day:14048` 实证 **`batt_w=3.940W`**（`soc_c=94.6°C`）；峰值 `sj` `4.366W`、`r2_rain` `4.058W`、`r1_dock` `2.104W`、`r3_heli` `2.065W`、`bench_iv` `0.000W` |

- **误判 `bypass=1` 根因**：[MainActivity.kt](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1192) 仅凭 `(plugged != 0 && status == BATTERY_STATUS_NOT_CHARGING)` 置位；[jni_bridge.cpp](../../android/app/src/main/cpp/jni_bridge.cpp#L1126-L1135) 在任意 `bm_plug!=0 || status==4 || status==5 || usb_online==1` 时走 `EstimateSm8850pBypassBoardWatts()`（`L1060-1085`）；同时 [MainActivity.kt](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1126-L1130) 静默回退 `CURRENT_AVERAGE`。

### 2.3 SELinux 权限矩阵与断电测功耗防 USB 污染架构

| 数据源 | SELinux 域 | 访问状态（Android 16 `permissive=0`） | 延迟 / 新鲜度 | 门禁角色 |
| :--- | :---: | :--- | :--- | :--- |
| `/sys/class/power_supply/battery/*`, `/usb/*` | `untrusted_app` | **DENIED** | N/A | 不可依赖 |
| `/sys/class/kgsl/kgsl-3d0/{clock_mhz,gpu_busy_percentage,gpuclk}` | `untrusted_app` | **DENIED** | N/A | `kgsl_mhz=0` |
| `/sys/class/kgsl/kgsl-3d0/gpubusy` | `untrusted_app` | **0 条 `avc: denied`**（待 `M0.7.3` 实证） | 实时 | 辅助 GPU 忙度 |
| `/sys/class/thermal/thermal_zone*/temp` | `untrusted_app` | 已读到非零 `soc_c/skin_c` | 实时 | 温控与降温门禁 |
| 同上 sysfs 节点 | `shell`（uid 2000） | 待 `M0.7.2` 实测（Wi-Fi ADB 场景） | 1 Hz 直读 | 主电量计参考 |
| `BatteryManager.getIntProperty(CURRENT_NOW)` + `ACTION_BATTERY_CHANGED` | `untrusted_app` | **YES**（Binder → `healthd`/HAL） | `CURRENT_NOW` 实时；`EXTRA_VOLTAGE` sticky（必记 `voltage_age_ms`） | **端侧 1 Hz 主记录源**（禁静默 `CURRENT_AVERAGE`） |

- **零 USB 污染机制**：拔线前通过 Intent extra（`power_sop_warmup_s=900`, `power_sop_capture_s=900`, `power_sop_tag`）预武装端侧记录器 → 保持 `ARMED_WAITING_UNPLUG` → 操作员**同时拔除双 USB-C 线** → `plugged == 0` 持续稳态 `3s` 自动启表 `900s` 预热 + `900s` 采样（任意捕获期间 `plugged != 0` 判废）→ 跑完复插用 `"$ADB" pull` 拉取 JSONL。

### 2.4 RAGE `S00` VA 审计、三大测量陷阱与反作弊约束

- **已验证 VA（Read-Only）**：Exe 哨兵 `0x01933688u==0x61A90B24u`（[gta4_symbols.h](../../runtime/core/gta4_symbols.h#L18-L19)）；玩家查表 `0x019C6F14u`、`0x01B38808u + pidx*4`、`pinfo+0x598u`（[offline_trilogy_shim.c](../../runtime/win32/offline_trilogy_shim.c#L1057-L1067)、[rage_fixes.cpp](../../runtime/rage_fixes/rage_fixes.cpp#L1899-L1901)）；`CPed` 池 `0x02246F1Cu` / 坐标 `ped+0x20->+0x30` 或 `ped+0x10` / 载具 `ped+0x26C`（bit `0x04`）、`ped+0xB30`、`veh+0x1300/+0x1304` / 相机 `ped+0xAA0/+0xAA4`；手机 `0x02246EA4u`/`0x02246ED7u`/`0x02246EDDu`；当前 `scrThread*` `0x025454DCu`（`+0x0C` state、`+0x10` pc、`+0x18` sp、`+0x58` stack_base、`+0x70` 24B name）；脚本全局区 `0x02249B3Cu`/`0x02249B38u`/`0x02249B2Cu`/`0x02249B44u`（[rage_phys_aud_neon.cpp](../../runtime/native_overrides/rage_phys_aud_neon.cpp#L2860-L2925)）；`OnAMissionFlag` `0x01B6923Cu`（**绝对只读**）；加载/过场/菜单 `0x01B066D2u`/`0x01B066D5u`/`0x01AFC252u`/`0x01C2475Cu`/`0x02246F36u`/`0x02246EF8u`/`0x01AF09F6u`/`0x01AF0C24u`/`0x01AF0C40u`；存档槽 `0x01AFD290u + slot*0x134 + 0x126` & 安全屋 0 `0x01C6D738u`/`0x01C6DB38u`；`CTimer` 读取点 `0x01B035CCu`；用户地图标点 `0x01AF0C4Cu`/`0x01AF1824u`/`0x01AF1828u`（**非任务目标红点**）；CPU 遮挡体 `0x014934E0u`/`0x01493D30u`（[rage_vis_neon.cpp](../../runtime/native_overrides/rage_vis_neon.cpp#L1908-L2122)、[GTAIV_funcs.txt](../../analysis/GTAIV_funcs.txt#L28724-L28726)）；虚拟输入 API（[sdl_rp6_input.h](../../runtime/input/sdl_rp6_input.h#L141-L164)）。
- **待定位 `TO_LOCATE` VA（`M0.5.1` 固化）**：(1) `CTheScripts::ms_aThreads` 完整活跃线程数组；(2) `CRadar::ms_RadarTrace` 任务目标红点数组；(3) `CVehicle` 前向向量/速度/航向偏移；(4) `CPed` `m_fHealth`/`m_fArmour`/`m_fCurrentHeading`；(5) `CTimer` 固定 `dt=1/60` **写入**契约；(6) 客户机 PRNG 种子 VA；(7) 纯净 New Game 前端菜单行 VA；(8) `"roman1"` 精确完成判定。
- **三个实证测量陷阱**：
  - **陷阱 A（macOS `--headless`）**：[main.c](../../host_pc/main.c#L1063-L1067) + `#L1409` 省略 `SDL_INIT_VIDEO`（[sdl_rp6_input.c](../../runtime/input/sdl_rp6_input.c#L1423-L1425)），[d3d9_shim.c](../../runtime/d3d9_bridge/d3d9_shim.c#L5733-L5741) 跳过 stub。**解法**：`M0.5.5`/`M0.5.6` 使用 **`--backend=metal --test-window`**（设 `GTA4_HEADLESS_D3D9=0`）。
  - **陷阱 B（`_exit()` 绕过 shutdown/atexit）**：[main.c](../../host_pc/main.c#L1466)、[d3d9_shim.c](../../runtime/d3d9_bridge/d3d9_shim.c#L2146) 与 `#L2157` 均直接 `_exit()`。**解法**：4 处强制刷写（`d3d9_shim.c:2140,2151,5869` + `main.c:335` + Android 周期 300 帧/`onPause`）。
  - **陷阱 C（Android `dxvk_env` 白名单）**：[jni_bridge.cpp](../../android/app/src/main/cpp/jni_bridge.cpp#L1940-L1960) 静默丢弃非白名单键（`GTA4_D3D9_API_TELEM_JSON` **尚未放行**）。**解法**：`M0.5.2` 显式加入白名单。
  - **陷阱 D（存档 `load_save=off`、陈旧槽位与 `GTA4Native` 日志标签）**：[MainActivity.kt](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2539-L2548) 收到 `load_save=off` 打印 `"scene save missing: off"` 并省略 `GTA4_LOAD_SAVE`；[rage_fixes.cpp](../../runtime/rage_fixes/rage_fixes.cpp#L2079) 的 `parse_load_save_slot("off")` 若直传会落回 `-1`（自动续档！）。[MainActivity.kt](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2578-L2591) 重映射 `SGTA400_${ep}` → `SGTA400`（mtime `+2s`）不清旧槽且不拷贝 `ControlMap.dat`/`ProfileSettings`，由 [rage_fixes.cpp](../../runtime/rage_fixes/rage_fixes.cpp#L2226-L2252) 显式固定 `slot=0` 缓解；Android `stdout`/`stderr` 重定向至 logcat 标签 **`GTA4Native`**（[jni_bridge.cpp](../../android/app/src/main/cpp/jni_bridge.cpp#L647-L660)，非 `GTA4_Runtime`）。

---

## 第 3 节：逐里程碑（`M0.1` → `M0.8`）超细工程实施规格

### 3.1 `M0.1` — v2.1 SSOT、`_env.sh`、真机基线提炼与 Mac 仓库卫生

- **`M0.1.3` `_env.sh` 修复**：在 [tools/android/_env.sh](../../tools/android/_env.sh#L179-L199) 保护 `kotlin-compiler-*.jar` / `kotlin-stdlib-*.jar` 两组通配符（`zsh` 下启用 `NULL_GLOB` 或 `find` 安全匹配），并在 `L191-199` 末尾导出 `ADB="${ADB:-$ADB_BIN}"`、`ADB_BIN`、`NDK_TOOLCHAIN_BIN`、`KOTLIN_COMPILER_JAR`、`KOTLIN_STDLIB_JAR`、`GTA4_ANDROID_API`、`GTA4_BUILD_TOOLS_VER`，确保 `bash -u` 与 `zsh` 均零报错且子进程 Python/工具脚本可直接读取 `os.environ`。
- **`M0.1.4` `docs/baselines/y700_real_7630def_baseline.json`**：仅提炼真实 `TB323FU` 数据（零仿真器代码拷贝），固定顶层键：`driver_profile`、`dec24_25_heap2_probe`（`type_ok: 1`, `vk_qcom_tile_shading_exposed: true`, `1920x1200_qcom_mask: "0x1"`, `1520x952_qcom_mask: "0x3"`）、`dec26_7630def_baseline`（`type_ok: 0`, `star_junction_day_batt_w: 3.94`, `star_junction_day_soc_c_max: 94.6`, `scenes`）、`png_sha256`（精确 5 条 `shasum -a 256` 摘要）。
- **`M0.1.5` `.gitignore` 安全规则**：仅清理根目录 7 个陈旧 `.o`/`.log`，严禁忽略 `docs/phases/evidence/phase0/` 下 JSON/log/txt。
- **`M0.1.6` `tools/qa/check_y700_arm64_isa.sh`**：基于 `source tools/android/_env.sh` 与 `"$NDK_TOOLCHAIN_BIN/llvm-objdump"` 实现纯 Mac/BSD 安全反汇编计数（`SVE=0 MOPS=0 CSSC=0`），供 `M0.2.5`/`M0.3.6`/`M0.4.2` 统一调用。

### 3.2 `M0.2` — 4 车道架构中的 `L0-Mac` 与 `L1-Mac` 预备规格

| 车道 | 标签 | 核心工具 / 目标 | 明确边界 |
| :--- | :---: | :--- | :--- |
| **`L0-Mac`** | `[MAC-HOST]` | `tools/qa/run_l0_ci.sh`（`y700_gates_v2.json` `2.1.0`、tracked 密钥、Bash 4+ 正则扫描、Linux-ism 审计） | `tracked_new_secret_hits==0`（`RC-17` 标 `WARN-PHASE-A-PENDING`）；`new_darwin_linuxism_hits==0`（既有漂移标 `WARN-PHASE-A-OR-B-PENDING`）；`bash4_new_hits==0`（显式正则，不依赖懒解析 `bash -n`） |
| **`L1-Mac`（原生）** | `[MAC-HOST]` | `smoke_test`（先 build 再跑，`86/86`）、`gta4_neon_override_test`、`gta4_host --backend=metal --boot-verify-only --headless` | 快速逻辑/NEON/Metal 预验；不覆盖 Bionic/`-ffixed-x28`/Adreno 840 |
| **`L1-Mac`（NDK）** | `[MAC-HOST]` | `audit_android_arm64_elf.sh`（调 `check_y700_arm64_isa.sh` + `llvm-nm`）、APK 工具链就绪、`fetch_khronos_vvl_android.sh --dry-run` | 离线阶段不联网下载 VVL；NDK 28.2 内含 `llvm-bolt`（92 MB） |
| **`L2/L3-Y700`** | `[Y700-DEVICE]` | `y700_hil_cooldown_wrapper.sh`（经 `source tools/android/_env.sh` + `"$ADB"` 轮询 `batt_c<=31.0 && soc_c<=42.0`） | 仅在真实 `TB323FU` 连接时执行 |

### 3.3 `M0.3` — Spike 1 遥测重构、共享分类器与 SOP 脚本规格

- **共享模块 `android/app/src/main/cpp/power_telemetry_classifier.{h,cpp}`**：定义 `CurrentSource {UNAVAILABLE, CURRENT_NOW, SYSFS}`、`PowerClass {UNKNOWN_NO_CURRENT, BATTERY_DISCHARGE, CHARGING, PLUGGED_SUPPLEMENTAL_DRAIN, BYPASS_ACTIVE}`、`PowerSampleIn` / `PowerSampleOut`（含 `voltage_age_ms`、`voltage_stale_warn`、`polarity_sign`、`est_watts` 禁过门禁）。
- **状态机硬规则（对齐 `y700_gates_v2.json`）**：`plugged==0` → `BATTERY_DISCHARGE`（`0.5 <= real_batt_w <= 25.0`）；`plugged!=0 && I_batt > +50 mA` → `CHARGING`；`plugged!=0 && (I_batt < -50 mA || discharge_w >= 0.25)` → `PLUGGED_SUPPLEMENTAL_DRAIN`（清零 60s 计时）；仅 `plugged!=0 && (vendor_bypass_on || status∈{4,5}) && 连续 60s |I_batt| < 50 mA && discharge_w < 0.25` 才进入 `BYPASS_ACTIVE`。
- **JSONL 环形记录器**：写盘 `<GameDir>/_y700_userdata/telemetry/power_run_<tag>_<utc>.jsonl`，每 `10s` `fsync`，环上限 `8,192` 行，含 `sop_phase`（`ARMED_WAITING_UNPLUG|WARMUP|CAPTURE|DONE`）与 `sop_deviations[]`；Intent 预武装参数 `power_sop_warmup_s`（`900`）、`power_sop_capture_s`（`900`）、`power_sop_tag`。
- **`tools/android/y700_power_sop_capture.sh`**：在 `bash` 中 `source tools/android/_env.sh` 并使用 `"$ADB"`，读取 `measurement_sop`（`warmup_seconds=900`, `steady_measurement_seconds=900`, `batt_c_max=31.0`, `soc_c_max=42.0`）。

### 3.4 `M0.4` — Spike 2 `day1_y700_probe.cpp` 扩展规格

- 复用 [vulkan_adreno_backend.h](../../runtime/d3d9_bridge/vulkan_adreno_backend.h#L93-L133) 的 `VK_QCOM_tile_memory_heap` 定义（`sType 1000547000..1000547004`），增补 `VkPhysicalDeviceTileShadingFeaturesQCOM`（`1000309000`）与 `VkPhysicalDeviceTileShadingPropertiesQCOM`（`1000309001`）。
- 无头 `VkDevice` 探测 **`4×5×3 = 60` 配置矩阵**（`A2R10G10B10_UNORM_PACK32`/`B10G11R11_UFLOAT_PACK32`/`R8G8B8A8_UNORM`/`R16G16B16A16_SFLOAT` × `1398×876`/`1520×952`/`1702×1066`/`2128×1332`/`3040×1904` × `{COLOR|INPUT, COLOR, COLOR|SAMPLED}`），按 `{0,1,4}` 以 `3→2→1` 降序真实调用 `vkAllocateMemory(Type[10]) + vkBindImageMemory` 输出 `spike2_tile_matrix.json`。
- 裁定规则：`max_slots_fit >= 1` → `Hybrid Heap[2] + Type[9]`；`0` → `Type[9] + 外围 FDM`；两者均要求 `[VK_TILE_DEMOTE] == 0`。

### 3.5 `M0.5` — Spike 3A & 3B 工程实施规格

- **`M0.5.2` `runtime/d3d9_bridge/d3d9_api_telem.h`**：全 `_Atomic uint64_t` 零热路径锁；覆盖 21 类 `StateBlock`、6 项 `GammaRamp`、21 类 `Query`（隔离 `[VK_OCC_SELFTEST]`）、2 项 CPU 遮挡体计数（`rage_vis_neon.cpp:1911,1992`）、4 处强制刷盘（`d3d9_shim.c:2140,2151,5869` + `main.c:335` + Android 周期 300 帧/`onPause`）；在 [jni_bridge.cpp](../../android/app/src/main/cpp/jni_bridge.cpp#L1940-L1960) `dxvk_env` 白名单增加 `GTA4_D3D9_API_TELEM_JSON` 与 `GTA4_D3D9_TELEM_FLUSH_EVERY_N_FRAMES`。
- **`M0.5.4` `runtime/qa/qa_autopilot.{h,c}`**：受 `GTA4_QA_AUTOPILOT=roman1` 门控，仅用虚拟 XInput（[sdl_rp6_input.h](../../runtime/input/sdl_rp6_input.h#L141-L164)），严格 `guest_mission_flag_writes == 0`；JSON `env` 字段在 Mac 为 `"macos_metal"`，在真机为 `"y700_device"`。

### 3.6 `M0.6`–`M0.8` — 审计器、真机 `TB323FU` 与封板流程

- **`M0.6`**：纯 stdlib 审计器（见第 4 节）。
- **`M0.7`**：`TB323FU` 接入后通过 Mac `source tools/android/_env.sh` + `"$ADB"` 顺序执行 `M0.7.1`–`M0.7.9`（其中 `M0.7.9` 依赖 `M0.1.8` + `M0.7.1`，使用 `trap ... EXIT` 清理临时 `SGTA400_{iv,tlad,tbogt}`）。
- **`M0.8`**：`M0.8.1` 固化 9 决策键 → `M0.8.2` 用 BSD `shasum -a 256` 生成非循环 `sha256sums.txt`（排除自身与 `phase0_audit_final.json`）→ `M0.8.3` 运行 `--scope ALL --strict`。

---

## 第 4 节：防漏自动审计脚本 `tools/qa/verify_phase0_completion.py` 完整设计契约

### 4.1 CLI、解析规则、断言操作符与退出码

- **运行环境**：纯 Python 3 stdlib（`json`, `hashlib`, `re`, `argparse`, `pathlib`, `sys`），**零第三方 pip 依赖**。
- **CLI 接口**：
  ```bash
  python3 tools/qa/verify_phase0_completion.py \
    --plan docs/phases/PHASE0_实施方案与里程碑清单.md \
    --gates docs/y700_gates_v2.json \
    [--evidence-dir docs/phases/evidence/phase0] \
    [--scope MAC-HOST|Y700-DEVICE|EXIT-GATE|ALL] \
    [--strict] \
    [--json-out <path>]
  ```
- **复选框正则**（仅允许 `v2.1` 三类标签）：
  ```python
  CHECKBOX_RE = re.compile(
      r"^- \[(?P<state>[ xX])\] `?(?P<id>M0\.\d+\.\d+)`?\s+`?\[(?P<tag>MAC-HOST|Y700-DEVICE|EXIT-GATE)\]`?\s+(?P<desc>.+)$"
  )
  ```
- **机器校验规则**：(1) 零重复 ID、零非法标签；(2) `phase0-registry` 严格 **1:1 双射**（ID 集合与 `tag` 全一致）；(3) `--gates` 校验 `schema_version == "2.1.0"` 且包含 `l0_mac_static_corpus`/`l1_mac_native_and_ndk`/`l2_y700_device_audit`/`l3_y700_device_perf`；(4) `[x]` 项必满足 `required_files[]` 非空与 `json_assertions[]`（`==`, `!=`, `<`, `<=`, `>`, `>=`, `exists`, `in`, `contains_all`, `len==`）；(5) 校验 `sha256sums.txt` 时跳过自身与 `--json-out` 目标文件。
- **退出码**：`0` 全部通过（非严格允许 `[ ]`）；`1` 违规/断证/双射失配/SHA 失配；`2` `--strict` 下存在未勾 `[ ]`；`3` 参数或解析异常。

### 4.2 证据目录结构规范

```text
docs/phases/evidence/phase0/
├── m0_1_1_ssot_commit.txt, m0_1_2_tag.txt, m0_1_3_env_sh_check.txt, m0_1_5_root_clean.txt, m0_1_6_isa_script_check.txt
├── m0_2_1_l0_report.json, m0_2_2_macos_smoke.log, m0_2_3_neon_override.log, m0_2_4_macos_boot_verify.log
├── m0_2_5_arm64_elf_audit.json, m0_2_6_mac_apk_ready.json, m0_2_7_vvl_fetch_dryrun.json, m0_2_8_cooldown_dryrun.log
├── m0_3_1_relabel.log ... m0_3_6_libgta4recomp_isa.log
├── m0_4_1_probe_src_check.log, m0_4_2_probe_isa.log
├── m0_5_2_build.log, m0_5_3_telem_unit.log, m0_5_4_autopilot_build.log
├── spike3b_macos_d3d9_telem.json, spike3a_macos_s00_roman1.json, m0_5_7_3ep_save_compat_mac.json
├── m0_6_1_py_compile.log, m0_6_2_unittest.log, phase0_audit_mac_host.json
├── m0_7_1_cooldown_live.json, m0_7_2_shell_sysfs_acl.txt, m0_7_3_app_sysfs_acl.log
├── spike1_eco_unplugged.jsonl, spike1_bypass_check.jsonl, spike2_tile_matrix.json
├── spike3b_y700_d3d9_telem.json, spike3a_y700_s00_roman1.json, m0_7_9_3ep_save_compat_y700.json
├── phase0_decision_log.json
├── sha256sums.txt                 # BSD shasum -a 256，排除自身与 phase0_audit_final.json
└── phase0_audit_final.json        # M0.8.3 --strict 终审输出
```

### 4.3 完整机器可读里程碑注册表（`phase0-registry`，46/46 严格 1:1 双射）

```json phase0-registry
{
  "M0.1.1": {"tag": "MAC-HOST", "required_files": ["docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md", "docs/y700_gates_v2.json", "docs/phases/PHASE0_实施方案与里程碑清单.md", "docs/phases/evidence/phase0/m0_1_1_ssot_commit.txt"], "json_assertions": [{"file": "docs/y700_gates_v2.json", "path": "schema_version", "op": "==", "value": "2.1.0"}]},
  "M0.1.2": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_1_2_tag.txt"], "json_assertions": []},
  "M0.1.3": {"tag": "MAC-HOST", "required_files": ["tools/android/_env.sh", "docs/phases/evidence/phase0/m0_1_3_env_sh_check.txt"], "json_assertions": []},
  "M0.1.4": {"tag": "MAC-HOST", "required_files": ["docs/baselines/y700_real_7630def_baseline.json"], "json_assertions": [{"file": "docs/baselines/y700_real_7630def_baseline.json", "path": "dec24_25_heap2_probe.type_ok", "op": "==", "value": 1}, {"file": "docs/baselines/y700_real_7630def_baseline.json", "path": "dec24_25_heap2_probe.vk_qcom_tile_shading_exposed", "op": "==", "value": true}, {"file": "docs/baselines/y700_real_7630def_baseline.json", "path": "dec26_7630def_baseline.type_ok", "op": "==", "value": 0}]},
  "M0.1.5": {"tag": "MAC-HOST", "required_files": [".gitignore", "docs/phases/evidence/phase0/m0_1_5_root_clean.txt"], "json_assertions": []},
  "M0.1.6": {"tag": "MAC-HOST", "required_files": ["tools/qa/check_y700_arm64_isa.sh", "docs/phases/evidence/phase0/m0_1_6_isa_script_check.txt"], "json_assertions": []},
  "M0.1.7": {"tag": "MAC-HOST", "required_files": ["docs/phases/phase0_mac_build_and_lift_drift.json"], "json_assertions": [{"file": "docs/phases/phase0_mac_build_and_lift_drift.json", "path": "drift_items", "op": "exists", "value": true}, {"file": "docs/phases/phase0_mac_build_and_lift_drift.json", "path": "retired_scripts", "op": "exists", "value": true}]},
  "M0.1.8": {"tag": "MAC-HOST", "required_files": ["tools/qa/index_trilogy_save_corpus.py", "docs/baselines/trilogy_save_corpus_manifest.json"], "json_assertions": [{"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "total_saves", "op": "==", "value": 154}, {"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "integrity_ok", "op": "==", "value": 154}, {"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "block_chain_ok", "op": "==", "value": 154}, {"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "checksum_ok", "op": "==", "value": 154}, {"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "duplicate_sha256_groups", "op": "==", "value": 0}, {"file": "docs/baselines/trilogy_save_corpus_manifest.json", "path": "shard_bindings", "op": "len==", "value": 36}]},
  "M0.2.1": {"tag": "MAC-HOST", "required_files": ["tools/qa/run_l0_ci.sh", "docs/phases/evidence/phase0/m0_2_1_l0_report.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_2_1_l0_report.json", "path": "gates_valid", "op": "==", "value": true}, {"file": "docs/phases/evidence/phase0/m0_2_1_l0_report.json", "path": "tracked_new_secret_hits", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/m0_2_1_l0_report.json", "path": "new_darwin_linuxism_hits", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/m0_2_1_l0_report.json", "path": "bash4_new_hits", "op": "==", "value": 0}]},
  "M0.2.2": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_2_2_macos_smoke.log"], "json_assertions": []},
  "M0.2.3": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_2_3_neon_override.log"], "json_assertions": []},
  "M0.2.4": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_2_4_macos_boot_verify.log"], "json_assertions": []},
  "M0.2.5": {"tag": "MAC-HOST", "required_files": ["tools/qa/audit_android_arm64_elf.sh", "docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json", "path": "sve", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json", "path": "mops", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json", "path": "cssc", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/m0_2_5_arm64_elf_audit.json", "path": "bionic_collisions", "op": "==", "value": 0}]},
  "M0.2.6": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json", "path": "ready", "op": "==", "value": true}, {"file": "docs/phases/evidence/phase0/m0_2_6_mac_apk_ready.json", "path": "missing", "op": "len==", "value": 0}]},
  "M0.2.7": {"tag": "MAC-HOST", "required_files": ["tools/android/fetch_khronos_vvl_android.sh", "docs/phases/evidence/phase0/m0_2_7_vvl_fetch_dryrun.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_2_7_vvl_fetch_dryrun.json", "path": "downloaded", "op": "==", "value": false}]},
  "M0.2.8": {"tag": "MAC-HOST", "required_files": ["tools/android/y700_hil_cooldown_wrapper.sh", "docs/phases/evidence/phase0/m0_2_8_cooldown_dryrun.log"], "json_assertions": []},
  "M0.3.1": {"tag": "MAC-HOST", "required_files": ["android/app/src/main/cpp/jni_bridge.cpp", "docs/phases/evidence/phase0/m0_3_1_relabel.log"], "json_assertions": []},
  "M0.3.2": {"tag": "MAC-HOST", "required_files": ["android/app/src/main/java/com/gta4recomp/MainActivity.kt", "android/app/src/main/cpp/jni_bridge.cpp", "docs/phases/evidence/phase0/m0_3_2_bm_source.log"], "json_assertions": []},
  "M0.3.3": {"tag": "MAC-HOST", "required_files": ["android/app/src/main/cpp/power_telemetry_classifier.h", "android/app/src/main/cpp/power_telemetry_classifier.cpp", "tools/qa/test_power_classifier.cpp", "docs/phases/evidence/phase0/m0_3_3_classifier_test.log"], "json_assertions": []},
  "M0.3.4": {"tag": "MAC-HOST", "required_files": ["tools/qa/validate_telemetry_schema.py", "docs/phases/evidence/phase0/m0_3_4_jsonl_schema_selftest.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_3_4_jsonl_schema_selftest.json", "path": "pass", "op": "==", "value": true}]},
  "M0.3.5": {"tag": "MAC-HOST", "required_files": ["tools/android/y700_power_sop_capture.sh", "docs/phases/evidence/phase0/m0_3_5_sop_script_dryrun.log"], "json_assertions": []},
  "M0.3.6": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_3_6_libgta4recomp_isa.log"], "json_assertions": []},
  "M0.4.1": {"tag": "MAC-HOST", "required_files": ["tools/android/day1_y700_probe.cpp", "docs/phases/evidence/phase0/m0_4_1_probe_src_check.log"], "json_assertions": []},
  "M0.4.2": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_4_2_probe_isa.log"], "json_assertions": []},
  "M0.5.1": {"tag": "MAC-HOST", "required_files": ["docs/phases/phase0_s00_va_audit.json"], "json_assertions": [{"file": "docs/phases/phase0_s00_va_audit.json", "path": "verified", "op": "exists", "value": true}, {"file": "docs/phases/phase0_s00_va_audit.json", "path": "to_locate", "op": "exists", "value": true}]},
  "M0.5.2": {"tag": "MAC-HOST", "required_files": ["runtime/d3d9_bridge/d3d9_api_telem.h", "docs/phases/evidence/phase0/m0_5_2_build.log"], "json_assertions": []},
  "M0.5.3": {"tag": "MAC-HOST", "required_files": ["tests/d3d9_api_telem_test.c", "docs/phases/evidence/phase0/m0_5_3_telem_unit.log"], "json_assertions": []},
  "M0.5.4": {"tag": "MAC-HOST", "required_files": ["runtime/qa/qa_autopilot.h", "runtime/qa/qa_autopilot.c", "docs/phases/evidence/phase0/m0_5_4_autopilot_build.log"], "json_assertions": []},
  "M0.5.5": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/spike3b_macos_d3d9_telem.json", "path": "frames", "op": ">=", "value": 100}]},
  "M0.5.6": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json", "path": "new_game_clean", "op": "==", "value": true}, {"file": "docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json", "path": "guest_mission_flag_writes", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/spike3a_macos_s00_roman1.json", "path": "roman1_seen_frame", "op": ">", "value": 0}]},
  "M0.5.7": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json", "path": "env", "op": "==", "value": "macos_metal"}, {"file": "docs/phases/evidence/phase0/m0_5_7_3ep_save_compat_mac.json", "path": "pass", "op": "==", "value": true}]},
  "M0.6.1": {"tag": "MAC-HOST", "required_files": ["tools/qa/verify_phase0_completion.py", "docs/phases/evidence/phase0/m0_6_1_py_compile.log"], "json_assertions": []},
  "M0.6.2": {"tag": "MAC-HOST", "required_files": ["tests/test_verify_phase0_completion.py", "docs/phases/evidence/phase0/m0_6_2_unittest.log"], "json_assertions": []},
  "M0.6.3": {"tag": "MAC-HOST", "required_files": ["docs/phases/evidence/phase0/phase0_audit_mac_host.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/phase0_audit_mac_host.json", "path": "registry_bijection_ok", "op": "==", "value": true}, {"file": "docs/phases/evidence/phase0/phase0_audit_mac_host.json", "path": "invalid_checked_count", "op": "==", "value": 0}]},
  "M0.7.1": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/m0_7_1_cooldown_live.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_7_1_cooldown_live.json", "path": "model", "op": "==", "value": "TB323FU"}, {"file": "docs/phases/evidence/phase0/m0_7_1_cooldown_live.json", "path": "batt_c", "op": "<=", "value": 31.0}, {"file": "docs/phases/evidence/phase0/m0_7_1_cooldown_live.json", "path": "soc_c", "op": "<=", "value": 42.0}]},
  "M0.7.2": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/m0_7_2_shell_sysfs_acl.txt"], "json_assertions": []},
  "M0.7.3": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/m0_7_3_app_sysfs_acl.log"], "json_assertions": []},
  "M0.7.4": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/spike1_eco_unplugged.jsonl"], "json_assertions": []},
  "M0.7.5": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/spike1_bypass_check.jsonl"], "json_assertions": []},
  "M0.7.6": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/spike2_tile_matrix.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/spike2_tile_matrix.json", "path": "matrix", "op": "len==", "value": 60}, {"file": "docs/phases/evidence/phase0/spike2_tile_matrix.json", "path": "tile_shading_features", "op": "exists", "value": true}, {"file": "docs/phases/evidence/phase0/spike2_tile_matrix.json", "path": "tile_memory_heap_properties", "op": "exists", "value": true}]},
  "M0.7.7": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json", "path": "env", "op": "==", "value": "y700_device"}, {"file": "docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json", "path": "frames", "op": ">=", "value": 300}, {"file": "docs/phases/evidence/phase0/spike3b_y700_d3d9_telem.json", "path": "queries.guest_requested_occlusion_query", "op": "exists", "value": true}]},
  "M0.7.8": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json", "path": "env", "op": "==", "value": "y700_device"}, {"file": "docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json", "path": "new_game_clean", "op": "==", "value": true}, {"file": "docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json", "path": "guest_mission_flag_writes", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/spike3a_y700_s00_roman1.json", "path": "pass", "op": "==", "value": true}]},
  "M0.7.9": {"tag": "Y700-DEVICE", "required_files": ["docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json", "path": "env", "op": "==", "value": "y700_device"}, {"file": "docs/phases/evidence/phase0/m0_7_9_3ep_save_compat_y700.json", "path": "pass", "op": "==", "value": true}]},
  "M0.8.1": {"tag": "EXIT-GATE", "required_files": ["docs/phases/evidence/phase0/phase0_decision_log.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/phase0_decision_log.json", "path": "decisions", "op": "contains_all", "value": ["heap2_tile_memory_active", "vk_qcom_tile_shading_active", "occlusion_query_issued_positive", "gamma_ramp_lut_active", "eco_watts_target", "bypass_active_verified", "gates_v2_ssot_locked", "s00_bot_flaky_risk_status", "single_device_hil_cooldown_verified"]}]},
  "M0.8.2": {"tag": "EXIT-GATE", "required_files": ["docs/phases/evidence/phase0/sha256sums.txt"], "json_assertions": []},
  "M0.8.3": {"tag": "EXIT-GATE", "required_files": ["docs/phases/evidence/phase0/phase0_audit_final.json"], "json_assertions": [{"file": "docs/phases/evidence/phase0/phase0_audit_final.json", "path": "unchecked_count", "op": "==", "value": 0}, {"file": "docs/phases/evidence/phase0/phase0_audit_final.json", "path": "invalid_checked_count", "op": "==", "value": 0}]}
}
```

### 4.4 审计输出 JSON 示例（`phase0_audit_mac_host.json`）

```json
{
  "schema_version": "2.1",
  "scope": "MAC-HOST",
  "strict": false,
  "gates_file_valid": true,
  "total_checkboxes": 46,
  "registry_entries": 46,
  "registry_bijection_ok": true,
  "in_scope_total": 34,
  "checked_count": 34,
  "unchecked_count": 0,
  "invalid_checked_count": 0,
  "sha256_mismatches": [],
  "exit_code": 0
}
```

---

## 第 5 节：Phase 0 退出门禁与 Phase A Go/No-Go 决策树

### 5.1 Spike 1 / 2 / 3 三路分支裁定决策树

```mermaid
flowchart TD
    S1["Spike 1: Eco Unplugged 1Hz 实测"] --> S1A{"mean_w <= 6.5W?"}
    S1A -- 是 --> S1_OK["锁定 Eco < 6.5W (主门禁)"]
    S1A -- 否 --> S1B{"优化后 <= 7.0W?"}
    S1B -- 是 --> S1_C["启用 Contingency: Eco < 7.0W (RISK-01)"]
    S1B -- 否 --> S1_NO["NO-GO: 排查面板/后台底噪后重测"]

    S2["Spike 2: 0x8034A01F 60项矩阵 + 3槽实绑"] --> S2A{"max slots_fit_heap2 >= 1?"}
    S2A -- 是 --> S2_HYB["Hybrid Heap[2] (1-3槽) + Type[9] (DEC-02)"]
    S2A -- 否 --> S2_FB["干净回落 Type[9] + 默认外围 FDM (RISK-02)"]

    S3["Spike 3A/3B: roman1 + D3D9 遥测"] --> S3A{"guest_requested_occlusion_query?"}
    S3A -- true --> S3_OCC["Phase C 启用 OCC_TELEM 门禁"]
    S3A -- false --> S3_NOOCC["禁伪造查询; 保持非门控 (GAP-P2-02)"]
    S3 --> S3B{"gamma_set_non_identity > 0?"}
    S3B -- 是 --> S3_GAM["Phase C 实现 256 项 LUT (GAP-P2-01)"]
    S3B -- 否 --> S3_NOGAM["保持桩或低优先级 (P2)"]

    S1_OK & S1_C & S2_HYB & S2_FB & S3_OCC & S3_NOOCC & S3_GAM & S3_NOGAM --> GATE{"M0.8.3 --strict exit==0?"}
    GATE -- 是 --> GO["GO -> 进入 Phase A (WP-A1/A2/A3)"]
    GATE -- 否 --> BLOCK["BLOCKED: 补齐未勾项或修复失效证据"]
```

### 5.2 `phase0_decision_log.json`（9 项冻结键）与 [y700_gates_v2.json](../y700_gates_v2.json) 回填规则

| 决策键（`decisions.<key>`） | 关联上游 ID | 允许取值 / 判定来源 | `y700_gates_v2.json` 回填动作 |
| :--- | :--- | :--- | :--- |
| `eco_watts_target` | `RISK-01`, `11.2 SOP` | `6.5`（保留 `7.0` `RISK-01` 预案；`方案A`：31 分钟双 USB-C 拔线热稳态实测延期至 Phase E `WP-E3`，Phase 0 由 `M0.7.4` 核验端侧预武装 + `CURRENT_NOW` 就绪） | 确认 `operating_modes.eco_battery.real_battery_watts_mean_max` 保持 `6.5`（预案 `7.0`） |
| `bypass_active_verified` | `DEC-03`, `DEC-06` | `true` / `false`（`方案A`：由 `M0.7.5` 真机插电 65s 1 Hz 状态机跃迁实测确认；手动关/开旁路对照延期至 Phase E `WP-E3`） | 确认 `operating_modes.bypass_turbo.requires_classification` |
| `heap2_tile_memory_active` | `DEC-02`, `RISK-02` | `hybrid_1slot` / `hybrid_2slot` / `hybrid_3slot` / `type9_fallback` | 替换 `spike_conditional_targets.heap2_tile_memory_active` 占位字符串 |
| `vk_qcom_tile_shading_active` | `DEC-02`, `RISK-02` | `true` / `false`（`tileShading==VK_TRUE` + per-tile draw） | 替换 `spike_conditional_targets.vk_qcom_tile_shading_active` |
| `occlusion_query_issued_positive` | `GAP-P2-02` | `true` / `false`（源自 `M0.7.7` 客体侧计数） | 替换 `spike_conditional_targets.occlusion_query_issued_positive` |
| `gamma_ramp_lut_active` | `GAP-P2-01` | `true` / `false`（源自 `M0.7.7` `gamma_set_non_identity`） | 替换 `spike_conditional_targets.gamma_ramp_lut_active` |
| `gates_v2_ssot_locked` | `DEC-10`, `DEC-11` | `true`（源自 `M0.1.1` / `M0.2.1`） | 冻结 `schema_version: "2.1.0"` 与 `baseline_commit` |
| `s00_bot_flaky_risk_status` | `RISK-05` | `pass_stable` / `mitigated_static_route` / `blocked` | 记录至 `bot_execution_policy` 备注供 Phase F `WP-F2` |
| `single_device_hil_cooldown_verified` | `RISK-06` | `true`（源自 `M0.7.1`） | 确认 `measurement_sop.pre_run_cooldown_gate` |

### 5.3 Phase 0 → Phase A 交接清单（放行前置）

1. **`M0.8.3` 终审退出码 `== 0`**，且 `phase0_audit_final.json` 与 `phase0_decision_log.json` 已归档。
2. **明确 Phase A `WP-A1`（`GAP-P0-11` / `DEC-01`）首动作**：先执行外部存档保险库备份迁移（防 `RC-26` 清空 `filesDir` 存档），**之后**再删除本地被 `.gitignore:121` 忽略的 `android/keystore/gta4_rp6_release.jks` 并移除 `build.gradle.kts:63-69` / `build_apk.sh:480-482` 硬编码口令。
3. **明确 Phase A `WP-A2`（`GAP-P0-12` / `GAP-P0-14`）首动作**：修复 `run_y700_multiscene.sh:123` `${1,,}` 等 Bash 4+/Linux-ism，改造 `run_all_local_gates.sh` / `run_trilogy_regression.py` 为直读 [y700_gates_v2.json](../y700_gates_v2.json)（`2.1.0`）的纯 Mac 单机 ADB `S00..S35` 门禁（彻底剔除 Lavapipe/Dozen/QEMU）。
4. **明确 Phase A `WP-A3`（`GAP-P2-12`）首动作**：补齐 `THIRD_PARTY_NOTICES.md` 并核查 FFmpeg 非 GPL 构建选项。
