#ifndef __BSP_LCD_H
#define __BSP_LCD_H

#ifdef __cplusplus
extern "C" {
#endif

#include "py32f0xx_hal.h"
#include <stdint.h>

/* 横屏分辨率 320×170：MADCTL 设置 MV=1 后，列地址对应物理行、行地址对应物理列。 */
#define LCD_WIDTH                    320U
#define LCD_HEIGHT                   170U

/* 横屏窗口映射：CASET=0~319（对应物理行 0~319），RASET=35~204（对应物理列 35~204）。 */
#define LCD_X_OFFSET                 0U
#define LCD_Y_OFFSET                 35U

/* UI 单行 RGB565 像素缓冲：320 像素×2 字节=640 字节；LCD 驱动内部另有 640 字节字节序整理缓冲。 */
#define LCD_LINE_BUFFER_PIXELS       LCD_WIDTH

/* ======================== 底层 LCD 硬件驱动接口 ======================== */

/**
 * @brief  初始化 SPI2 和屏幕公共电源，复位 ST7789P3 并发送厂家初始化序列。
 * @retval HAL_OK 表示初始化成功，其他值表示 SPI 通信失败。
 */
HAL_StatusTypeDef LCD_Init(void);

/**
 * @brief  设置完整绘图区域并发送 RAMWR，随后开始连续阻塞像素会话。
 * @param  x1,y1 区域左上角坐标，从 0 开始。
 * @param  x2,y2 区域右下角坐标，包含该坐标。
 * @retval HAL_OK 表示窗口已接受且 CS 已拉低，其他值表示命令发送失败。
 */
HAL_StatusTypeDef lcd_draw_area_begin(uint16_t x1, uint16_t y1,
                                      uint16_t x2, uint16_t y2);

/**
 * @brief  在当前区域会话中阻塞发送一批 RGB565 像素。
 * @param  color_buf 像素缓冲区，函数会原地交换每个像素的高低字节。
 * @param  pixel_count 本次发送的像素数量，最多为 LCD_LINE_BUFFER_PIXELS。
 * @retval HAL_OK 表示全部发送完成，返回后调用者可立即复用缓冲区。
 */
HAL_StatusTypeDef lcd_write_pixels_blocking(uint16_t *color_buf, uint32_t pixel_count);

/**
 * @brief  结束当前区域像素会话并拉高 CS。
 * @param  无。
 * @retval 无。
 */
void lcd_draw_area_end(void);

#ifdef __cplusplus
}
#endif

#endif
