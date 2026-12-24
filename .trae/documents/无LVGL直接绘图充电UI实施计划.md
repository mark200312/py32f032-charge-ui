# 无 LVGL 直接绘图充电 UI 实施计划

## Context

PY32F032 仅有 64KB Flash、8KB RAM。当前精简 LVGL 基础页面已占用约 54.2KB Flash、6.2KB RAM，继续增加图片、动画和多页面会压缩充电业务及字库空间。现改为保留成熟 SPI2/ST7789 驱动，移除 LVGL 编译依赖，以固定区域直接绘图实现完整动态充电 UI。

已确认首版约束：使用内置原创简化吉祥物和程序化圆环；主充电页、双口详情页、吉祥物页临时自动轮播并预留按键事件；底部为充电活动指示动画，不冒充真实 SOC；本阶段不初始化、擦写或依赖 P25Q64。

## 模块划分

| 模块 | 职责 |
|---|---|
| `BSP/lcd.c/.h` | 保留 `LCD_Init()`、`lcd_draw_area()`，删除 LVGL flush、显示注册和 LVGL 缓冲 |
| `Src/ui_draw.c`、`Inc/ui_draw.h` | 两行缓冲、裁剪、矩形/卡片、文字、调色板位图、整数圆环、活动条绘制 |
| `Src/ui_assets.c`、`Inc/ui_assets.h` | ASCII 与大号数字字库、颜色表、原创像素吉祥物帧和图标等 `static const` 资源 |
| `Src/app_ui.c`、`Inc/app_ui.h` | UI 数据快照、页面状态机、动画计时、局部脏区刷新、整数定点格式化 |
| `Src/main.c` | 将两路 HY5334 采样结果和状态送入 UI，保留 500ms 采样与主循环调度 |
| `Project.uvprojx` | 排除 LVGL 分组，加入直接绘图源码，保持现有尺寸优化、MicroLIB、LTCG |

不引入动态内存、全屏 framebuffer、浮点运算、通用 `sprintf` 或 PNG/BMP 运行时解码。

## 实施步骤

### 1. 移除 LVGL 并建立可编译绘图底座

- 从 [lcd.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/lcd.c) 和 [lcd.h](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/lcd.h) 删除 `lvgl.h`、`lv_disp_flush()`、`lv_port_disp_init()` 及 LVGL 专用宏；保留横屏 320×170、Y 偏移 35、RGB565 字节交换和 SPI 错误处理。
- 新建 `ui_draw`，使用唯一静态 `uint16_t line_buf[320 * 2]`（1280 字节），按最多两行生成像素并调用 `lcd_draw_area()`。所有输入矩形先裁剪到屏幕，避免底层越界。
- 提供 `UI_DrawFillRect()`、`UI_DrawText()`、`UI_DrawBitmap()`、`UI_DrawPowerRing()`、`UI_DrawActivityBar()`。文字和位图支持背景覆盖，保证数值变短时无残影。
- 从 Keil Target 移除 LVGL 编译分组、`LV_CONF_INCLUDE_SIMPLE` 和 LVGL include 路径，不删除磁盘源码；加入 `ui_draw.c`、`ui_assets.c`。此阶段先以静态页面验证编译和显示链路。

### 2. 内置资源与完整页面布局

- 在 `ui_assets` 中放置紧凑 1bpp 字库、必要的放大数字字形、调色板像素吉祥物 3～4 帧（睁眼、眨眼、闪电动作）及小图标；大吉祥物采用整数最近邻放大，避免重复存储大图。
- 主充电页：顶部状态卡片、吉祥物动画、总功率圆环、两路电压/电流摘要、充电状态和活动指示条。
- 双口详情页：分别显示 CH1/CH2 的电压、电流、功率、接入和错误状态，避免把两颗芯片错误映射成未经确认的物理口名称。
- 吉祥物页：较大帧动画、整机总功率和当前状态。
- 圆环只使用整数半径平方与分段比例，不调用三角函数；满环对应集中配置的 `UI_POWER_MAX_MW`，未确认产品额定功率前仅作为相对功率刻度，不在页面标注虚构额定值。

### 3. 动态数据、动画与页面状态机

- 在 [app_ui.h](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Inc/app_ui.h) 保留 `AppUI_Init()`、`AppUI_Process()`，新增 `AppUI_UpdatePort()` 和 `AppUI_HandleEvent()`；事件包含 NEXT/BACK/SELECT，供后续真实按键使用。
- UI 保存两路电压 mV、电流 mA、功率 mW、有效/接入/错误状态及总功率快照。自行生成 `12.34V`、`3.20A`、`45.0W` 等定长文本，数值区域先铺背景再画字。
- [main.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Src/main.c) 每次 `HY5334_ReadData()` 后，无论 OK、NOT_ATTACHED 或错误都调用 `AppUI_UpdatePort()`；仅 OK 且 `data.valid` 时采用测量值，其余显示 `IDLE` 或 `ERR`，不沿用旧数据。
- `AppUI_Process()` 使用 `HAL_GetTick()` 调度，不用延时制造动画：吉祥物周期换帧，活动条仅在有效充电时流动；页面切换时整页重绘，平时只更新数值、圆环、吉祥物或活动条包围盒。
- 首版临时定时轮播三个页面，并保留事件切换入口。SPI 传输仍可为阻塞式，但状态机中不使用长时间 `HAL_Delay()`。

### 4. 工程清理与容量收敛

- 清除 AppUI、LCD 注释中的 LVGL 描述；保留 `lv_conf.h` 和 LVGL 磁盘目录但不再参与构建。
- 不增加 P25Q64 初始化或测试写入，不影响已有驱动。
- 全量 Rebuild 后检查 map 中无 `lv_*` 对象和 LVGL 缓冲；最终满足 ROM≤65536 字节、RAM≤8192 字节，目标至少保留 4KB Flash 和 1KB RAM 供后续业务使用。
- 若超出目标，优先缩减资源帧尺寸/颜色深度和未使用字形，不牺牲 HY5334 数据更新与基本动画。

## 验证

1. **构建验证**：Keil Clean/Rebuild，要求 0 errors；检查 AXF/HEX/BIN 和 `Output/Project.map` 的最终 Flash/RAM，不沿用旧构建数据。
2. **静态显示验证**：下载后确认 320×170 方向、颜色、Y 偏移、文字和边缘裁剪正常，无花屏和旧字符残留。
3. **动画验证**：吉祥物眨眼/动作、功率圆环变化、充电活动条和三个页面轮播均能运行，页面切换无整屏异常闪烁。
4. **数据验证**：分别接入两路负载，检查电压、电流、功率随 HY5334 采样更新；拔出显示 IDLE，模拟/出现读取错误显示 ERR，数值位数变化无残影。
5. **持续运行验证**：观察多轮页面切换和动画，确认主循环充电采样未被长延时阻塞，RAM 不增长。
6. **交付边界**：首版为原创简化视觉，不承诺截图像素级复刻；活动条不是电池 SOC；自动轮播和按键接口在获得真实按键定义后再替换为正式交互。实际显示效果需硬件下载确认。
