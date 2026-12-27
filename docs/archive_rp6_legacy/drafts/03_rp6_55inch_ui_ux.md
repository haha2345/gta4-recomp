# Retroid Pocket 6（5.5 英寸 1080p）小屏 UI/HUD 人体工学、MiSans 字体管线与掌机 UX 架构规范

> **适用目标**：`Grand Theft Auto IV: The Complete Edition`（v1.2.0.59：GTA IV 本体 + *The Lost and Damned* [TLAD] + *The Ballad of Gay Tony* [TBoGT]）原生静态重编译 Android ARM64 移植版  
> **目标硬件**：Retroid Pocket 6（5.5 英寸 1920×1080 60Hz AMOLED，401 PPI，有效显示尺寸约 121.8 mm × 68.5 mm，Snapdragon 8 Gen 2 / Adreno 740，Hall 摇杆 + 线性霍尔 L2/R2 扳机，6 轴 IMU 陀螺仪，线性马达，`[FW: Retro]` 任天堂丝印 ABXY vs `[FW: Xbox]` 模式，Android 13）  
> **文档范围**：只读实证基线、5.5 英寸物理人体工学与小屏 HUD 重排、`MiSans + MiSans Latin` 高 DPI 排版管线、RP6 操控/触觉/生命周期/触摸增强，以及原生 Kotlin 启动器设计。

---

## 1. 现状实证调研与资产基线（只读核验）

在制定任何 UI 缩放与字体替换方案之前，本文档对 `d:\BaiduNetdiskDownload\Grand Theft Auto IV-TCE` 原始数据文件及 `D:\BaiduNetdiskDownload\wushuang7\dw8-recomp` 已验证的 RP6 掌机工程实现进行了只读解析与核验。

### 1.1 GTA IV UI 布局与色彩配置文件结构

| 配置文件路径 | 关键结构与实测内容 | 对 RP6 移植的关键影响 |
| :--- | :--- | :--- |
| `common/data/hud.dat` | 共 202 行，分 `[HD]` 与 `[CRT]` 两节；定义归一化屏幕坐标 `pos(x,y)`、尺寸 `size(w,h)`、颜色索引及 `alpha`。注意 Rockstar 原生拼写为 `HUD_SUBITILES`（非 `SUBTITLES`）。 | 所有 HUD 均基于归一化坐标与缩放系数驱动，可通过 VFS 虚拟覆盖层非破坏性注入 RP6 掌机尺寸与安全区偏移。 |
| `common/data/hudColor.dat` | 共 167 行，定义 73 组 `[HD]`/`[CRT]` 调色板（如 `HUD_COLOUR_PURE_WHITE 255,255,255`、`HUD_COLOUR_WHITE 225,225,225`、`HUD_COLOUR_RED 153,69,69`、`HUD_COLOUR_GREEN 87,124,88`、`HUD_COLOUR_BLUE 74,148,160`、`HUD_COLOUR_YELLOW 206,169,13`、`HUD_COLOUR_MENU_YELLOW 240,160,0`）。 | `HUD_COLOUR_WHITE` 实际为 `225` 灰白，`HUD_COLOUR_GREEN`/`BLUE` 饱和度偏暗；在 5.5 英寸 AMOLED 强光环境下需配合高对比度半透明深色底衬（Pill）与阴影增强可读性。 |
| `common/data/radiohud.dat` & `RadioLogo.dat` | `radiohud.dat` 声明 4 个纹理容器（`radio_hud_colored`、`radio_hud_noncolored`、`radio_hud_colored_eflc`、`radio_hud_noncolored_eflc`）与全部 23 个电台（`RADIO_0 BEAT_95` 至 `RADIO_22 RAMJAMFM`）的 `VISIBEL AREA` 与 HD/CRT Y 偏移；`RadioLogo.dat` 定义车载顶部电台条尺寸 `RADIO_PREF_CAR_LOGO_SIZE = 0.120, 0.090` 与持续时间 `1500 ms`。 | 顶部横向滚动电台 Logo 在 5.5 英寸屏上切换效率低且缺乏当前曲目名；可复用上述 4 个 WTD 纹理容器直接构建径向电台轮盘，无需额外美术资源。 |
| `common/data/fonts.dat` & `fonts_j.dat` | 基于 `[RESOLUTION] 512,488` 定义 `[BUTTONS]`（46 个按键/图标槽位，基础宽 `22/29/30/58`）、`[RADAR_BLIP]`（`29`）、`FONT_ID 0`（`font1.dds`，`MAINFONT 0..134`, `SUBFONT_1 134..150`, `COMMON_FONT 150..208`）、`FONT_ID 1`（`font3.dds`）、`FONT_ID 3`（`font2.dds`）及 `[PROP]` 比例字宽表；`fonts_j.dat` 额外定义 `FONT_ID 2`（`FONT4.DDS`）及双字节等宽字段 `[JAPANESE_SUBFONT_1_WIDTH] 39`。 | 现行系统仅能靠 `[PROP]` 调整西文/符号间距，`GTA4.CHS.asi` 在运行时强行劫持并按固定方框渲染汉字；原生重构需直接向 `CFont` 提供 UTF-16LE 精确比例字宽与基线度量。 |
| `common/data/frontend_360.dat` & `frontend_menus.xml` | 346 行前端菜单配置，包含主菜单文本（`MID_middle_text_size 0.430, 0.665`、`MID_2nd_menu_middle_text_size 0.338, 0.514`、`MID_spacing_between_middle_text 0.043, 0.043`）、右下角提示（`HLP_help_text_size 0.246, 0.350`）、大地图图例（`MAP_legend_text_size 0.338, 0.514`、`MAP_legend_blip_size 0.024, 0.033`）、手柄图解（`CNT_controller_graphic_size 0.430, 0.568`、`CNT_controller_text_size 0.246, 0.350`）。 | 5.5 英寸屏上 `HLP_help_text_size`（`0.246`）与 `CNT_controller_text_size`（`0.246`）在 1080p 下过小，必须同步纳入 1.25x/1.40x 掌机缩放覆盖范围。 |

### 1.2 现有字体包、本地化文本与 WTD 纹理字典盘点

