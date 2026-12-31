#ifndef __MAIN_H
#define __MAIN_H

#ifdef __cplusplus
extern "C" {
#endif

#include "py32f0xx_hal.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "debug_log.h"     // 全工程统一日志总开关及信息/错误输出宏

/* ============================================================================
 * 串口 bin 资源包烧录总开关（放在所有 BSP 头文件之前，保证全工程可见）
 *   0 = 关闭（日常调试/正常运行请保持 0）：
 *       USART1 只保留 TX 日志，RX DMA、IDLE 中断、DMA1_Channel2 中断全部不使能，
 *       彻底杜绝“TX→RX 回环日志被当成资源包擦写外挂 Flash”以及串口中断干扰按键扫描。
 *   1 = 开启（仅烧录心宝动画资源包时临时改为 1，烧完立刻改回 0）：
 *       才启动 USART1_RX DMA 与 FlashLoader 状态机。
 *   注意：本宏独立于 BSP_P25Q64_ENABLED，关闭本开关不影响外挂 Flash 的正常读取播放。
 * ============================================================================ */
#ifndef BSP_FLASH_LOADER_ENABLED
#define BSP_FLASH_LOADER_ENABLED    0U
#endif

#include "usart.h"
#include "p25q64.h"       // SPI Flash驱动
#include "spi.h"          // LCD SPI2底层驱动
#include "iic.h"
#include "hy5534.h"

#include "lcd.h"           // ST7789屏幕驱动及RGB565区域绘图接口
// #include "key.h"          // 按键驱动（单击/双击/长按）
// #include "fault.h"        // 故障检测与保护

/******************************************************************************
 * 全局公共函数声明
 *****************************************************************************/
void SystemClock_Config(void);   // 系统时钟配置
void System_Init(void);          // 所有硬件统一初始化
void Error_Handler(void);        // 错误处理
void APP_ErrorHandler(void);


#ifdef __cplusplus
}
#endif

#endif 

/************************ (C) COPYRIGHT Puya *****END OF FILE******************/
