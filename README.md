# PY32F032 多口充电器 UI 固件

> 独立版本迭代仓库，对应 `Project_Charge_PY32F032/MDK-ARM` 工程本体。
> **与本账号下 `mark200312/mark`（JL701N 车载香薰 WS2812 灯板项目）完全无关，请勿混用。**

## 1. 项目定位

基于 PY32F032 的充电器显示与交互固件：ST7789 320×170 RGB565 直接绘图（不用 LVGL、不用动态内存与浮点），单触摸键由 SysTick 定时中断每 10ms 采样并实现单击/双击/长按，驱动两颗 HY5334 与 NTC，管理三档功率分配模式；外挂 P25Q64H 8MB Flash 规划存放高清动画资源。

## 2. 硬件平台

| 项目 | 规格 |
|---|---|
| MCU | PY32F032，HSI 8MHz × PLL 9 = 72MHz，64KB Flash / 8KB SRAM |
| 屏幕 | ST7789，320×170，RGB565（`0x3A=0x05`），SPI2 `/2 = 36MHz`，高字节在前 |
| 触摸按键 | TTP233H-HA6（与富满 TC233A 同脚位同逻辑），PA1，高电平有效 + 内部下拉；SysTick 定时中断 10ms 采样 |
| 充电管理 | 两颗 HY5334（chip1 = C1；chip2 = C2+A1，A 口由主控 ADC 采样拆分） |
| 温度 | NTC 采样，超警告阈值进全屏过温页并带回滞 |
| 外挂 Flash | P25Q64H（8MB），`BSP_P25Q64_ENABLED = 1`，上电初始化并自检 |

## 3. 目录结构

```
Project.uvprojx / Project.uvoptx   Keil MDK 工程文件（仓库根目录即 MDK-ARM）
BSP/                                lcd / spi / touch_key / hy5534 / adc / iic / ntc / p25q64 / usart
Src/                                main / py32f032_it（SysTick 中断） / app_ui / ui_draw / ui_assets / ui_lang_cn_assets / ui_boot_logo / power_allocator / ntc 等
Inc/                                对应头文件与调色板、资源尺寸定义
tools/                              gen_lang_cn_assets.py（中英 1bit 点阵与设计稿图标生成器）、pack_ui_assets.py
Drivers/                            PY32F032 HAL 驱动与 CMSIS 设备头文件
DebugConfig/                        Keil 调试配置
.trae/documents/                    功率模式与 PDO 计算等设计资料
工程总架构说明.md                    硬件、模块分层、关键参数、构建与烧录
按键与页面逻辑实现说明.md            手势参数、页面分派、超时与局部刷新
直接绘图UI逻辑说明.md                命令队列、绘图 API、颜色与页面一览
CHANGELOG.md                        版本迭代记录
```

## 4. 编译与烧录

1. 用 Keil MDK 打开根目录 `Project.uvprojx`（路径全部为相对路径，clone 后无需重配）。
2. 编译基线（2026-12-30 实测）：**0 Error，25 Warning**（全部为文件末尾无换行），
   `Code=38340 / RO=19988 / RW=212 / ZI=4924`。
3. 命令行编译：
   ```bat
   "D:\软件工程\keil\UV4\UV4.exe" -b "Project.uvprojx" -j0
   ```
4. 烧录 `Output\Project.hex`（生成物已由 `.gitignore` 排除，不入库）。

> 外挂 Flash 的心宝高清动画资源是独立 bin，经 USART1 + DMA 裸流由串口助手单独烧录，与 MCU 的 hex 是两码事，也不在本仓库中。

## 5. 当前版本

- **v1.1.0**（2026-12-30）：在 v1.0.0 基础上新增齿轮长按后的设置主页 / 充电模式 / 语言子页流程、中英双语同时编入与运行时切换（1bit 点阵）、设计稿图标与多轮实机排版对齐，详见 `CHANGELOG.md`。

## 6. 文档索引

| 文档 | 内容 |
|---|---|
| `工程总架构说明.md` | 硬件平台、模块分层、关键参数、页面事件流、构建烧录 |
| `按键与页面逻辑实现说明.md` | TTP233H 极性与双击判据、SysTick 10ms 定时中断采样、10 个页面分派（含 SETTINGS_MAIN / LANGUAGE）、10s 超时、三处橙框仅描边移动 |
| `直接绘图UI逻辑说明.md` | 命令队列、RGB565 调色板、绘图 API 一览、1bit 中英点阵与运行时语言切换、启动动画与页面布局 |