1. **MiSans 字体资产包（根目录）**：
   - `MiSans.zip`（96 项）：包含 `MiSans/ttf/` 与 `MiSans/otf/` 各 10 个字重（Thin / ExtraLight / Light / Normal / Regular / Medium / Demibold / Semibold / Bold / Heavy）及可变字体 `MiSansVF.ttf`。其中 `MiSans-Medium.ttf` 为 `8,103,840 B`，`MiSans-Demibold.ttf` 为 `8,066,052 B`。
   - `MiSans_Latin.zip`（100 项）：包含 `MiSans Latin/ttf/` 与 `MiSans Latin/otf/` 各 10 个字重及 `MiSansLatinVF.ttf`。其中 `MiSansLatin-Medium.ttf` 为 `220,696 B`，`MiSansLatin-Bold.ttf` 为 `219,068 B`。
2. **三部曲 GXT 与游戏内网页文本覆盖统计（`plugins/GTA4.CHS/` 与 6 个 `american.gxt`）**：
   - `plugins/GTA4.CHS/char_table.dat`（`14,072 B`）：4 字节小端序总数头 `3,517`（`0x0DBD`），后接 `3,517` 个 UTF-32 码点（`3,499` 个 CJK 统一汉字 + `18` 个全角标点/符号：`— 、 。 〇 《 》 「 」 『 』 ！ ， － ： ； ？ Ａ ～`）。
   - `plugins/GTA4.CHS/whm_table.dat`（`780,676 B`）：4 字节小端序条目数 `5,388`，后接 `5,388` 组 `(hash_u32, offset_u32)` 索引（`43,104 B`），随后 4 字节字符串池长度 `737,564 B` 与 Null 结尾 UTF-8 字符串池（`4 + 43,104 + 4 + 737,564 = 780,676 B`）。共含 `3,264` 个去重字符（其中 `3,154` 个 CJK 汉字），覆盖游戏内 Tw@ 网吧网页与 LCPD 警用电脑数据库。
   - **6 个 `american.gxt` 扫描结果**（`0x00100004` / `TABL` / `TKEY` / `TDAT` UTF-16LE 格式）：
     - `update/common/text/american.gxt`：`2,978,172 B`，524 个子表，59,634 条目，3,175 个去重字符（3,049 个汉字）；基础版 `common/text/american.gxt` 为英文原版（59,637 条目，110 字符）。
     - `update/TLAD/common/text/american.gxt`：`820,620 B`，142 个子表，18,557 条目，2,487 个去重字符（2,383 个汉字）；基础版 `TLAD/common/text/american.gxt`（18,557 条目，94 字符）。
     - `update/TBoGT/common/text/american.gxt`：`995,460 B`，163 个子表，23,910 条目，2,627 个去重字符（2,518 个汉字）；基础版 `TBoGT/common/text/american.gxt`（23,911 条目，99 字符）。
   - **全量字符合集与缺口诊断**：6 个 GXT + `whm_table.dat` 合计 **`3,639` 个去重字符**（含 `3,496` 个 CJK 汉字）。虽然当前汉化补丁范围内无缺失汉字（`char_table.dat` 含 3 个冗余汉字），但存在 **49 个非 ASCII 非 CJK 字符**需要特别注意：除常见中文标点与西欧变音符（`¡ © ® · à á ç è é ê í ï ñ ó õ ú û ü`）及全角空格 `U+3000`、不换行空格 `U+00A0` 外，Rockstar 英文残余文本中夹带了 **7 个 CP1252 扩充码位**（`0x85` 省略号、`0x92` 右单引号、`0x93/0x94` 双引号、`0x96/0x97` 短/长破折号、`0x99` 商标符 `™`）以及 **236 种 `~...~` 控制令牌**（含 `~PAD_A~` 等 46 个手柄按键令牌与 21 个颜色/格式短令牌 `~r~ ~g~ ~b~ ~y~ ~w~ ~n~ ~1~` 等）。此外，`custom_translations.json` 含 52 条增强菜单翻译。
3. **WTD 纹理字典（`RSC8` 魔数 `0x05435352, ver=8`）与现有 RP6 工具**：
   - `update/pc/textures/fonts.wtd`（压缩 `2,434,859 B`，解压 `18,878,464 B`）：含 `font1.dds`（`1024×1024 DXT5`）、`font3.dds`（`1024×1024 DXT5`）、`font_chs.dds`（`4096×4096 DXT5`，物理区 `16,777,216 B`）。在 DXT5 压缩下，4096×4096 的 `font_chs.dds` 细小笔画边缘易产生 4×4 色块量化噪点与 Alpha 锯齿光晕。
   - `update/pc/textures/buttons_360.wtd`（压缩 `844,226 B`，328 张纹理：224 张 `DXT5` + 104 张无损 `A8R8G8B8` `0x15`）：包含原版 `a_butt.dds` 等与 `switch_*`、`ps3/4/5_*`、`xbone_*`、`xsx_*`、`sc_*`、`sd_*` 多套按键集及 `1024×1024` 控制器图解；`pc/textures/frontend_360.wtd`（37 张纹理）包含 `512×512` `controller.dds`。
   - `tools/build_rp6_ui.py` 与 `tools/patch_rp6_gxt.py` 已实现了基于 Retroid Pocket 6 物理丝印（底 `B`/右 `A`/左 `Y`/顶 `X`）的静态 WTD 纹理烘焙与 GXT 文本替换（如将 `"Xbox 360"` 替换为 `"RP6"`），但静态修改磁盘文件无法随 `persist.sys.gamepad.type` 运行时热切换。

### 1.3 可继承的 `dw8-recomp` RP6 成熟 UX 模式

