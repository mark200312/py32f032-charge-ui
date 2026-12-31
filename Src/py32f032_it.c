#include "main.h"
#include "py32f032_it.h"
#include "touch_key.h"

/******************************************************************************/
/*          Cortex-M0+ Processor Interruption and Exception Handlers          */
/******************************************************************************/
/**
  * @brief This function handles Non maskable interrupt.
  */
void NMI_Handler(void)
{
}

/**
  * @brief This function handles Hard fault interrupt.
  */
void HardFault_Handler(void)
{
  while (1)
  {
  }
}

/**
  * @brief This function handles System service call via SWI instruction.
  */
void SVC_Handler(void)
{
}

/**
  * @brief This function handles Pendable request for system service.
  */
void PendSV_Handler(void)
{
}

/**
  * @brief This function handles System tick timer.
  */
void SysTick_Handler(void)
{
  HAL_IncTick();
  /* 每 1ms 进入，内部按 10ms 节拍扫描 PA1；与 LCD 阻塞 SPI 发送彻底解耦，
   * 避免空闲动画页把主循环拖慢后漏采短按。中断内只采样入队，不打印、不绘图。 */
  BSP_TouchKey_SysTick();
}

/**
  * @brief This function handles EXTI lines 2 and 3 (HY5334 MP1/MP2).
  */
void EXTI2_3_IRQHandler(void)
{
  HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_2);
  HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_3);
}

/**
  * @brief This function handles USART1 global interrupt (IDLE / error for RX DMA).
  * @note  USART1_RX 的逐字节搬运由 DMA 完成，因此不开启 RXNE 中断；
  *        本中断只负责检测线路空闲(IDLE)以截取不足 512 字节的尾块，
  *        具体缓冲交接逻辑在 BSP/usart.c 的 BSP_USART_IRQHandler() 中实现。
  */
void USART1_IRQHandler(void)
{
  BSP_USART_IRQHandler();
}

/**
  * @brief This function handles DMA1 channel2 global interrupt (USART1_RX).
  * @note  DMA1_Channel1 已被 LCD SPI2_TX 占用，USART1_RX 映射在 Channel2；
  *        块满(TC)时由 HAL_DMA_IRQHandler 回调 BSP_USART_RxDmaCpltCallback() 切换缓冲。
  */
void DMA1_Channel2_IRQHandler(void)
{
  BSP_USART_DMA_IRQHandler();
}













/************************ (C) COPYRIGHT Puya *****END OF FILE******************/
