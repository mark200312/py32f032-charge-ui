# 直接绘图 UI 逻辑说明

> 本文档按 2026-12-31 当前工程源码重建，接口与参数以 `Inc/ui_draw.h`、`Src/ui_draw.c`、`Src/ui_assets.c`、`Src/ui_lang_cn_assets.c`、`tools/gen_lang_cn_assets.py`、`Src/app_ui.c` 为准。

## 1. 架构与数据流

不使用 LVGL、动态内存与浮点运算，直接把绘图命令入队，再逐行生成 RGB565 像素阻塞送屏，适配 64KB Flash / 8KB RAM。

```
主循环采集 C/A 端口数据 -> AppUI_UpdateSnapshot() 保存显示快照
  -> 仅显示内容变化时置 s_dirty 脏标志（无周期刷新）
  -> AppUI_Process() 按当前页面比较指纹，只调用变化区域的 AppUI_Drawxxx()
  -> 下一轮 UI_DrawProcess() 逐行生成像素，阻塞 SPI 发送
```

`s_dirty` 清零只表示命令已被队列接受，不等于 LCD 已绘制完成；`UI_DrawProcess()` 返回、`UI_DrawIsIdle()` 为真且无 SPI 错误，才表示本批已实际绘制。

| 文件 | 职责 |
|---|---|
| `BSP/lcd.c` | ST7789 初始化（RGB565 `0x3A=0x05`）、地址窗口、数据会话发送 |
| `BSP/spi.h/.c` | SPI2 `/2 = 36MHz` |
| `Src/ui_draw.c` / `Inc/ui_draw.h` | 固定命令队列、逐行像素生成、调色板与绘图 API |
| `Src/ui_assets.c` / `Inc/ui_assets.h` | 运行时语言选择与 5x7 ASCII 字库、`UI_LangDraw*()` 文案绘制 |
| `Src/ui_lang_cn_assets.c` / `Inc/ui_lang_cn_assets.h` | 17 条中英 1bit 二值点阵、设计稿设置图标与语言标签（由 `tools/gen_lang_cn_assets.py` 自动生成） |
| `Src/ui_boot_logo.c` | 开机 Logo 4bit 索引图片与 16 色调色板 |
| `Src/app_ui.c` | 页面状态机、脏标志、超时与动画调度 |
| `BSP/touch_key.c/.h` | SysTick 10ms 定时中断采样、单键消抖、双击窗口、长按判定与事件队列 |

## 2. 显示与颜色

- 屏幕 320×170，RGB565，高字节在前，整屏 108,800 字节。
- `UI_COLOR_HEX(rgb)` 将 0xRRGGBB 转为 RGB565；调色板：`BG 0x071426`、`PANEL 0x102D46`、`TRACK 0x26384A`、`TEXT 0xF4F8FC`、`WHITE 0xFFFF`、`GRAY_TRACK 0x636363`、`GRAY_TEXT 0xB3B3B3`、`MUTED 0x7E96AC`、`CYAN 0x39E7FF`、`GREEN 0x35E59A`、`YELLOW 0xFFD34D`、`RED 0xFF667A`、`ORANGE 0xE85827`。
- 页面渐变背景由 `UI_GradientColorAt()` 按屏幕绝对 `(x,y)` 计算，因此局部渐变矩形与整屏背景逐像素一致，擦除旧框不留色块接缝。
- 开机 Logo 心形主色为调色板索引 5 = `0xEAA3`（≈#E8541F），接近但不等同于当前 `UI_COLOR_ORANGE`（`UI_COLOR_HEX(0xE85827)` → RGB565 `0xEAC4`）；模式页按设计稿「双击选择」提示居中 y=23（中文墨迹 15px、英文 `DOUBLE SELECT` 按视觉重量缩到 12px，两者底线同 y=15），三列四字模式拆成上下两行「护机/智能/性能」+「模式」（中文墨迹 18px、英文按视觉重量缩到 14px，两者底线同 y=18），不显示功率数字。

## 3. 命令队列与同步渲染

