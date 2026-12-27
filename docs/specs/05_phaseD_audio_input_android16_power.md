# 专题 05（对应 Phase A / D / E）：音频合规、Bink 视频、Y700 全模态交互、双马达、Android 16 运维与功耗温控

> 所属总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) | 玩家进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 5 章：【专项三】音频、Bink 视频、Y700 8.8 英寸全模态交互、双线性马达、Android 16 生命周期（16KB 对齐/签名）及真实功耗/热墙深度剖析

### 5.1 音频（OpenAL/AAudio/EAX/WMV 电台）与 Bink 视频深度审计

- **稳定性基石（已实证）**：DirectSound3D + EAX 2.0–4.0→OpenAL Soft EFX（`EFX=1`）、`AAUDIO_ERROR_DISCONNECTED` 自动重连线程（[`dsound_openal_shim.c#L624-L666`](../../runtime/audio/dsound_openal_shim.c#L624-L666)）、1.5ms PLL 拉取引擎，真机 5 场景全部达成 `underruns=0 / out_of_order=0 / deadlocks=0 / al_err=0`（`q_depth=7..10`）。WINMM 与 WMVCore/Independence FM FFmpeg 解码链路完备；Bink 16/16 `__stdcall` API 零拷贝输出 YUV420P/YUVA420P 至客户机 D3D9 着色器（BT.601/709 与 16:10 适配交由 RAGE 像素着色器完成）。
- **Android 音频合规红线缺失（`GAP-P0-08`）**：全 `android/app/src/**` 中 **`AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY`、`AudioDeviceCallback` 全部为 `0` 命中**。商业上线必须实现：
  1. 启动/恢复时申请 `AUDIOFOCUS_GAIN`，来电/语音助手/闹钟（`AUDIOFOCUS_LOSS` / `LOSS_TRANSIENT`）时优雅暂停或静音，通知音（`LOSS_TRANSIENT_CAN_DUCK`）时动态压低 `-12 dB`；
  2. 注册 `ACTION_AUDIO_BECOMING_NOISY` 广播，在蓝牙/USB-C 耳机拔出 **`< 100 ms`** 内静音防炸耳；
  3. 注册 `AudioDeviceCallback` 在音频路由切换时主动触发 AAudio 流无缝重开。
- **AAudio 延迟偏高与 Dolby Atmos (`dap`) 保护（`GAP-P1-11`）**：[`dsound_openal_shim.c#L575`](../../runtime/audio/dsound_openal_shim.c#L575) 在 Y700 上 5 种格式均遭 AAudio MMAP 拒绝（`status=-19`），被迫回退 `perfMode=10`、`burst=960`（`20ms`）、`cap=1924`（`40ms`），为目标延迟的 **5 倍**。应尝试 `SONIFICATION`/`MOVIE` + `AAUDIO_FORMAT_PCM_I16` FastMixer（且在 MMAP 不可用时移除硬编码 `setBufferCapacityInFrames(768)`）；并在送入 `dap` 前置 **`-1.0 dBTP` 软膝限幅器**，防止爆炸/枪战峰值引发系统音效泵浦失真。

### 5.2 Y700 8.8 英寸全模态交互、`MainActivity.kt` UI 接线审计与 MiSans 字库

**`MainActivity.kt` 全控件→底层 Native 接线真实审计表（`GAP-P1-04` / `GAP-P1-05` / `GAP-P1-12`）**：

| UI 控件 / 环境变量 | 位置 | 实际底层行为 | 审计结论 |
| :--- | :--- | :--- | :---: |
| `gyroSensSeek` | [`MainActivity.kt#L2302`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2302) | `touchProfile` 初始化后（`onCreate` 之后恒成立）优先读取 `touchProfile.gyro.sensX`，忽略启动器滑块 | 🔴 **被遮蔽** |
| `gyroMode` | [`MainActivity.kt#L2315`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2315) | 强制把 `ALWAYS_ON` 覆盖为 `AIM_ONLY`/`OFF` | 🔴 **逻辑覆写** |
| `scalePresetSpinner` / `upscalerSpinner` | [`jni_bridge.cpp#L3223-L3240`](../../android/app/src/main/cpp/jni_bridge.cpp#L3223-L3240) | `nativeSetDisplayConfig` 仅写原子变量，**从未调用** `gta4_d3d9_set_upscale_config()` / `refresh_env_config()` | 🔴 **局内活死** |
| `customPresetBox` (`aaSpinner`/`shadowSpinner`) | [`MainActivity.kt#L1645`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1645) | 永久设为 `View.GONE` | 🔴 **不可达** |
| `gpuPowerSpinner` | [`MainActivity.kt#L1838-L1844`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1838-L1844) | 监听器未实时刷新 `g_gpu_power_mode` / turbo / ADPF | 🔴 **局内活死** |
| `presetMode`（`nativeUpdateUiConfig`） | [`jni_bridge.cpp#L2077`](../../android/app/src/main/cpp/jni_bridge.cpp#L2077) | 直接执行 **`(void)presetMode;`** | 🔴 **参数丢弃** |
| `GTA4_HIGH_RES_SHADOWS=0` | [`jni_bridge.cpp#L2778-L2807`](../../android/app/src/main/cpp/jni_bridge.cpp#L2778-L2807) | `preset==0` 时未设=`1`、设为 `0` 反升至 **`2`**；`preset==1` 时未设=`2`、`=0`→`2`、`=1`→`3` | 🔴 **逻辑反转** |
| `GTA4_MAX_AF`（`nativeSetQualityTier`） | [`jni_bridge.cpp#L3167`](../../android/app/src/main/cpp/jni_bridge.cpp#L3167) vs [`d3d9_shim.c#L155-L188`](../../runtime/d3d9_bridge/d3d9_shim.c#L155-L188) | 运行时 `setenv("GTA4_MAX_AF")` 不调用 `gta4_d3d9_set_max_anisotropy_cap()`，`g_max_af_cached` 永不刷新 | 🔴 **活死开关** |
| `axisInvert` 与 `!dev.isVirtual` | [`MainActivity.kt#L650`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L650), [`#L2249`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2249); [`sdl_rp6_input.c#L516-L519`](../../runtime/input/sdl_rp6_input.c#L516-L519) | 正常映射 | 🟢 已打通 |

- **双 `aw-haptic-hv` 线性马达折叠（`GAP-P1-13`）**：[`sdl_rp6_input.c#L2678-L2690`](../../runtime/input/sdl_rp6_input.c#L2678-L2690) 在 Android 上跳过 `shape_and_push_rumble()`；[`MainActivity.kt#L717-L747`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L717-L747) 用 `maxOf(lowFreq, highFreq)` 将左右电机压成单发 `VibrationEffect.createOneShot()`，完全未使用 `VibratorManager.getVibratorIds()` 与 `CombinedVibration.startParallel()`。
- **三部曲按键 WTD 漏扫与旧字标（`GAP-P1-14` / `GAP-P2-06`）**：[`jni_bridge.cpp#L2818-L2824`](../../android/app/src/main/cpp/jni_bridge.cpp#L2818-L2824) 仅扫 `pc/textures/buttons_360.wtd`（`22KB`，10 哈希）与 `frontend_360.wtd`（`305KB`，1 哈希），漏掉 `update/pc/textures/buttons_360.wtd`（`844KB`）、`TLAD/pc/textures/frontend.wtd`（`306KB`）与 `TBoGT/pc/textures/frontend.wtd`（`307KB`）。[`rp6_glyphs.c#L1032`](../../runtime/d3d9_bridge/rp6_glyphs.c#L1032) 仍绘制 `sd_text("RP6", ...)`（注：关机顺序经核实安全——`jni_bridge.cpp:2953` 先关 `d3d9` 再于 `L2960` 关 `rp6`）。
- **圆角与 8.8 英寸平板人体工学（`GAP-P1-16` / `GAP-P2-09`）**：Y700 四角圆角实测 **`radius=22px`**，但 [`MainActivity.kt#L1275`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1275), [`#L1416`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1416) 未读取 `WindowInsets.getRoundedCorner()`；[`ui_ergonomics_audit.py#L37-L39`](../../tools/qa/ui_ergonomics_audit.py#L37-L39) 仍硬编码 RP6 `1920×1080`；[`rage_font.cpp#L500-L505`](../../runtime/native_overrides/rage_font.cpp#L500-L505), [`#L585`](../../runtime/native_overrides/rage_font.cpp#L585) 仍使用 5.5 英寸跨度钳制。

### 5.3 Android 16 生命周期、16 KB 对齐降级说明与零丢档签名迁移

- **`ANativeWindow` 残留竞态（`GAP-P0-10`）**：核实 [`jni_bridge.cpp#L2200-L2235`](../../android/app/src/main/cpp/jni_bridge.cpp#L2200-L2235) 中的 `nativeSurfaceDestroyed` **确实**在释放前调用了 `gta4_d3d9_notify_surface_changed` 与 `gta4_d3d9_wait_idle_for_surface_loss`，但存在两项明确残留漏洞：① 当 `g_active_presents == 0` 等待 **`1500 ms` 超时**时（`L2213-2232`），代码仍直穿执行 `ANativeWindow_release(old_win)`；② `gta4_android_get_native_window()`（`L1691-1697`）释放 `g_state_mutex` 后返回未 `ANativeWindow_acquire` 的裸指针。修复必须强制引用计数配对并禁止超时直穿释放。
- **16 KB ELF 页对齐审计与降级说明（`GAP-P2-11`，由原 `GAP-P0-07` 降级）**：双 APK 内 9 个 `.so` 中确有 **7/9 为 `0x1000`（4 KB）对齐**（`libc++_shared.so` 与 `libopenal.so` 为 `0x4000`；`libgta4recomp.so`、`libSDL2.so`、`libdxvk_d3d9.so`、`libfile_redirect_hook.so`、`libgsl_alloc_hook.so`、`libhook_impl.so`、`libmain_hook.so` 为 `0x1000`），且 [`build_apk.sh#L476`](../../tools/android/build_apk.sh#L476) 执行 `zipalign -f -p 4`。但经工程评审核实：[`AndroidManifest.xml#L37`](../../android/app/src/main/AndroidManifest.xml#L37) 为 **`extractNativeLibs="true"`**，[`build.gradle.kts#L99`](../../android/app/build.gradle.kts#L99) 为 **`useLegacyPackaging = true`**（`.so` 压缩存储、安装时解压，非直接从 APK `mmap`），且目标 `TB323FU` 运行 **4 KB 内核页**、项目不上应用商店。因此当前 **零运行时阻断**，降级为 **P2 前瞻兼容项 `GAP-P2-11`**（未来重编时统一加 `-Wl,-z,max-page-size=16384` 并清理废弃 hook `.so`）。
- **签名密钥轮换与零丢档迁移（`GAP-P0-11` / `RC-26`）**：`gta4_rp6_release.jks`（已于 Phase A 销毁） 与 [`build.gradle.kts#L63-L69`](../../android/app/build.gradle.kts#L63-L69) / [`build_apk.sh#L478-L482`](../../tools/android/build_apk.sh#L478-L482) 的明文口令必须清除并改用外部保密 `gta4_y700_local.jks`。**关键防丢档步骤**：因 [`MainActivity.kt#L2347-L2348`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2347-L2348)、[`#L2561-L2565`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2561-L2565) 将存档放在私有 `filesDir`、缓存放在 `cacheDir`，首次“卸载旧签包重装”**会清空玩家全部数据**。执行顺序强制为：
  1. 运行 `tools/android/migrate_y700_userdata.sh --export` 将 `filesDir/gta4_docs/` 与 prefs 导出至 **`<GameDir>/_y700_userdata/saves/`** 并校验 SHA-256 清单；
  2. 将 `<GameDir>/_y700_userdata/saves/` 设为正式规范化外部存档保险库（卸载重装不丢失）；
  3. 确认备份完整后再卸载旧签包、安装新签包并运行 `--import` / 自动挂接复核 SHA-256。

### 5.4 PGO/BOLT 零产物、动态刷新率、真旁路判定与 `ADPF` 温控体系

- **PGO + BOLT 缺失（`GAP-P1-15`）**：全仓库实测 `0` 个 `.profraw`/`.profdata`/`.fdata`。移至 **Phase E**（待核心修复稳定后）采集 IV+TLAD+TBoGT 5 分钟混合剖面生成 BOLT `.so`，并同步归档**未 strip `.so` 与 `build-id` 符号映射**。
- **合成估算、旁路误判与热悬崖（`GAP-P0-09` / `RC-25`）**：
  - [`jni_bridge.cpp#L1060-L1085`](../../android/app/src/main/cpp/jni_bridge.cpp#L1060-L1085) 的 `EstimateSm8850pBypassBoardWatts()` 捏造了旁路功耗；同时 `star_junction_day` 日志标 `bypass=1` 却伴随 **`batt_w=3.940 W`** 放电，证实仅凭 `BATTERY_STATUS_NOT_CHARGING + plugged` 无法区分真旁路与充满/保护上限。[`MainActivity.kt#L1126-L1128`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L1126-L1128) 在读不到瞬时值时会退回 `CURRENT_AVERAGE`，**严禁无标记混用**。
  - **v2.0 统一能效与调度规格**（阈值统一见第 8.2 节与 [`y700_gates_v2.json`](../y700_gates_v2.json)）：
    1. **动态刷新率匹配**：废弃硬编码 `modeId=5/4/1`（防 ZUI OTA 后 ID 变化），沿用 [`MainActivity.kt#L2120-L2150`](../../android/app/src/main/java/com/gta4recomp/MainActivity.kt#L2120-L2150) 机制按 `3040×1904` + `|hz - target| < 0.5` 动态选取模式并联动 `Surface.setFrameRate(FIXED_SOURCE)`。
    2. **`ADPF` HintSession 主导**：优先使用 [`jni_bridge.cpp#L177-L308`](../../android/app/src/main/cpp/jni_bridge.cpp#L177-L308) 已 `dlsym` 的 `APerformanceHintManager` / `AThermal_getThermalHeadroom()` 向系统报告帧工作时长，替代易与内核热管理对抗的硬绑 `CPU7/CPU6` 策略（仅对后台解压/编码 worker 保留软 `0x3F` 排除掩码）。
    3. **真旁路多信号校验**：优先探测 Lenovo 厂商旁路属性或 USB 输入传感器，并强制校核 **`|I_batt| < 50 mA` 且持续放电 `< 0.25 W`** 方可标记 `BYPASS_ACTIVE`；否则归类 `PLUGGED_SUPPLEMENTAL_DRAIN` 并回落 `Balanced`/`Eco` 热保护。

### 5.5 产品化韧性、内存预算、存储 I/O、缓存版本化与崩溃符号化运维体系（`GAP-P1-18` / `GAP-P2-12`）

| 运维维度 | 当前缺口 | v2.0 工程设计与量化指标 |
| :--- | :--- | :--- |
| **原生崩溃收集与符号化** | 仓库 `0` crashpad/breakpad/tombstone；BOLT 后无符号归档 | 注册 `sigaction`（`SIGSEGV/SIGABRT/SIGILL/SIGBUS`）异步安全写入 `<GameDir>/_y700_userdata/crashes/`（记录 guest `EIP`、活跃 `scrThread`、ARM64 `PC/LR/x28`、ELF `build-id` 及最后 64 条 D3D9/Vk 面包屑）；启动时读取 `ActivityManager.getHistoricalProcessExitReasons()`；归档未 strip `.so` 与 BOLT 映射；KPI **`>= 99.5%` 无崩溃会话率**、`0` ANR |
| **内存预算与后台回收** | 无显式 PSS 上限；未接 `onTrimMemory()` | `12/16 GiB` 设备预算：4 GiB 客户机窗口实际驻留 PSS **`<= 2.1 GiB`** + Vulkan 显存/缓冲 **`~900 MiB`** + 音频/字体/缓存 **`~250 MiB`** = **常态目标 `<= 3.3 GiB` / 硬上限 `3.8 GiB`**；监听 `onTrimMemory(TRIM_MEMORY_RUNNING_LOW / UI_HIDDEN)` 立即触发 `gta4_stream_trim_free_pages()` |
| **存储 I/O 与权限体验** | `20.74 GiB` 依赖 `MANAGE_EXTERNAL_STORAGE`（[`AndroidManifest.xml#L10`](../../android/app/src/main/AndroidManifest.xml#L10)），无拒权引导与吞吐基线 | 建立 UFS 4.0 直读 POSIX `pread` 基线（顺序 **`>= 800 MB/s`**、随机 64 KB `p99 < 0.5 ms`）；避开高开销 FUSE 代理；拒权时弹出清晰权限说明页（zero ANR）；SAF 仅用于 Independence FM 音乐导入与存档导出 |
| **缓存键与存档版本管理** | OTA 更新驱动后无明确 UUID 失效体验；存档缺版本滚动快照 | `.g4spv`/`.g4vk` 头部强绑定 `{kTranslatorAbi, vendorID, deviceID, driverVersion, pipelineCacheUUID[16]}`，任一变化自动安全清空并弹可视化重建进度条；`GTA4RP6C` v2 容器向后兼容 + 滚动 **5 份 `.bak`** 快照 |
| **法务与第三方开源合规** | 仓库无 `LICENSE`/`NOTICE` | 交付 `THIRD_PARTY_NOTICES.md`（[`build_ffmpeg.sh#L4`](../../tools/android/build_ffmpeg.sh#L4) 确认 LGPLv2.1+ 非 GPL、OpenAL Soft LGPLv2+、SDL2、DXVK、zlib-ng、MiSans 字体及 Clean-Room 声明） |

---
