#ifndef __BSP_USART_H
#define __BSP_USART_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/* ============================================================================
 * USART1 基础通信参数（TX 沿用 PA7，RX 新增 PA15）
 * 数据手册表 3-3：PA7 AF8 = USART1_TX，PA15 AF1 = USART1_RX
 * ============================================================================ */
#define BSP_USART_BAUDRATE        115200U

#define BSP_USART_INSTANCE        USART1
#define BSP_USART_CLK_ENABLE()    do { __HAL_RCC_USART1_CLK_ENABLE(); } while (0)

#define BSP_USART_GPIO_PORT       GPIOA
#define BSP_USART_GPIO_CLK_ENABLE()  do { __HAL_RCC_GPIOA_CLK_ENABLE(); } while (0)

#define BSP_USART_TX_PIN          GPIO_PIN_7
#define BSP_USART_TX_AF           GPIO_AF8_USART1
#define BSP_USART_RX_PIN          GPIO_PIN_15
#define BSP_USART_RX_AF           GPIO_AF1_USART1
#define BSP_USART_AF              BSP_USART_TX_AF   /* 兼容旧代码中的 BSP_USART_AF 宏 */

#define BSP_USART_TX_TIMEOUT      100U

/* ============================================================================
 * USART1_RX 的 DMA 资源（DMA1_Channel1 已被 LCD SPI2_TX 占用，因此选 Channel2）
 * SYSCFG->CFGR3 支持把任意 DMA 通道映射到任意外设请求，这里映射为 USART1_RX(7)
 * ============================================================================ */
#define BSP_USART_RX_DMA_CHANNEL        DMA1_Channel2
#define BSP_USART_RX_DMA_IRQn           DMA1_Channel2_IRQn
#define BSP_USART_RX_DMA_MAP            DMA_CHANNEL_MAP_USART1_RX
#define BSP_USART_RX_DMA_PRIO           3U   /* 与 SysTick(3) 同级，绝不抢占 1ms 时基，避免 HAL_GetTick() 停摆导致按键消抖失效 */

/* 双缓冲每块大小：512 字节 = 2 个 Flash 页；115200 下约 44ms 收满一块，
 * 而写 2 页 Flash 典型 < 6ms，给主循环留出充足处理窗口。
 * 当前工程 RW+ZI(含栈)=4928B，8KB SRAM 剩余 3264B，2*512=1024B 后仍有 2KB 余量。 */
#define BSP_USART_RX_CHUNK_SIZE        512U
#define BSP_USART_RX_BUF_COUNT         2U

/* 中断优先级：数值越小优先级越高（Cortex-M0+ 仅 2 位，0~3） */
#define BSP_USART_IRQ_PREEMPT_PRIO     3U   /* 与 SysTick(3) 同级，RX 异常流量不会饿死按键与 UI 计时 */

/* 原有发送接口 */
void BSP_USART_Init(uint32_t baudrate);
void BSP_USART_DeInit(void);
void BSP_USART_SendByte(uint8_t byte);
void BSP_USART_SendString(const char *str);
void BSP_USART_SendBytes(const uint8_t *data, uint32_t len);

/* ============================================================================
 * DMA + 空闲中断接收接口（仅当 Inc/main.h 中 BSP_FLASH_LOADER_ENABLED=1 时生效）
 * 说明：
 *   - BSP_FLASH_LOADER_ENABLED=0 时 RX DMA/中断完全不初始化，PA15 仅作普通上拉输入，
 *     TX 日志照常输出；下列接口保留空实现以保证链接兼容；
 *   - DMA 在后台持续把 USART1->DR 的字节搬到双缓冲，无需 RXNE 接收中断；
 *   - 一块收满(DMA TC) 或 线路空闲(IDLE) 时，ISR 只做“缓冲交接 + 重启 DMA”；
 *   - 主循环调用 BSP_USART_TakeRxChunk() 取出已满块，写完 Flash 后再取下一块；
 *   - 返回的指针指向驱动内部静态缓冲，单次取走后在本轮处理完之前不可再取下一块。
 * ============================================================================ */
void     BSP_USART_StartRx(void);            /* 外挂 Flash 就绪后正式启动 DMA 接收 */
bool     BSP_USART_TakeRxChunk(const uint8_t **buf, uint16_t *len);
uint32_t BSP_USART_GetRxOverrunCount(void);  /* 主循环来不及消费导致缓冲不够的次数 */
uint32_t BSP_USART_GetRxErrorCount(void);    /* USART 溢出/帧错误等计数 */
void     BSP_USART_ResetRxStats(void);       /* 开始新资源包前重置统计 */

/* 中断入口转发函数：由 py32f032_it.c 调用，保持 husart1/hdma 句柄在 usart.c 内部私有 */
void BSP_USART_IRQHandler(void);
void BSP_USART_DMA_IRQHandler(void);

#ifdef __cplusplus
}
#endif

#endif