- `UI_DrawInit()` 在 `LCD_Init()` 成功后调用一次，初始化固定命令队列、单行阻塞缓冲和错误状态。
- `UI_DrawProcess()` 按队列顺序逐行生成像素并调用 `lcd_draw_area_begin()` / `BSP_LCD_DataSessionWrite()` / `lcd_draw_area_end()` 同步发送；返回时本批已完成或因错误终止。
- `UI_DrawIsIdle()` 查询队列是否清空；`UI_DrawTakeError()` 取出并清除一次 SPI 错误事件，错误时上层置 `APP_UI_DIRTY_FULL` 恢复整页。
- 所有 `UI_Drawxxx()` 入队函数返回 1 表示接受，0 表示队列满，调用者必须保留脏标志下一轮重试。

## 4. 绘图 API 一览

| 函数 | 用途 |
|---|---|
| `UI_DrawFillRect()` | 自动裁剪的纯色矩形 |
| `UI_DrawGradientRect()` | 与整页连续的渐变矩形 |
| `UI_TextWidth()` / `UI_TextWidthEx()` | 计算单行 ASCII 文本像素宽度（Ex 支持 scale/scale_div 分数倍，如 3/2=1.5 倍） |
| `UI_DrawText()` / `UI_DrawTextEx()` / `UI_DrawTextGradient()` / `UI_DrawTextGradientEx()` / `UI_DrawTextCenter()` | 纯色背景文本、分数倍纯色文本、渐变背景文本、分数倍渐变文本、居中文本（字符串复制到静态命令项） |
| `UI_DrawBitmapRegion()` / `UI_DrawBitmapPartial()` | 索引图片源列区域（0~8 级亮度）、左侧部分显示 |
| `UI_DrawBitmap()` / `UI_DrawBitmapScaled()` / `UI_DrawBitmapScaledGradient()` | 完整 4bit 索引图整数倍绘制、最近邻缩放到目标尺寸；后者透明像素逐像素填页面渐变背景，供开机 Logo、心宝动画与闪电图标融合背景 |
| `UI_DrawBitmapScaledGradientTint()` | 1bit 二值点阵着色绘制：位 0 透明填页面渐变，位 1 以调用者指定前景色着色；中英语言文案、设计稿设置图标与语言标签均走此接口 |
| `UI_DrawPowerRing()` / `UI_DrawPowerRingGradient()` | 功率圆环，后者环外与中心孔用渐变背景 |
| `UI_DrawFillCircle()` / `UI_DrawGearIcon()` | 实心圆、代码绘制齿轮图标 |
| `UI_DrawRoundRectOutline()` | 圆角矩形描边，框内外均用渐变背景 |
| `UI_DrawRoundRectStroke()` | **仅描边带**圆角矩形，只改写描边像素，不重绘框内文字与背景 |
| `UI_DrawRoundBar()` | 两端半圆的进度条 |
| `UI_DrawDetailCircle()` / `UI_DrawDetailRoundRect()` / `UI_DrawDetailRing()` / `UI_DrawDetailArc()` | 详情页图元：橙底端口徽标、白色圆角描边框、橙色整圈 + 白色实际功率弧（满量程 210°，3 点钟顺时针）；圆外/框内外/环外与中心孔均使用页面渐变背景。`UI_DrawDetailArc()` 只按行分段改写白色弧带像素（半径 33..37），圆心数字、橙色底环和背景完全不动 |

总功率页按「分组 7 (1)」设计稿布局：自上而下 C1/C2/A1 三行，每行左侧为橙色实心圆徽标（半径 15、圆心 x=31）配白色端口名，中间为灰色圆角底轨（99,99,99，`UI_COLOR_GRAY_TRACK`）叠加橙色实际功率填充（`UI_DrawRoundBar`，x=57、宽 186，填充比例 = 实际输出 ÷ 该口最大功率），最右侧白色显示该口实际充电功率、无输出显示 `--W`（带 W 单位）；底部白色分隔线 + 放大橙色圆点（圆心 (20,154)、半径 7，直径 15）+「总功率」标签（中文 64×20 字距 3 / 英文 `TOTAL` 2 倍，灰色 179,179,179，位于 (34,144)）+ `已用W/总预算W`（已用白色、斜杠与预算灰色 179,179,179），背景沿用黑到深棕渐变。各行「徽标（静态）+ 进度条（x=54..245）+ 右侧数字（x=246..307）」与底部「分隔线/橙点/总功率（静态）+ 数值（x=184..307，2 倍字号与行内右侧 2W 一致，y=147，斜杠改用 3×7 1bit 陡峭位图放大为 6×14、前后各留 3px 空白，比 5×7 ASCII '/' 更陡且紧密不粘连）」槽位互不重叠，按各自指纹独立刷新；底部整体垂直居中于 y=154，与上方分隔线、下方屏边留白匀称。