通过审阅 `D:\BaiduNetdiskDownload\wushuang7\dw8-recomp\android\app\src\main\java\com\dw8recomp\MainActivity.kt` 与 `runtime/d3d9_bridge/rp6_glyphs.c`，以下经过真机验证的架构模式将直接继承并升级到 `gta4-recomp`：
1. **防双重反转（Double-Inversion）键位识别**：通过反射读取 `android.os.SystemProperties.get("persist.sys.gamepad.type", "") == "0"` 判定 `[FW: Retro]` 与 `[FW: Xbox]`，结合设备 VID `0x2022` / `"Retroid Pocket"` 判定，采用 `val swap = userSwap xor hwRetroSwap` 映射逻辑按钮，彻底杜绝用户勾选交换与固件层交换叠加导致的反转失效。
2. **动态运行时图标替换与 SDF 兜底**：参考 `rp6_glyphs.c` 的思路，支持 `[FW: Retro]` / `[FW: Xbox]` / `Original` 运行时热切换（无需重启游戏或改写磁盘 WTD）。
3. **沉浸全屏与防误触机制**：Android 13 `OnBackInvokedCallback` 双击返回呼出控制浮层、`SurfaceHolder.Callback` 尺寸去重防 Swapchain 抖动、32 dp × 190 dp 居中左右边缘 `systemGestureExclusionRects` 手势排除区、以及前后台切换时 `releaseHeldControls()` 防卡键。
4. **原子级存档导入导出**：`.tmp -> FileOutputStream.fd.sync() -> .bak -> renameTo()` 原子提交协议，以及内部存储 + TF 卡（`/storage/XXXX-XXXX`）`StorageManager` URI 解析。

---

## 2. 5.5 英寸 1080p（401 PPI）物理人体工学与小屏 UI 适配规范

### 2.1 物理光学与视觉人体工学数学模型

Retroid Pocket 6 的 5.5 英寸 16:9 AMOLED 面板具备极高的像素密度，但物理视面积仅为传统 27 英寸桌面 1080p 显示器的 **4.15%**（边长仅约 1/5）：

- **面板几何尺寸**：
  $$\text{Width} = 5.5 \times \frac{16}{\sqrt{16^2+9^2}} \times 25.4 \approx \mathbf{121.76\text{ mm}},\quad \text{Height} = 5.5 \times \frac{9}{\sqrt{16^2+9^2}} \times 25.4 \approx \mathbf{68.49\text{ mm}}$$
- **像素物理尺度**：
  $$\text{PPI} = \frac{\sqrt{1920^2 + 1080^2}}{5.5} \approx \mathbf{400.53\text{ PPI}},\quad 1\text{ px} = \frac{68.49}{1080} = \mathbf{0.06342\text{ mm/px}}\quad (\mathbf{15.77\text{ px/mm}})$$
- **掌机典型视距（$D = 28 \sim 35\text{ cm}$，基准取 $30\text{ cm}$）角分辨率**：
  $$\theta(1\text{ px}) = 2 \arctan\left(\frac{0.06342}{2 \times 300}\right) \times \frac{180 \times 60}{\pi} \approx \mathbf{0.727\text{ arcmin/px}}\quad (28\text{ cm}: 0.779',\ 35\text{ cm}: 0.623')$$
- **ISO 9241-303 与移动掌机可读性阈值**：
  - **一级关键文本**（剧情字幕、左上角按键教学提示、任务目标、手机短信/来电正文）：要求视觉张角 $\ge 22'\text{–}26'$（字符高度 $\ge 1.90\text{–}2.20\text{ mm}$），对应 1080p 屏幕像素高度必须达到 **`30–34 px`**。
  - **二级常驻/瞬时 HUD 文本**（金钱、弹药、通缉星级、街道/区域/载具名称、任务计数器、手机角标数字）：要求视觉张角 $\ge 17'\text{–}20'$（字符高度 $\ge 1.52\text{–}1.65\text{ mm}$），对应 1080p 像素高度至少达到 **`24–26 px`**。

### 2.2 `hud.dat` 与 `frontend_360.dat` 全元素审计与 Before / After 映射表

在 GTA IV 的 `hud.dat [HD]` 规范下，文本项 `size(sx, sy)` 中的 `sy` 直接决定字符框名义渲染高度（经引擎基准比例系数折算后，原版 `HUD_SUBITILES sy=0.535` 在 1080p 下实际字高仅约 `23 px` = `1.46 mm`，`HUD_HELP_MESSAGE sy=0.420` 仅约 `18 px` = `1.14 mm`，`HUD_PHONE_MESSAGE_NUMBER sy=0.264` 甚至不足 `12 px` = `0.76 mm`——在 5.5 英寸屏幕上处于不可读或严重疲劳状态）。

以下为 **RP6 掌机标准预设（`1.25x [RP6 Default]`）** 相对于原版 `[HD]` 的精确非破坏性覆盖规格（所有数值同时受运行时全局 UI 缩放滑块 `1.0x [Original] / 1.25x [RP6 Default] / 1.40x [Large]` 调控）：

