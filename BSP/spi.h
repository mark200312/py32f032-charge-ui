#ifndef __BSP_SPI_H
#define __BSP_SPI_H

#ifdef __cplusplus
extern "C" {
#endif

#include "py32f0xx_hal.h"
#include <stdint.h>

/*
 * LCD 硬件连接（对应新屏幕原理图 J1 / U8）：
 *   LCD_SCL  -> PA0  (U8-6,  SPI2_SCK,  AF0)
 *   LCD_SDA  -> PA4  (U8-10, SPI2_MOSI, AF2)
 *   LCD_CS   -> PA5  (U8-11, GPIO，低电平有效)
 *   LCD_DC   -> PA11 (U8-21, GPIO，0=命令，1=数据)
 *   LCD_RES  -> PA12 (U8-22, GPIO，低电平有效)
 *   LCD_EN2  -> PA8  (U8-18, GPIO，低电平开启 Q10 和屏幕 VDD/背光)
 *   LCD_TE   -> PB2  (U8-17, GPIO 输入，厂家初始化已开启 TE)
 *   LCD_SDO  -> 未连接，SPI2 配置为双线模式，MISO 悬空不接
 */
#define LCD_SPI_INSTANCE             SPI2
#define LCD_SPI_BAUDRATE_PRESCALER   SPI_BAUDRATEPRESCALER_2
#define LCD_SPI_TIMEOUT_MS           1000U

#define LCD_SCL_GPIO_PORT            GPIOA
#define LCD_SCL_GPIO_PIN             GPIO_PIN_0
#define LCD_SCL_GPIO_AF              GPIO_AF0_SPI2

#define LCD_SDA_GPIO_PORT            GPIOA
#define LCD_SDA_GPIO_PIN             GPIO_PIN_4
#define LCD_SDA_GPIO_AF              GPIO_AF2_SPI2

#define LCD_CS_GPIO_PORT             GPIOA
#define LCD_CS_GPIO_PIN              GPIO_PIN_5

#define LCD_DC_GPIO_PORT             GPIOA
#define LCD_DC_GPIO_PIN              GPIO_PIN_11

#define LCD_RES_GPIO_PORT            GPIOA
#define LCD_RES_GPIO_PIN             GPIO_PIN_12

#define LCD_BL_GPIO_PORT             GPIOA
#define LCD_BL_GPIO_PIN              GPIO_PIN_8

#define LCD_TE_GPIO_PORT             GPIOB
#define LCD_TE_GPIO_PIN              GPIO_PIN_2

/* SPI2 和 LCD 控制引脚初始化；72 MHz PCLK 下 SCK=PCLK/8=9 MHz。 */
HAL_StatusTypeDef BSP_LCD_SPI2_Init(void);

/* LCD 4 线 SPI 阻塞写接口，用于初始化、命令、地址参数和小块独立数据。 */
HAL_StatusTypeDef BSP_LCD_WriteCommand(uint8_t command);
HAL_StatusTypeDef BSP_LCD_WriteData(uint8_t data);
HAL_StatusTypeDef BSP_LCD_WriteDataBuffer(const uint8_t *data, uint32_t size);

/* 连续显存会话：开始和结束管理 CS，中间可多次阻塞发送并复用同一缓冲区。 */
void BSP_LCD_DataSessionBegin(void);
HAL_StatusTypeDef BSP_LCD_DataSessionWrite(const uint8_t *data, uint32_t size);
void BSP_LCD_DataSessionEnd(void);

/* LCD 硬件复位与背光控制。 */
void BSP_LCD_HardwareReset(void);
void BSP_LCD_SetBacklight(uint8_t enable);

#ifdef __cplusplus
}
#endif

#endif