充电详情页按「分组 10」设计稿布局：左上橙圆徽标（C1/C2/A1）、右上时长标签与数字（中文「充电时长 / 0 / 分钟」、英文 `TIME / 0 / MIN`）、左下橙色圆环（圆心显示该口最大功率预算，白色弧长度表示实际输出功率占比）、右下协议（无协议显示 `NONE`）与实际输出电压/电流（0.1V/0.1A，C1/C2/A1 统一显示实测值，不使用 PD 请求值；电压与电流作为整体右对齐 x=295、中间固定留 12px，电压随位数增加自动左移，典型 `5.2V 0.3A` 与大电压 `18.0V 1.0A` 均保持同样间距不挤在一起，超宽组合自动降为 3/2 倍字号）；除徽标橙底外均为纯白文字与白色描边。全系统仅开机 Logo 动画页为纯黑背景，详情页及所有其他页面统一使用同一套黑到深棕渐变背景（文字与图元透明处均逐像素对齐渐变），空闲页心宝动画透明底亦跟随渐变无黑框。详情页「充电时长」/ `TIME` 与「分钟」/ `MIN` 已并入中英语言包（`UI_LANG_DETAIL_TIME`、`UI_LANG_DETAIL_MINUTE`），随 `UI_LanguageSet()` 运行时切换；时长框内中文标签绘制 y=33（槽内墨迹 y=1..15）、英文 `TIME`/`MIN` 与分钟数字统一绘制 y=35，三者墨迹底线统一到 y=48，数字右边界 253、与单位间留 10px 空隙、水平留白匀称。

## 5. 设置类页面橙色框仅描边移动

`UI_COMMAND_ROUND_RECT_EDGE` 与 `UI_DrawRoundRectStroke()`：

- 用 `UI_RoundRectEdgePixel()` 判定像素是否落在描边带，判据与原 `UI_COMMAND_ROUND_RECT` 完全一致，旧框擦除与新框绘制逐像素对齐。
- 渲染时按行扫描出连续描边段，每段单独开一个单行窗口发送（每行通常只有左右两段 3px），非描边像素直接跳过。
- `restore_gradient=1` 时描边带按屏幕绝对坐标恢复页面渐变背景（擦旧框）；`=0` 时刷 `UI_COLOR_ORANGE`（画新框）。
- `AppUI_DrawSettingsCursor()`（模式页）、`AppUI_DrawSettingsMainCursor()`（设置主页）、`AppUI_DrawLanguageCursor()`（语言子页）均只入队 2 条该命令，文字、图标、渐变背景与顶部提示完全不动；三个模式按设计稿横排三列（中心 x=74/160/246，橙框 86×80 @(31/117/203, 64)，两行文字 y=78 / y=109），局部描边移动只按各列的 x 坐标切换。

## 6. 变化驱动刷新（无定时刷新）

数值区不存在固定刷新周期，屏幕内容稳定时完全不重绘，避免看到持续跳动/动态刷新的数据：