| 元素标识符（`hud.dat` / `frontend_360.dat`） | 原版 `[HD]` Pos `(x,y)` | 原版 `[HD]` Size `(w,h)` | 原版 1080p 估算字高/图高 | RP6 Default (`1.25x`) Pos `(x,y)` | RP6 Default (`1.25x`) Size `(w,h)` | 缩放倍数 | 1080p 实得像素 / 物理高度 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `HUD_SUBITILES` | `0.500, 0.952` | `0.355, 0.535` | ~23 px (1.46 mm) | `0.500, 0.938` | `0.480, 0.722` | **1.35x** | **31–33 px** (1.97–2.09 mm) |
| `HUD_HELP_MESSAGE` | `0.072, 0.055` | `0.270, 0.420` | ~18 px (1.14 mm) | `0.058, 0.052` | `0.415, 0.650` | **1.55x** | **30–32 px** (1.90–2.03 mm) |
| `HUD_HELP_MESSAGE_ICON` | `0.005, 0.008` | `0.046, 0.060` | ~38 px | `0.006, 0.008` | `0.058, 0.075` | **1.25x** | **48 px** (3.04 mm) |
| `HUD_RADAR` | `0.064, 0.745` | `0.161, 0.211` | ~228 px 高 | `0.056, 0.728` | `0.185, 0.243` | **1.15x** | **262 px** (16.6 mm 直径) |
| `HUD_RADAR_BLIP_SIZE` | `0.000, 0.000` | `0.060, 0.041` | ~26 px | `0.000, 0.000` | `0.075, 0.052` | **1.25x** | **33 px** (2.09 mm) |
| `HUD_MAP_BLIP_SIZE` | `0.000, 0.000` | `0.016, 0.009` | ~10 px | `0.000, 0.000` | `0.024, 0.014` | **1.50x** | **15–18 px** (暂停地图) |
| `HUD_WANTED_FRONT` / `BACK` | `0.929, 0.032` | `0.294, 0.466` | ~21 px | `0.942, 0.035` | `0.368, 0.583` | **1.25x** | **26 px** (1.65 mm) |
| `HUD_CASH` | `0.929, 0.055` | `0.294, 0.466` | ~20 px | `0.942, 0.066` | `0.368, 0.583` | **1.25x** | **25 px** (1.59 mm) |
| `HUD_AMMO` | `0.929, 0.030` | `0.294, 0.466` | ~20 px | `0.942, 0.035` | `0.368, 0.583` | **1.25x** | **25 px** (1.59 mm) |
| `HUD_WEAPON_ICON` | `0.936, 0.025` | `0.150, 0.113` | ~122 px 宽 | `0.942, 0.028` | `0.168, 0.127` | **1.12x** | **137 px 宽** |
| `HUD_AREA_NAME` | `0.929, 0.872` | `0.418, 0.595` | ~25 px | `0.942, 0.862` | `0.460, 0.655` | **1.10x** | **28 px** (1.78 mm) |
| `HUD_STREET_NAME` | `0.929, 0.912` | `0.418, 0.595` | ~25 px | `0.942, 0.908` | `0.460, 0.655` | **1.10x** | **28 px** (1.78 mm) |
| `HUD_VEHICLE_NAME` | `0.929, 0.832` | `0.418, 0.595` | ~25 px | `0.942, 0.816` | `0.460, 0.655` | **1.10x** | **28 px** (1.78 mm) |
| `HUD_PHONE_MESSAGE_ICON` | `0.106, 0.716` | `0.040, 0.028` | ~30 px | `0.098, 0.692` | `0.052, 0.036` | **1.30x** | **39 px** |
| `HUD_PHONE_MESSAGE_NUMBER` | `0.101, 0.721` | `0.211, 0.264` | ~12 px | `0.093, 0.696` | `0.422, 0.528` | **2.00x** | **24 px** (1.52 mm) |
| `HUD_MISSION_CLOCK` | `0.929, 0.030` | `0.294, 0.466` | ~20 px | `0.942, 0.035` | `0.382, 0.606` | **1.30x** | **26 px** (1.65 mm) |
| `HUD_MISSION_COUNTER_NAME_1..4` | `0.932, 0.220` | `0.328, 0.550` | ~23 px | `0.942, 0.220` | `0.394, 0.660` | **1.20x** | **28 px** (1.78 mm) |
| `HUD_WEAPON_CROSSHAIR` | `0.500, 0.500` | `0.020, 0.027` | ~29 px | `0.500, 0.500` | `0.026, 0.035` | **1.30x** | **38 px** (准星更清晰) |
| `HUD_WEAPON_DOT` | `0.500, 0.500` | `0.002, 0.002` | ~2 px | `0.500, 0.500` | `0.0035, 0.0035` | **1.75x** | **4 px** (防 401 PPI 下丢失) |
| `HUD_LOWERRIGHT_MESSAGE` | `0.629, 0.672` | `0.418, 0.595` | ~25 px | `0.629, 0.660` | `0.480, 0.684` | **1.15x** | **29 px** (1.84 mm) |
| `HLP_help_text_size` (`frontend`) | `0.903, 0.841` | `0.246, 0.350` | ~15 px | `0.925, 0.855` | `0.344, 0.490` | **1.40x** | **24 px** (1.52 mm) |
| `MAP_legend_text_size` (`frontend`) | `0.094, 0.179` | `0.338, 0.514` | ~22 px | `0.075, 0.165` | `0.423, 0.643` | **1.25x** | **28 px** (1.78 mm) |
| `CNT_controller_text_size` (`frontend`) | `0.277 / 0.715` | `0.246, 0.350` | ~15 px | `0.255 / 0.745` | `0.344, 0.490` | **1.40x** | **24 px** (1.52 mm) |

> **VFS 非破坏性注入机制**：运行时 VFS 虚拟文件系统拦截 `common/data/hud.dat`、`frontend_360.dat` 与 `RadioLogo.dat` 的读取请求，根据启动器中的 UI 缩放预设（`1.0x / 1.25x / 1.40x`）在内存中动态生成覆盖文本流；当选择 `1.40x [Large]` 时，所有文本项在 `RP6 Default` 基础上再乘以 `1.12x`（并由安全区钳制器约束在 `[0.045..0.955]` 内，确保绝不溢出 16:9 屏幕边缘）。

### 2.3 GTA IV 核心小屏痛点专项解决方案

#### (a) Niko 手机视口与游戏内互联网（`whm` Tw@ 网吧 / LCPD 警用电脑）
GTA IV 的手机屏幕和 `whm` 网页均以 3D/2D 固定像素尺寸渲染，在 5.5 英寸屏幕上字号仅约 11–14 px，是掌机游玩最大痛点：
1. **运行时掌机手机放大视口（Handheld Enlarged Phone Viewport）**：
   - 原生 C++ 钩子监听 RAGE 手机状态机（`CPhoneInfo::m_State != PHONE_STATE_IDLE` 或屏幕右下角手机 RenderTarget 激活标志）。
   - 当手机弹出时，自动将手机 2D/3D 投影矩阵按 **`1.40x`**（Large 模式 **`1.55x`**）缩放，并将手机基准锚点从屏幕极右下角向内左上平移 `Δ(-0.045, -0.055)`，使手机屏幕有效物理高度从 `~16 mm` 提升至 `~23 mm`，短信与联系人文本达到 **`24–28 px`**（`1.52–1.78 mm`）。
   - 若正在播放驾驶 HUD 或字幕，自动抑制字幕与手机框垂直重叠（字幕上移或左避让 `Δx = -0.08`）。
2. **`whm` 网页与警用电脑“Cursor Snap + 局部放大镜”**：
   - **虚拟指针吸附（Virtual Cursor Snap）**：在 `whm` 浏览器或警用终端激活时，拦截方向键与左摇杆输入——轻推左摇杆仍可平滑移动鼠标指针，而 **D-Pad 上/下/左/右** 自动扫描当前页面可点击热区矩形表，以最近邻曼哈顿距离直接将光标吸附至下一个超链接/表单按钮中心，彻底告别用摇杆瞄准 8 px 小链接的挫败感。
   - **网页视口倍率切换（`R3` / `L1 + X`）**：支持 `1.0x <-> 1.45x` 局部视口平顺放大（以当前鼠标焦点为中心对正交投影矩阵进行缩放裁剪），配合 `whm_table.dat` 替换后的 `MiSans-Medium` 字库，Tw@ 网吧邮件、约会资料与通缉犯档案清晰锐利。

