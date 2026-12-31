#ifndef __BSP_FLASH_LOADER_H
#define __BSP_FLASH_LOADER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/* ============================================================================
 * 串口 bin 资源包 -> 外挂 SPI Flash 的落地参数（按需修改）
 * 总开关 BSP_FLASH_LOADER_ENABLED 定义在 Inc/main.h：
 *   0=关闭（默认，只保留串口 TX 日志，RX DMA 不启动，防止日志回环擦写资源）；
 *   1=开启（仅烧录资源包时临时打开，烧录完成后改回 0）。
 * ============================================================================ */
/* 资源包在 P25Q64 中的起始地址：从 0 开始，便于用编程器/回读工具核对。
 * 若后续要存放多份资源（例如页表 + 动画），可改为 0x00100000 等对齐地址。 */
#define FLASH_LOADER_BASE_ADDR          0x000000UL

/* 单次接收允许写入的最大资源大小；同时受实际芯片容量限制，取两者较小值。
 * 动画资源通常几百 KB~2MB，这里先给 2MB 上限，防止异常持续输入写满整片。 */
#define FLASH_LOADER_MAX_SIZE           (2UL * 1024UL * 1024UL)

/* 一包结束判定：串口连续 500ms 没有收到新数据，认为 PC 串口助手已发送完整个 bin。
 * 若串口助手按包发送且包间停顿超过 500ms，请调大此值或改用带长度头的协议。 */
#define FLASH_LOADER_END_TIMEOUT_MS     500U

/* 1=每包结束后回读做简单累加校验（额外耗时，调试阶段建议打开）；0=关闭 */
#define FLASH_LOADER_VERIFY_ENABLE      0U

/* 进度日志打印间隔：每累计 4KB 打印一次，避免高频 printf 阻塞主循环 */
#define FLASH_LOADER_LOG_STEP_BYTES     4096UL

typedef enum
{
  FLASH_LOADER_STATE_IDLE = 0U,   /* 等待首块数据，写指针位于 BASE */
  FLASH_LOADER_STATE_RECEIVING,   /* 正在接收并写入 Flash */
  FLASH_LOADER_STATE_DONE,        /* 空闲超时，本包已结束；下一块数据会开启新包 */
  FLASH_LOADER_STATE_ERROR        /* 越界/接收溢出/串口错误，已停止写入 */
} FlashLoaderState;

void             FlashLoader_Init(void);
void             FlashLoader_Process(void);
void             FlashLoader_Reset(void);
FlashLoaderState FlashLoader_GetState(void);
uint32_t         FlashLoader_GetWrittenBytes(void);
uint32_t         FlashLoader_GetLastChecksum(void);

#ifdef __cplusplus
}
#endif

#endif