- **数据源（`AppUI_UpdateSnapshot()`）**：用 `AppUI_SnapshotDisplayEqual()` 比较量化后的 V/I/P、PD 请求值、协议与状态；完全一致直接返回。插拔、错误、协议、请求档位等离散状态变化立即置 `APP_UI_DIRTY_DATA`；纯数值变化需连续 `APP_UI_STABLE_SAMPLES = 2` 次采样（500ms 周期，约 1 秒）一致才确认刷新，抑制 ADC 抖动。原 2000ms 数值刷新死区已移除；`APP_UI_PREVIEW_LOG_MS = 2000U` 只约束串口 `[UI] preview` 日志，不参与屏幕刷新。
- **分区指纹（`AppUI_Process()`）**：即使 DATA 置脏，也先与已显示指纹比较，只重绘真正变化的区域，局部重绘前用绝对坐标渐变矩形无缝覆盖：
  - `CHARGE` 页（按分组21设计稿重做）：语言包标题起点固定 (30,70)，中英共用 124×24 槽位——中文「智能充电」124×24 含字距（墨迹 23px 高）、英文 `SMART CHARGE` Impact 窄体 1bit 点阵 124×24（墨迹 120×20，底线与中文齐平），黄色闪电固定 x=160..171，绝不侵占右侧吉祥物区（x>=188）；心宝动画六帧内部 Flash 资源已删除，当前暂不显示（`UI_AssetGetMascot()` 返回 NULL，接口保留待接外挂 P25Q64）；橙色进度条（x=28、y=110、264×18，灰轨 `UI_COLOR_GRAY_TRACK`）每 500ms 切换 1/4→2/4→3/4→4/4→1/4，白色描边小火箭（16×16，透明处填橙色）贴填充段右端内侧同步移动，仅刷新进度条与小火箭区域，不显示总功率数值。
  - `POWER` 页：徽标与分隔线/橙点/「总功率」为静态元素，仅整页绘制。每行拆为**进度条**（x=54..245，指纹=填充百分比）与**右侧功率数字**（x=246..307，指纹=状态+显示精度量化功率）两个互不重叠槽位；底部数值区（x=184..307，指纹=已用整数 W + 总预算整数 W）独立比较。只有对应数值变化才刷新该槽位，其余元素一个字节都不改写。
  - `DETAIL` 页：拆为徽标、TIME 框、功率圆环、协议框四个独立分区；充电时长只在分钟数变化时单独刷新数字。
    - 右上 TIME 框拆为**描边 + 时长标签 + 分钟单位（静态，仅整页绘制）+ 分钟数字槽位**（中文「充电时长」118..200 /「分钟」263..301，覆盖区 x=204..258、y=28..51，数字右对齐 x=253、与单位留 10px 空隙；英文 `TIME` 118..164 / `MIN` 263..297 亦不重叠，且不触碰圆角描边）；所有文字墨迹底线统一 y=48：中文 17px 点阵绘制 y=33（槽内墨迹 y=1..15），英文 `TIME`/`MIN` 与分钟数字统一 y=35、2 倍大写（14px 高），因此「充电时长 / 0 / 分钟」与 `TIME / 0 / MIN` 三者水平基线完全齐平、数字不再偏上；分钟数变化时只覆盖并重绘该数字槽位，白色描边、时长标签与单位始终静止。
    - 左下功率圆环拆为**橙色底环（仅整页绘制）+ 圆心最大功率数字 + 白色实际功率弧**：输出功率变化只调用 `UI_DrawDetailArc()` 按行分段改写弧带（半径 33..37、888 个像素），弧带外一个字节都不写；圆心数字（覆盖区 25,102,56×20，完全在半径 30 的中心孔内）与橙色底环保持不动。只有功率分配预算变化时才单独刷新圆心数字。
    - 右下协议框拆为**描边底板（仅整页绘制）+ 协议名 + 电压/电流组合槽**两个互不重叠的文本槽位（覆盖区 x=120..171 / 172..297，均不触碰 y=106..152 的圆角描边）；协议名单独指纹，电压或电流任一变化就重排并重绘组合槽（整体右对齐 x=295、两数固定留 12px），协议名与白色描边保持不动。
- 整页重绘（FULL）成功后调用 `AppUI_SyncDisplayFingerprints()` 同步全部指纹，避免随后把未变化区域重复重绘；SPI 错误时置 FULL 恢复。

## 7. 关键参数

| 参数 | 值 | 说明 |
|---|---:|---|
| 屏幕 | 320×170 RGB565 | `0x3A=0x05`，SPI2 36MHz |
| 启动动画 | 150 + 900 + 1000 + 2200ms（约 4.25s） | 纯黑 → 图标淡入 → 文字展开 → Logo 停留 |
| 吉祥物换帧 | 180ms | 帧号调度保留，六帧资源已迁出内部 Flash，待外挂 P25Q64 接入 |
| 充电进度条换档 | 500ms / 档 | 1/4→2/4→3/4→4/4 循环，小火箭跟随；仅刷新进度条区域 |
| 数值区刷新 | 仅变化刷新 | 数值连续 2 次采样稳定确认（约 1s），无周期刷新；状态变化立即刷新 |
| 实体按键参数 | SysTick 定时中断 10ms 采样；`touch_key.h`（消抖 15ms / 双击 350ms / 长按 2000ms） | 中断只入队，主循环消费；详见《按键与页面逻辑实现说明》 |
| 子页超时 | 10000ms | 空闲子页（GEAR/SETTINGS_MAIN/MODE/LANGUAGE）生效；充电子页（POWER/DETAIL）宏保留但分支 `#if 0` 临时停用 |

