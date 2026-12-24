#ifndef __BSP_USART_H
#define __BSP_USART_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

#define BSP_USART_BAUDRATE        115200U

#define BSP_USART_INSTANCE        USART1
#define BSP_USART_CLK_ENABLE()    do { __HAL_RCC_USART1_CLK_ENABLE(); } while (0)

#define BSP_USART_GPIO_PORT       GPIOA
#define BSP_USART_GPIO_CLK_ENABLE()  do { __HAL_RCC_GPIOA_CLK_ENABLE(); } while (0)

#define BSP_USART_TX_PIN          GPIO_PIN_7
#define BSP_USART_AF              GPIO_AF8_USART1

#define BSP_USART_TX_TIMEOUT      100U

void BSP_USART_Init(uint32_t baudrate);
void BSP_USART_DeInit(void);
void BSP_USART_SendByte(uint8_t byte);
void BSP_USART_SendString(const char *str);
void BSP_USART_SendBytes(const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif