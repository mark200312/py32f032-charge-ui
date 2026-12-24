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