## 8. 页面一览

| 页面 | 说明 |
|---|---|
| BOOT | 上电图形淡入、双行文字展开并停留 |
| IDLE | 空闲动画主页，无设备时循环播放 |
| GEAR | 齿轮设置提示页，长按 2 秒（250ms 保护期后）进设置主页 |
| SETTINGS_MAIN | 设置主页：上下两项「充电模式 / 语言切换」+ 设计稿四宫格/地球图标，单击仅上下移动橙色描边，双击进入对应子页 |
| MODE | 三模式选择页，单击仅移动橙色描边，双击保存模式并回 IDLE |
| LANGUAGE | 语言子页：「中文 / English」双列，单击仅左右移动橙色描边，双击切换运行时界面语言并回 IDLE |
| CHARGE | 充电主页：语言包标题（`SMART CHARGE` / 「智能充电」）+ 闪电、1/4~4/4 循环橙色进度条与白色小火箭（心宝待外挂 Flash 接入） |
| POWER | 总功率页，三路端口橙圆 + 灰底橙充功率条 + 实际功率，底部已用/总预算 |
| DETAIL | 充电口详情页，A1→C1→C2 循环浏览 |
| OVERTEMP | NTC 过温全屏提示页 |

## 9. 整套语言切换（编译宏决定上电默认语言 + 运行时切换）

`Inc/ui_assets.h` 的 `UI_LANGUAGE` 决定上电默认语言，中英两套文案同时编入内部 Flash，运行时可由 `UI_LanguageSet()` 实时切换：

- `UI_LANGUAGE = UI_LANG_CN`（当前默认，只决定上电默认语言）：英文文案为 5×7 ASCII + 简短意译，不堆长词，保证各页面槽位放得下；充电主页标题、模式页与语言子页标签另有 Impact / 微软雅黑 1bit 专用点阵，与中文同底线；齿轮页 `HOLD 2S TO SET` 仍走 2 倍 5×7 ASCII 像素字。
- `UI_LANGUAGE = UI_LANG_CN` 对应的中文点阵位图（`Src/ui_lang_cn_assets.c` / `Inc/ui_lang_cn_assets.h`，由 `tools/gen_lang_cn_assets.py` 用微软雅黑按槽位尺寸生成，**1bit 二值打包**、每字节 8 像素、bit7 最左、stride=(width+7)/8，位 0 透明、位 1 由 `UI_DrawBitmapScaledGradientTint()` 按调用者前景色着色）：17 条中文位图共 **3324 字节**，另有 2 枚设计稿图标与英文标题/模式/语言标签位图共 **2408 字节**，两套语言同时编入内部 Flash 以支持运行时 `UI_LanguageSet()` 切换。

所有页面文案统一调用 `UI_LangDraw()` / `UI_LangDrawCentered()` / `UI_LangDrawRight()` 与 `UI_LangWidth()` / `UI_LangHeight()`，不直接写死英文字符串；端口名（C1/C2/A1）、功率/电压/电流数值和协议缩写（PPS/QC）两种语言通用。

`render_mask()` 支持 `char_baseline_align=True`：逐字取真实墨迹底边并把每个字下移到全行最低底线，用于修正「双击选择」的「双」因字形墨迹偏短而高出同行的问题；仅 `BASELINE_ALIGN_IDS = {"MODE_HINT"}` 启用，其余 16 条文案生成结果不变。

