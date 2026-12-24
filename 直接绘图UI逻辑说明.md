# 直接绘图 UI 逻辑说明

> 本文档按 2026-12-24 当前工程源码重建，接口与参数以 `Inc/ui_draw.h`、`Src/ui_draw.c`、`Src/ui_assets.c`、`Src/app_ui.c` 为准。

## 1. 架构与数据流

不使用 LVGL、动态内存与浮点运算，直接把绘图命令入队，再逐行生成 RGB565 像素阻塞送屏，适配 64KB Flash / 8KB RAM。

```
主循环采集 C/A 端口数据 -> AppUI_UpdateSnapshot() 保存显示快照
  -> 置 s_dirty 脏标志
  -> AppUI_Process() 按当前页面调用 AppUI_Drawxxx() 生成并入队绘图命令
  -> 下一轮 UI_DrawProcess() 逐行生成像素，阻塞 SPI 发送
```

`s_dirty` 清零只表示命令已被队列接受，不等于 LCD 已绘制完成；`UI_DrawProcess()` 返回、`UI_DrawIsIdle()` 为真且无 SPI 错误，才表示本批已实际绘制。

| 文件 | 职责 |
|---|---|
| `BSP/lcd.c` | ST7789 初始化（RGB565 `0x3A=0x05`）、地址窗口、数据会话发送 |
| `BSP/spi.h/.c` | SPI2 `/2 = 36MHz` |
| `Src/ui_draw.c` / `Inc/ui_draw.h` | 固定命令队列、逐行像素生成、调色板与绘图 API |
| `Src/ui_assets.c` / `Inc/ui_assets.h` | 4bit 索引图片与内置 5x7 ASCII 字库 |
| `Src/app_ui.c` | 页面状态机、脏标志、超时与动画调度 |
| `BSP/touch_key.c/.h` | 单触摸键消抖、双击窗口、长按判定 |

## 2. 显示与颜色

- 屏幕 320×170，RGB565，高字节在前，整屏 108,800 字节。
- `UI_COLOR_HEX(rgb)` 将 0xRRGGBB 转为 RGB565；调色板：`BG 0x071426`、`PANEL 0x102D46`、`TRACK 0x26384A`、`TEXT 0xF4F8FC`、`MUTED 0x7E96AC`、`CYAN 0x39E7FF`、`GREEN 0x35E59A`、`YELLOW 0xFFD34D`、`RED 0xFF667A`、`ORANGE 0xE8541F`。
- 页面渐变背景由 `UI_GradientColorAt()` 按屏幕绝对 `(x,y)` 计算，因此局部渐变矩形与整屏背景逐像素一致，擦除旧框不留色块接缝。
- 开机 Logo 心形主色为调色板索引 5 = `0xEAA3`（#E8541F），与 `UI_COLOR_ORANGE` 一致；模式页顶部 `DOUBLE:SWITCH` 提示用 3/2 倍字号（7×10 字模、y=22），比模式名称/功率的 2 倍字号小一档。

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
| `UI_DrawText()` / `UI_DrawTextGradient()` / `UI_DrawTextGradientEx()` / `UI_DrawTextCenter()` | 纯色背景文本、渐变背景文本、分数倍渐变文本、居中文本（字符串复制到静态命令项） |
| `UI_DrawBitmapRegion()` / `UI_DrawBitmapPartial()` | 索引图片源列区域（0~8 级亮度）、左侧部分显示 |
| `UI_DrawBitmap()` / `UI_DrawBitmapScaled()` | 完整 4bit 索引图整数倍绘制、最近邻缩放到目标尺寸 |
| `UI_DrawPowerRing()` / `UI_DrawPowerRingGradient()` | 功率圆环，后者环外与中心孔用渐变背景 |
| `UI_DrawActivityBar()` | 充电活动指示条（不代表 SOC） |
| `UI_DrawFillCircle()` / `UI_DrawGearIcon()` | 实心圆、代码绘制齿轮图标 |
| `UI_DrawRoundRectOutline()` | 圆角矩形描边，框内外均用渐变背景 |
| `UI_DrawRoundRectStroke()` | **仅描边带**圆角矩形，只改写描边像素，不重绘框内文字与背景 |
| `UI_DrawRoundBar()` | 两端半圆的进度条 |

## 5. 模式页橙色框仅描边移动

`UI_COMMAND_ROUND_RECT_EDGE` 与 `UI_DrawRoundRectStroke()`：

- 用 `UI_RoundRectEdgePixel()` 判定像素是否落在描边带，判据与原 `UI_COMMAND_ROUND_RECT` 完全一致，旧框擦除与新框绘制逐像素对齐。
- 渲染时按行扫描出连续描边段，每段单独开一个单行窗口发送（每行通常只有左右两段 3px），非描边像素直接跳过。
- `restore_gradient=1` 时描边带按屏幕绝对坐标恢复页面渐变背景（擦旧框）；`=0` 时刷 `UI_COLOR_ORANGE`（画新框）。
- `AppUI_DrawSettingsCursor()` 只入队 2 条该命令，模式名、功率文字、渐变背景与顶部提示完全不动。

## 6. 关键参数

| 参数 | 值 | 说明 |
|---|---:|---|
| 屏幕 | 320×170 RGB565 | `0x3A=0x05`，SPI2 36MHz |
| 启动动画 | 150 + 900 + 1000 + 2200ms（约 4.25s） | 纯黑 → 图标淡入 → 文字展开 → Logo 停留 |
| 吉祥物换帧 | 180ms | 空闲动画当前 6 帧 |
| 活动条刷新 | 60ms / 步进 4 | 充电活动指示 |
| 稳定数值刷新 | 2000ms | 不影响动画和状态切换 |
| 实体按键参数 | `touch_key.h`（消抖 15ms / 双击 350ms / 长按 2000ms） | 详见《按键与页面逻辑实现说明》 |
| 子页超时 | 10000ms | 空闲子页与充电子页均为 10 秒 |

## 7. 页面一览

| 页面 | 说明 |
|---|---|
| BOOT | 上电图形淡入、双行文字展开并停留 |
| IDLE | 空闲动画主页，无设备时循环播放 |
| GEAR | 齿轮设置提示页，长按 2 秒进模式页 |
| MODE | 三模式选择页，单击仅移动橙色描边，双击确认 |
| CHARGE | 充电主页，含 108×90 充电小图 |
| POWER | 总功率页，整机总功率与三路明细 |
| DETAIL | 充电口详情页，A1→C1→C2 循环浏览 |
| OVERTEMP | NTC 过温全屏提示页 |
