#ifndef __BSP_NTC_H
#define __BSP_NTC_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * NTC 硬件与换算参数（与原理图/规格书一一对应）。
 * 原理图：VIN_3V -- R44 100K --+-- PB0(ADC_IN8)
 *                              +-- RNTC 100K -- SGND
 * 规格书：BMF52B104F3950，R25=100kΩ，B25/50=3950K。
 * 温度换算采用离线按 B 公式生成的 ADC 码表，运行时只做查表和线性插值，
 * 不引入浮点数学库，适合本工程 8KB RAM / 64KB Flash 的资源约束。
 */
#define NTC_R25_OHM                 100000U /* NTC 在 25°C 时的标称阻值，单位 Ω。 */
#define NTC_B_VALUE                 3950U   /* B25/50 值，单位 K。 */
#define NTC_PULLUP_OHM              100000U /* 原理图 R44 上拉阻值，单位 Ω。 */
#define NTC_ADC_FULL_SCALE          4095U   /* 12 位 ADC 满量程码值。 */

/*
 * 过温阈值，单位 0.1°C，集中放在头文件便于整机调试时修改。
 * 两级都只做提示，不做降功率或断充（硬件是否支持切断尚待确认）。
 */
#define NTC_WARN_DECI_C             600     /* 60.0°C：警告阈值，进入全屏过温提示页。 */
#define NTC_PROTECT_DECI_C          750     /* 75.0°C：严重阈值，日志升级为 PROTECT。 */
#define NTC_HYSTERESIS_DECI_C       30      /* 3.0°C 回滞，防止温度在阈值附近来回跳变刷屏。 */

/* 采样与日志节奏：主循环每 500ms 调用一次 NTC_Update()。 */
#define NTC_FILTER_DEPTH            4U      /* 4 点滑动平均，约 2 秒响应时间。 */
#define NTC_LOG_PERIOD_UPDATES      4U      /* 常态日志每 4 次更新（约 2 秒）打印一次。 */

/* 传感器开短路判定：分压节点接近 0 或接近满量程时视为 NTC 异常。 */
#define NTC_CODE_SHORT_MAX          10U     /* 码值过小说明 NTC 短路或对地短接。 */
#define NTC_CODE_OPEN_MIN           4080U   /* 码值过大说明 NTC 开路，节点被上拉到 VIN。 */

/* 过温等级：UI 和日志共用，数值越大越严重。 */
typedef enum
{
  NTC_LEVEL_NORMAL = 0,  /* 正常：低于警告阈值。 */
  NTC_LEVEL_WARN,        /* 警告：达到 NTC_WARN_DECI_C。 */
  NTC_LEVEL_PROTECT      /* 严重：达到 NTC_PROTECT_DECI_C。 */
} NTC_Level;

/* 对外温度状态，单次采样结果的有效性、温度和等级。 */
typedef struct
{
  uint8_t valid;       /* 1=最近一次采样有效；0=ADC 失败或 NTC 开短路。 */
  int16_t temp_deci_c; /* 温度，单位 0.1°C；valid=0 时保留上一次有效值。 */
  uint8_t level;       /* 当前过温等级，见 NTC_Level。 */
} NTC_State;

/*
 * @brief  初始化 NTC 模块的软件状态。
 * @note   只清空滤波缓存、温度和等级，不访问 ADC；ADC 由 BSP_ADC_Init() 负责。
 * @note   必须在 BSP_ADC_Init() 成功之后、进入主循环之前调用。
 */
void NTC_Init(void);

/*
 * @brief  执行一次温度采样、换算、滤波和阈值判断，并输出日志。
 * @note   内部调用 BSP_ADC_ReadNtcRaw()，单次约 2ms，只允许在主循环中每 500ms 调用。
 * @note   阈值判断带 3°C 回滞；等级变化时立即打印日志，常态下约 2 秒打印一次温度。
 * @note   本函数只报告温度，不修改任何功率配置，也不改变充电状态。
 */
void NTC_Update(void);

/*
 * @brief  获取最近一次温度状态副本。
 * @return 当前 NTC_State；UI 可据此决定是否显示过温提示页。
 * @note   返回值是结构体拷贝，调用者无需加锁；所有更新都发生在主循环上下文。
 */
NTC_State NTC_GetState(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_NTC_H */