#### (b) 字幕与左上角提示高对比度护眼底衬 + CJK 安全断行规则
1. **高对比度圆角半透明底衬（Pill Backdrop）与双层阴影**：
   - GTA IV 原版字幕在白天阳光反射地面或爆炸火光下极易与背景融为一体。在原生 `CFont::RenderBuffered` 管线中新增可配置底衬开关（默认开启）：
     - 字幕与左上角 `HUD_HELP_MESSAGE` 自动测量当前文本框外接包围盒 `(minX, minY, maxX, maxY)`，提前向 2D Pass 提交圆角矩形底衬：`rgba(10, 12, 16, 0.68)`，水平内边距 `14 px`、垂直内边距 `8 px`、圆角半径 `10 px`（通过 4 角 SDF 纹理或预烘焙 `9-slice` 实现，单次 DrawCall 零开销）。
     - 字体边缘强制施加 **`2 px` 锐利深黑投影**（`#000000` @ 85% Alpha），确保所有色彩令牌（`~y~`、`~g~`、`~b~`、`~r~`、`~w~`）在任意背景下对比度 **`>= 7:1`**（满足 WCAG AAA）。
2. **CJK 智能断行与防裁切安全宽度**：
   - `CFont::GetStringWidth` 针对 UTF-16LE 双字节字符重写断行器：英文按空格分词，CJK 字符允许任意字间换行，但严格执行**中文避头尾禁则**（禁止 `， 。 ！ ？ ： ； 、 ） 》 」 』 ～` 出现在行首）。
   - 强制安全宽度钳制：字幕最大行宽锁定在屏幕中心 **`84%`** 跨度内（`x ∈ [0.08, 0.92]`，单边留白 `153 px`）；左上角提示框宽度上限锁定在 `x ∈ [0.058, 0.48]`（`810 px`），彻底消除小屏放大后字符冲出屏幕边缘或与右上角通缉星/弹药重叠的问题。

#### (c) 暂停地图增强与 `L1 + 右摇杆` 快捷电台轮盘
1. **暂停菜单与大地图可读性**：
   - `HUD_MAP_BLIP_SIZE` 放大至 `1.50x`，`MAP_legend_text_size` 与 `MAP_legend_blip_size` 放大至 `1.25x`，主菜单行距 `MID_spacing_between_middle_text` 同步微调至 `0.048`，防止字体放大后行间粘连。
2. **`L1 + 右摇杆` 快捷视觉电台轮盘（Radio Wheel Overlay）**：
   - 原版 GTA IV 仅靠长按方向键左右顺序切台，在 23 个电台中找台极慢。新增掌机现代交互：在载具中按住 `L1`（或自定义快捷键，同时保留原版 D-Pad 左右顺序切台）呼出 **半透明径向电台轮盘**：
     - 直接复用 `radiohud.dat` 关联的 `radio_hud_colored.wtd` / `radio_hud_colored_eflc.wtd` 中 **23 张现成彩色台标**（外圈 16 音乐台 + 内圈/翻页 7 谈话及资料片电台，含 `OFF` 关闭电台扇区）。
     - 轮盘中央使用 `MiSans-Demibold` 显示电台名称、`MiSansLatin-Medium` 显示当前正在播放的曲目与歌手（直接读取 RAGE 音频流元数据/GXT 曲目名），`RS` 指针越过扇区边界时触发 `8 ms` 极轻微线性马达刻度震动（Tick Haptic）。

---

## 3. `MiSans` + `MiSans Latin` 高 DPI 端到端排版管线

### 3.1 针对 5.5 英寸 Pentile AMOLED 的字重配对策略

5.5 英寸 1080p AMOLED 多采用钻石/Pentile 子像素排列，过细的笔画（Regular/Light）在白色/高亮度文本下容易出现彩色边缘或发虚。通过分析 `MiSans.zip` 与 `MiSans_Latin.zip` 的字重梯度，确定以下黄金配对：

| 文本层级与使用场景 | 中文字体（`MiSans.zip`） | 西文/数字字体（`MiSans_Latin.zip`） | 选型工程依据 |
| :--- | :--- | :--- | :--- |
| **正文级**：剧情字幕、对话文本、手机短信/联系人、`HUD_HELP_MESSAGE`、网页 `whm` 正文 | `MiSans-Medium.ttf` (`8,103,840 B`) | `MiSansLatin-Medium.ttf` (`220,696 B`) | Medium 字重相比 Regular 笔画加粗约 12%，在 24–33 px 渲染时可完整覆盖 AMOLED 子像素网格，横竖笔画亮度均匀且不糊字。 |
| **强调/标题级**：金钱/弹药/任务计时数字、街区/街道/载具名、暂停菜单大标题、RP6 按键徽章字母 | `MiSans-Demibold.ttf` (`8,066,052 B`) | `MiSansLatin-Bold.ttf` (`219,068 B`) | `MiSans-Demibold` 与 `MiSansLatin-Bold` 在视觉黑度上高度匹配，使数字（`$1,250`）与街名在高速驾驶扫视中一瞥即识。 |

### 3.2 离线/构建期资产烘焙工具：`tools/font_baker/bake_misans.py`

为在移植端实现“零缺字、无块压缩噪点、免 `.asi` 插件”的原生字体管线，设计离线烘焙脚本 `tools/font_baker/bake_misans.py`（仅在开发/构建阶段或用户首次 BYOG 资产校验时生成干净数据，仓库本身保持零专有字体/文本字节）：

1. **全量字符扫描与零缺字覆盖（Zero-Missing-Glyph Guarantee）**：
   - 自动解析用户游戏目录中的全部 6 个 `american.gxt`（本体 + TLAD + TBoGT，含 `update/` 与基础目录）、`whm_table.dat`（5,388 条）、`custom_translations.json`、以及启动器/内嵌 HUD 新增中文词条（如电台轮盘、微监控标题）。
   - 执行 **CP1252 遗留码位规范化映射**：`0x85 → U+2026 (…)`, `0x92 → U+2019 (’)`, `0x93 → U+201C (“)`, `0x94 → U+201D (”)`, `0x96 → U+2013 (–)`, `0x97 → U+2014 (—)`, `0x99 → U+2122 (™)`；合并空白与保留槽位后，生成确定性码表 `rp6_charset.bin`（总容量上限 **`4,096` 槽位**，当前实测需求 **`3,639` 槽位**，余量 457 槽位供后续扩展）。
