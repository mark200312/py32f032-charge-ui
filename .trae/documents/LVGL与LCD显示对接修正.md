# Context

现有 Keil 工程已加入 LVGL 8.3.11，且工程内 `LVGL/lvgl` 的必要源码与下载目录一致；core、draw、draw/sw、font、hal、misc、widgets、extra 分组和 IncludePath 均可用，无需重复添加源码或改成外部路径。当前 LCD/LVGL 显示端没有实际运行：`Src/main.c` 中 `AppUI_Init()`、`AppUI_Process()` 被注释，`Src/app_ui.c` 和 `Inc/app_ui.h` 整体被注释，map 文件明确显示 `LCD_Init`、`lv_port_disp_init` 和绘图缓冲被链接器移除。另一个问题是 320×5 RGB565 绘图缓冲占 3200 字节，再叠加 3072 字节 LVGL 堆后，对 PY32F032 的 8KB RAM 风险较高。

目标是以最小改动启用现有 LCD/SPI2/LVGL 端口，在 320×170 屏幕上显示一个简单测试界面，并保留现有充电、HY5334、SPI Flash 业务逻辑。

# 实施步骤

1. **降低 RAM 占用**
   - 修改 `BSP/lcd.h`：将 `LCD_LVGL_DRAW_BUF_LINES` 从 5 调为 2，使绘图缓冲降为 1280 字节，并同步中文注释。
   - 修改 `Inc/lv_conf.h`：保持 `LV_COLOR_DEPTH=16`、`LV_COLOR_16_SWAP=0`、`LV_MEM_SIZE=3KB` 和 `LV_TICK_CUSTOM=1`；更新 RAM 预算注释。
   - 简单验证界面不使用 Flex、Grid 和默认主题，将 `LV_USE_FLEX`、`LV_USE_GRID`、`LV_USE_THEME_DEFAULT` 设为 0，避免额外堆分配。
   - 将 `LV_LAYER_SIMPLE_BUF_SIZE` 降为 512，并显式设置 `LV_LAYER_SIMPLE_FALLBACK_BUF_SIZE=256`，避免默认图层缓冲过大。

2. **重建应用 UI 接口**
   - 修改 `Inc/app_ui.h`：启用正常头文件保护，仅公开 `AppUI_Init()` 和 `AppUI_Process()`，不恢复旧文件中依赖缺失模块的充电 UI 状态机。
   - 修改 `Src/app_ui.c`：实现最小 LVGL 测试界面。
     - `AppUI_Init()` 依次调用 `LCD_Init()`、`lv_init()`、`lv_port_disp_init()`；LCD 初始化失败时通过 UART 报错并禁止后续 LVGL 处理。
     - 创建深色背景、标题和计数值两个 label，显式设置文字颜色，不依赖默认主题。
     - `AppUI_Process()` 每次调用 `lv_timer_handler()`，并每 500ms 更新一次计数文字，以验证 HAL 时基、局部刷新和 SPI 显示链路。

3. **接入主程序**
   - 修改 `Src/main.c`：在 `System_Init()` 后调用 `AppUI_Init()`，在主循环中每次调用 `AppUI_Process()`，保留现有 HY5334、Flash 测试和 10ms 延时。
   - 不修改 `Src/py32f032_it.c`：当前 `SysTick_Handler()` 已调用 `HAL_IncTick()`，而 `lv_conf.h` 已使用 `HAL_GetTick()` 作为 LVGL 自定义时基，不再重复调用 `lv_tick_inc()`。（此为该 LVGL 验证阶段的历史结论；后续无 LVGL 版本已在 `SysTick_Handler()` 增加 `BSP_TouchKey_SysTick()` 做 10ms 定时中断按键采样，见《按键与页面逻辑实现说明》。）
   - 不修改 `BSP/lcd.c`：现有 `lcd_draw_area()`、阻塞式 `lv_disp_flush()` 和 `lv_port_disp_init()` 已符合 LVGL 8.3 接口。

4. **保持现有 Keil 源文件配置**
   - `Project.uvprojx` 当前必要源码齐全，字体分组已包含 `lv_font.c`、`lv_font_fmt_txt.c`、`lv_font_montserrat_14.c`，不加入 demos/examples/tests/GPU 后端。
   - 保留 `LV_CONF_INCLUDE_SIMPLE`、`.\Inc` 和 `.\LVGL\lvgl` 路径；工程内副本与下载的 8.3.11 一致，避免无意义地重定向 85 个工程条目。

# 验证

1. 静态检查初始化调用链：`main -> AppUI_Init -> LCD_Init/lv_init/lv_port_disp_init -> lv_disp_flush -> lcd_draw_area -> SPI2`。
2. 使用可用的 Keil ARMCC5 对工程全量 Rebuild；要求 0 errors，不新增应用层隐式声明或未定义符号。
3. 检查 `Output/Project.map`：LCD/LVGL 函数不再被移除；绘图缓冲为 1280 字节，LVGL 堆为 3072 字节；`RW-data + ZI-data <= 8192`，Flash 不超过 64KB。
4. 若本环境无法调用 Keil，则明确说明未完成实际编译，并完成工程文件、配置和调用链静态核对。
5. 上屏后应显示标题和持续变化的计数；颜色异常时优先检查 RGB565 交换配置，方向颠倒时仅调整 ST7789 MADCTL，不改变 LVGL 对接逻辑。
