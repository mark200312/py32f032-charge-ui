#ifndef __DEBUG_LOG_H
#define __DEBUG_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdio.h> /* 日志开启时提供 printf() 声明，最终由 USART1 的 fputc() 输出。 */

/*
 * 全工程日志总开关：1=编译并输出日志，0=完全移除日志调用和格式字符串。
 * 发布固件时将该宏改为 0U，不需要逐个删除各模块中的日志语句。
 */
#ifndef APP_DEBUG_LOG_ENABLE
#define APP_DEBUG_LOG_ENABLE 1U
#endif

#if (APP_DEBUG_LOG_ENABLE != 0U)
/* 普通运行日志：保留调用参数求值和 printf() 输出，仅允许在主循环上下文使用。 */
#define APP_LOG_INFO(...)  ((void)printf(__VA_ARGS__))
/* 错误日志：与普通日志共用串口通道，使用独立名称便于检索和统一维护。 */
#define APP_LOG_ERROR(...) ((void)printf(__VA_ARGS__))
#else
/* 关闭后不展开参数，避免日志字符串占用 Flash，也避免额外串口运行时间。 */
#define APP_LOG_INFO(...)  ((void)0)
#define APP_LOG_ERROR(...) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* __DEBUG_LOG_H */