| 编号 | 设计稿中文 | 英文简短意译 | 中文位图尺寸 | 主要位置 |
|---|---|---|---:|---|
| `UI_LANG_CHARGE_TITLE` | 智能充电 | `SMART CHARGE` | 124×24（字距 4） | 充电主页 (30,70)，中英同槽位；英文为 Impact 窄体 1bit 点阵（120×20 墨迹），闪电固定 (160,72) |
| `UI_LANG_MODE_HINT` | 双击选择 | `DOUBLE SELECT` | 76×17（字距 3） | 模式页/语言页居中 y=23；中文逐字按墨迹底线对齐（「双」下移与「击/选/择」同底线 y=15），英文 160×17 微软雅黑点阵，墨迹高 12、y=4..15，与中文底线同 y=15 |
| `UI_LANG_MODE_CARE_L1` | 护机 | `ECO` | 42×20（字距 3） | 模式页列 1 第一行 (53,78)；英文 80×20 微软雅黑点阵，墨迹高 14、y=5..18，与中文底线同 y=18 |
| `UI_LANG_MODE_SMART_L1` | 智能 | `SMART` | 42×20（字距 3） | 模式页列 2 第一行 (139,78)；英文 80×20 微软雅黑点阵，墨迹高 14、y=5..18，与中文底线同 y=18 |
| `UI_LANG_MODE_PERF_L1` | 性能 | `TURBO` | 42×20（字距 3） | 模式页列 3 第一行 (225,78)；英文 80×20 微软雅黑点阵，墨迹高 14、y=5..18，与中文底线同 y=18 |
| `UI_LANG_MODE_LINE2` | 模式 | `MODE` | 42×20（字距 3） | 模式页三列第二行 y=109；英文 80×20 微软雅黑点阵，墨迹高 14、y=5..18，与中文底线同 y=18 |
| `UI_LANG_GEAR_HINT` | 长按两秒进入设置 | `HOLD 2S TO SET` | 198×22（字距 3） | 齿轮页居中 y=110；中文逐字按墨迹底线对齐（「两」「秒」下移与同行其余汉字同底线 y=20），英文为 2 倍 5×7 ASCII 像素字（颜色 `0x8C8C8C` 灰色，保持原始的像素风） |
| `UI_LANG_OVERTEMP_TITLE` | 温度过高保护 | `OVER TEMP` | 144×26 | 过温页 (134,54) |
| `UI_LANG_OVERTEMP_WARNING` | 警告 | `WARNING` | 48×16 | 过温页 (134,108) |
| `UI_LANG_OVERTEMP_CRITICAL` | 严重 | `CRITICAL` | 48×16 | 过温页 (134,108) |
| `UI_LANG_DETAIL_TIME` | 充电时长 | `TIME` | 82×17（字距 2） | 详情页中文 (118,33) / 英文 (118,35)，底线同 y=48 |
| `UI_LANG_DETAIL_MINUTE` | 分钟 | `MIN` | 38×17（字距 2，与「充电时长」同高同字号） | 详情页中文 (263,33) / 英文 (263,35)；分钟数字固定 y=35，三者底线同 y=48 |
| `UI_LANG_DETAIL_NONE` | 无 | `NONE` | 20×16 | 详情页协议框 (123,119) |
| `UI_LANG_TOTAL` | 总功率 | `TOTAL` | 64×20（字距 3） | 总功率页 (34,144)，橙点 (20,154) 半径 7 |
| `UI_LANG_SETTINGS_CHARGE_MODE` | 充电模式 | `CHARGE MODE` | 92×20（字距 3） | 设置主页第 1 项 |
| `UI_LANG_SETTINGS_LANGUAGE` | 语言切换 | `LANGUAGE` | 92×20（字距 3） | 设置主页第 2 项 |
| `UI_LANG_SETTINGS_LANG_CN` | 中文 | — | 46×20（字距 2） | 保留的中文词条，语言子页已改用独立大号标签 |
| `s_ui_LANG_OPT_CN` / `s_ui_LANG_OPT_EN` | 中文 / English | — | 76×30 / 96×30 | 语言子页两列固定标签，同为微软雅黑 24px 墨迹、y=3..26 同水平线（墨迹 46×24 / 73×24），明显大于顶部 12px 提示，112×80 橙框内居中 |

> 修改任一文案或字号，改 `ITEMS` / `EN_MODE_ITEMS` / `LANG_OPT_SPECS` / `BASELINE_ALIGN_IDS` 后重新运行 `python tools/gen_lang_cn_assets.py` 并 Rebuild 即可。