2. **高分辨率超采样图集布局（`4096×4096` / `64×64` 网格）**：
   - 将图集划分为 **`64 列 × 64 行 = 4,096` 个单元格**，每个单元格物理尺寸 **`64×64 px`**（可选高精度模式 `80×80 px` 单元格对应 `5120×5120`，但 `4096×4096` 已兼容所有 Vulkan 设备且每字 `60×60 px` 有效区 + 四周各 `2 px` 防渗色安全边距完全满足 34 px 字号 1.76x 超采样需求）。
   - 使用 FreeType / Pillow `4x` 超采样光栅化（`256×256` 渲染后 Lanczos 降采样至 `60×60`），仅输出单通道抗锯齿灰度覆盖率写入 Alpha（RGB 预置纯白 `255,255,255` 以便 D3D9 顶点色染色）。
   - 分别生成两张静态图集文件（或打包为 `rp6_fonts.pak`）：
     - `font_atlas_medium.rgba8`（`4096×4096`）：供字幕、提示、手机、网页使用；
     - `font_atlas_bold.rgba8`（`4096×4096`）：供标题、HUD 数值、街区名、菜单头使用。
3. **自动计算 `[PROP]` 比例字宽与基线度量**：
   - 遍历每个码点的 FreeType `advance.x`、`horiBearingX`、`horiBearingY` 与紧致包围盒，自动导出 `rp6_font_metrics.bin`（每槽位 12 字节：`u16 cellIdx, u8 advPx, i8 bearingX, i8 bearingY, u8 glyphW, u8 glyphH, u8 flags`），同时自动同步生成适配 `fonts.dat` ASCII 段的 `[PROP]` 与 `[WHITESPACE]` 数值，消除中文与英文/数字混排时常见的间距忽大忽小问题。

### 3.3 运行时免 DXT5 压缩上传与原生 C++ `CFont` UTF-16LE 接管

彻底移除依赖 x86 DLL 注入的 `GTA4.CHS.asi`，在 `runtime/native_overrides/rage_font.cpp` 中原生重写 RAGE 字体管线：
1. **D3D9 / DXVK 运行时无损 `A8R8G8B8` 上传（绕过 DXT5 块压缩伪影）**：
   - 原版 `fonts.wtd` 强制使用 `DXT5`（4×4 像素块共用 2 个 8-bit Alpha 端点，细微汉字横撇交叉处会出现阶梯状模糊与色块）。
   - 重编译运行时拦截 `font_chs` / 字体纹理创建，在 `IDirect3DDevice9::CreateTexture` 直接分配 **`D3DFMT_A8R8G8B8`（`0x15`）** 4096×4096 纹理（单张 `64 MiB`，两张合计 `128 MiB`，仅占 RP6 2,048 MiB UMA 显存预算的 `6.25%`；可选支持 Vulkan `VK_FORMAT_BC7_UNORM_BLOCK` 以节省 75% 带宽同时保持近无损锐度）。
   - 上传时直接将 `rp6_fonts.pak`（zstd/zlib-ng 解压）流式写入纹理内存，字形笔画边缘达到 100% 亚像素级锐度。
2. **原生 `CFont` UTF-16LE 排版器**：
   - 通过静态初始化期构建的 `65,536` 项直接查表数组（`uint16_t g_utf16_to_slot[65536]`，`128 KiB` 常驻 L2 缓存，**$O(1)$ 无哈希碰撞查找**），将任意 UTF-16LE 字符映射至图集槽位 `(col, row)` 与精确比例宽度。
   - **完整保留 RAGE 内联控制令牌**：在解析器中无损兼容 `~r~ ~g~ ~b~ ~y~ ~w~ ~p~ ~o~ ~s~ ~h~`（颜色与高亮）、`~n~`（换行）、`~1~`（数字参数占位）、`~BLIP_*~`（雷达小图标内嵌）与 `~PAD_*~`（46 种按键图标内嵌）。

---

## 4. Retroid Pocket 6 掌机成熟 UX 与平台深度打磨

### 4.1 智能按键识别、动态图标切换、Hall 摇杆与双马达震动

1. **固件模式自动识别与防双重反转（继承 `dw8-recomp` 验证架构）**：
   - 启动及手柄热插拔时读取 `persist.sys.gamepad.type`：值为 `"0"` 识别为 `[FW: Retro]`（物理底 B/右 A/左 Y/顶 X），否则识别为 `[FW: Xbox]`（物理底 A/右 B/左 X/顶 Y）。
   - 在输入映射层严格执行 **`swap = userSwap xor hwRetroSwap`**，并在启动器 UI 上明确标出当前硬件模式徽章（例如 `P1: Retroid Pocket Controller [FW: Retro]`），彻底避免玩家误开双重互换。
2. **动态运行时 `buttons_360.wtd` 按键徽章与 `MiSansLatin-Bold` 图解**：
   - 在运行时 VFS / D3D9 纹理劫持层直接根据当前生效的按键布局（`Auto [Follow FW]` / `Force RP6 Retro` / `Force Xbox`）动态替换 `a_butt.dds`、`b_butt.dds`、`x_butt.dds`、`y_butt.dds`、`lb_butt.dds`、`rb_butt.dds`、`lt_butt.dds`、`rt_butt.dds`、`back_butt.dds`、`start_butt.dds`（及 `switch_*` 同名纹理）与暂停菜单 `controller.dds`（`1024×1024` / `512×512`）。
   - 所有掌机按键纹理均采用 `MiSansLatin-Bold` + `4x` 超采样圆环宝石配色渲染，并通过无损 **`A8R8G8B8`** 上传：
     - `[FW: Retro]`：底 `B`（绿环）、右 `A`（红环）、左 `Y`（黄环）、顶 `X`（蓝环），肩键标为 `L1 / R1 / L2 / R2`、`SELECT / START`；
     - `[FW: Xbox]`：底 `A`（绿）、右 `B`（红）、左 `X`（蓝）、顶 `Y`（黄），肩键标为 `LB / RB / LT / RT`。
   - 额外保留 `rp6_glyphs` 风格的程序化 SDF 矢量光栅兜底路径，确保极端内存压力或自定义模组下按键提示永不缺失。
3. **Hall 摇杆精密调校与 IMU 陀螺仪辅助瞄准**：
   - **零漂移径向死区**：利用 RP6 霍尔摇杆先天低回中误差特性，将原版 GTA IV 过大的十字方形死区替换为 **8% 径向内死区（`0.08`）+ 95% 外饱和区（`0.95`）**，消除中心晃动的同时显著提升微操起手响应。
   - **圆转方满速奔跑映射（Circle-to-Square Axial Mapping）**：物理摇杆限位圈为圆形，45° 斜推时原生输出 $(0.707, 0.707)$ 往往达不到游戏判定满速跑/急转弯的阈值。在输入管线加入圆域到方域投影公式：
     $$(x', y') = \text{clamp}\left(\frac{r}{\max(|x|, |y|)} \cdot (x, y) \text{ 混合加权}, -1, 1\right)$$
     保证斜向推到底稳定输出 $\ge 0.98$，轻松触发全速冲刺与摩托车压弯。
   - **双场景灵敏度曲线**：读取游戏状态标志，在**驾驶模式**应用缓和 S 型非线性曲线（前 40% 行程精细微调车道，后段快速打满方向）；在**步行/枪战瞄准模式**切换为线性低延迟曲线，并允许在启动器调节 AIM 灵敏度倍率（`0.6x–1.8x`）。
   - **L2 触发式 IMU 陀螺仪微调（可选开关）**：Android `SensorManager`（`TYPE_GYROSCOPE` @ 200Hz）仅在玩家按住 `L2 > 0.25`（举枪瞄准）或开启驾驶微调时，将横滚/偏航角速度转化为 `XInput` 右摇杆微增量叠加，实现精准爆头微调，松开 `L2` 立即归零无飘移。
4. **多场景双马达 / HD 震动映射与 Silver 核隔离**：
   - 捕获游戏 XInput `XINPUT_VIBRATION(wLeftMotorSpeed, wRightMotorSpeed)` 并结合事件特征整形：
     - **枪械开火**：高频短促脉冲（`18–35 ms`，强调右马达清脆后坐感）；
     - **车辆碰撞/爆炸**：低频宽包络（`80–350 ms`，随冲击力度衰减）；
     - **直升机旋翼/引擎低频**：周期性柔和脉冲调制；
     - **Niko 手机来电**：1.5 Hz 间歇铃声震动模式（即便静音游玩也能感知来电）。
   - 所有震动指令写入无锁环形队列，由绑定至 **Silver 小核（`CPU 0–2`）** 的独立 `GTA4_Rumble` 线程通过 JNI 派发至 Android `VibratorManager`，严禁由 `CPU 7` 主游戏线程直接调用 Android Binder，防止 ART 调度器破坏大核亲和性。

### 4.2 口袋生命周期、挂起保护（Suspend Guard）与触控增强

1. **毫秒级息屏/切后台与 `< 20 ms` 热恢复**：
   - 监听 `onPause()` / `ACTION_SCREEN_OFF`：
     1. 立即执行 `releaseHeldControls()` 清空所有按住的按键与摇杆轴（防止回桌面再切回后 Niko 自动开枪或车辆失控）；
     2. OpenAL Soft 主增益置零并暂停混音线程（`alcDevicePauseSOFT`）；
     3. 设置原子暂停标志 `nativeSetAppPaused(true)`，冻结 RAGE 物理与脚本时钟（`CTimer` 停止累加，防止恢复瞬间产生超大 `dt` 飞车）；
     4. 释放或挂起 `VkSwapchainKHR` 呈现，清除 `FLAG_KEEP_SCREEN_ON`。
   - 监听 `onResume()` / `surfaceCreated()`：复用已缓存的 `VkPipeline` 与 `VkDevice`，仅重建 `VkSwapchainKHR`，实现 **`< 20 ms`** 秒级无缝续玩。
2. **挂起保护与紧急原子存档（Suspend Guard & Emergency Atomic Save）**：
   - **低电量自动保护**：注册 `BatteryManager` 监听器，当电量 **`<= 5%`** 且未插电时，顶部弹出非阻塞醒目 MiSans 警告条，并在当前处于安全自由漫游态（非过场动画/非死锁状态）时自动触发紧急存档槽位写入；
   - **后台超时保护**：应用进入后台超过 `30 s` 或收到 `onTrimMemory(TRIM_MEMORY_RUNNING_CRITICAL)` 时，若内存紧张先持久化玩家当前进度快照；
   - **原子落盘协议**：严格遵循 `.tmp -> fflush + fsync(fd) -> 轮转覆盖 .bak -> rename` 四步原子提交，确保存档永不损坏。
3. **防误触手势排除与轻触快捷交互**：
   - 全屏游戏时通过 `rootLayout.systemGestureExclusionRects` 在屏幕左右两侧设置 `32 dp × 190 dp` 居中防系统返回手势盲区，防止激烈枪战或滑动边缘时误触发 Android 系统返回退出。
   - **可选掌机触控增强**（启动器可一键关闭，默认开启“仅轻点 HUD”模式避免误触）：
     - **轻点左下角雷达**：直接打开/关闭暂停大地图（省去按 `START -> A` 两步操作）；
     - **轻点右下角来电弹窗**：接听或挂断电话；
     - **左右滑动顶部电台横幅**：快速切换上/下一电台；
     - **双指轻点屏幕顶部中央**：呼出快捷控制/性能微面板。

### 4.3 MiSans 主题化 RP6 原生 Kotlin 启动器架构

完全围绕 5.5 英寸掌机手柄单手/双手操作体验设计（`D-Pad` 焦点高亮、`A` 确认、`B` 返回、`L1/R1` 快速翻页、`START` 一键直达游戏），界面全局内嵌加载 **`MiSans-Medium` / `MiSans-Demibold` / `MiSansLatin-Bold`** 字体，采用 AMOLED 省电深邃暗色系（主背景 `#0B0E14`、卡片 `#141923`、焦点光环 `#4FC3F7`）。

```
+-----------------------------------------------------------------------------------+
|  GTA IV: TCE Recomp · RP6                           [P1: RP6 Built-in FW: Retro]  |
+-----------------------------------------+-----------------------------------------+
|  [三部曲直选轮播卡片 (Episode Selector)] |  [实时预览 / 设备健康摘要]               |
|   +--------+  +--------+  +--------+    |   游戏目录: /storage/.../GTAIV [已验证] |
|   | GTA IV |  |  TLAD  |  | TBoGT  |    |   驱动: Turnip v25.3.0-R11 (Adreno 740) |
|   | [直启] |  | [直启] |  | [直启] |    |   着色器缓存: 100% 预热 (零黑块就绪)    |
|   +--------+  +--------+  +--------+    |   最近存档: Slot 1 · 18:42 (自动备份)    |
|                                         |                                         |
|  [单行核心性能档位]                      |  [快捷动作区 (手柄焦点直达)]             |
|   (•) 1080p60 RP6 增强 [默认]            |                                         |
|   ( ) 900p60 长续航模式                  |   +---------------------------------+   |
|   ( ) 高级自定义 (展开详细参数...)       |   |     启动游戏 [START] / 继续游玩    |   |
|                                         |   +---------------------------------+   |
|  [小屏视觉与操控]                        |   |   存档互通 (PC <-> RP6 导入/导出)  |   |
|   UI 缩放:  [ 1.0x | *1.25x* | 1.40x ]  |   +---------------------------------+   |
|   按键图标: [ *自动(FW)* | Retro | Xbox ]|   |   校验游戏资源完整性 (BYOG 检查) |   |
|   微监控 HUD: [ 关 | *紧凑* | 详细 ]     |   +---------------------------------+   |
|   驱动管理: Turnip .adrenotools.zip...   |                                         |
+-----------------------------------------+-----------------------------------------+
```

**启动器核心功能模块规范**：
1. **三部曲统一入口（Unified Episode Selector）**：
   - 展示 **GTA IV**（Niko）、**TLAD**（Johnny）与 **TBoGT**（Luis）三张带官方过场封面的直选卡片（提取自 `title_no_site.wtd` / `_e1.wtd` / `_e2.wtd`），点击后通过传递 `--episode=iv|tlad|tbogt` 启动参数直达对应剧情加载，绕过 PC 原版繁琐的前置选择界面与离线 Social Club 阻断页。
2. **单行性能预设 + 可折叠高级抽屉**：
   - **`1080p60 RP6 Enhanced [Default]`**：`1920×1080` 点对点输出 + 主机高光/植被 Alpha 修复 + 4-tap 优化级联阴影 + 16x 各向异性过滤 + 自动 ADPF 调度；
   - **`900p60 Endurance`**：`1600×900` 渲染 + 关闭次要阴影 + 30% 功耗下降（适合外出无充续航）；
   - **`Custom`**：展开帧率上限、抗锯齿（SMAA/FXAA）、阴影过滤、HUD 底衬、摇杆死区、IMU 陀螺仪灵敏度、触控快捷开关等完整调校项。
3. **Turnip `.adrenotools.zip` 驱动管理器**：
   - 内置经过验证的基线 Turnip 驱动（`v25.3.0-R11`），支持通过 Android 文件选择器导入外部 `.adrenotools.zip` 驱动包（解压至私有目录并配置 `libadrenotools` Hook）、切换 `TU_DEBUG` 调试标志与 GPU 功耗策略（Auto ADPF / Balanced / Max Turbo）。
4. **不遮挡画面微监控条（Micro-HUD）**：
   - 使用 `MiSansLatin-Bold` 等宽数字渲染，位置固定于屏幕顶部极窄安全区（`y = 4 px`，高 `22 px`，透明底衬），支持快捷键（`SELECT + L1`）或启动器三态切换：`Off` / `Compact`（`60 FPS | 16.4ms P99 | 4.8W | 62°C`） / `Detailed`（增加 `CPU7` 频率与内存占用）。
5. **BYOG 存储健康检查与 1 键 PC <-> RP6 存档互通**：
   - 自动扫描内置存储及外置 TF 卡路径，校验核心 PE、6 个 `american.gxt`、RPF/IMG、`fonts.wtd`、电台音频及 MiSans 烘焙包完整性，异常文件以红色高亮精准定位缺失路径；
   - 一键导入/导出 PC 原版及 RP6 本地 `SGTA400..SGTA415` 存档文件，底层调用透明 `CRYPT32` 本地便携包装器完成跨设备签名/加解密对齐，自动保留 `.bak` 历史快照。

---

## 5. 架构决策汇总与跨模块接口契约

| 接口方向 | 契约内容与参数定义 |
| :--- | :--- |
| **Kotlin Launcher $\rightarrow$ Native Runtime** | 通过 `nativeApplyUiConfig(uiScaleMode /*0=1.0x,1=1.25x,2=1.40x*/, pillBackdrop, glyphMode /*0=Auto,1=Retro,2=Xbox*/, hwRetroMode, gyroEnabled, gyroSens, touchShortcuts, microHudMode)` 在启动前及运行中实时下发 UX 配置；`nativeOnPadAxis/Button` 保持 `userSwap xor hwRetroSwap` 映射结果。 |
| **Native Runtime $\rightarrow$ VFS & D3D9 Bridge** | VFS 动态拦截 `hud.dat` / `frontend_360.dat` / `RadioLogo.dat` 注入掌机适配数值；D3D9 Bridge 对 `font_chs` 及 `buttons_360` 纹理强制走 `D3DFMT_A8R8G8B8` 无损上传通路并支持热替换。 |
| **Native Runtime $\rightarrow$ Silver-Core JNI** | 震动事件通过无锁队列异步送至绑定在 `CPU 0–2` 的 `GTA4_Rumble` 线程调用 `VibratorManager`；IMU 陀螺仪采样在独立传感器回调线程写入最新角速度原子变量，主线程零阻塞读取。 |
| **Offline Baker $\rightarrow$ Runtime Font Override** | `tools/font_baker/bake_misans.py` 输出 `rp6_fonts.pak`（含 `MiSans-Medium+Latin-Medium` 与 `MiSans-Demibold+Latin-Bold` 两套 `4096×4096` 图集 + `rp6_font_metrics.bin` 比例宽度表），由 `runtime/native_overrides/rage_font.cpp` 接管全部 UTF-16LE 渲染与 CJK 断行，彻底退役 `GTA4.CHS.asi`。 |
