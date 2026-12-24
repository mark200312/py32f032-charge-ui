#ifndef __POWER_ALLOCATOR_H
#define __POWER_ALLOCATOR_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "hy5534.h"

/* 三个物理端口的在位掩码；调用者可按位组合表示多口同时插入。 */
#define POWER_ALLOCATOR_PORT_C1       (1U << 0) /* 芯片 1 对应的独立 USB-C1。 */
#define POWER_ALLOCATOR_PORT_C2       (1U << 1) /* 芯片 2 对应的 USB-C2。 */
#define POWER_ALLOCATOR_PORT_A1       (1U << 2) /* 芯片 2 对应的 USB-A1。 */
#define POWER_ALLOCATOR_PORT_ALL      (POWER_ALLOCATOR_PORT_C1 | \
                                       POWER_ALLOCATOR_PORT_C2 | \
                                       POWER_ALLOCATOR_PORT_A1)

/** 三种整机充电模式；每档都有独立的三口、八种插口组合功率表。 */
typedef enum
{
  POWER_ALLOCATOR_MODE_ECO = 0, /* 节能模式：单 C 口最高 20W。 */
  POWER_ALLOCATOR_MODE_BALANCE, /* 均衡模式：单 C 口最高 45W。 */
  POWER_ALLOCATOR_MODE_FULL,    /* 全速模式：沿用原来的最高 65W 功率表。 */
  POWER_ALLOCATOR_MODE_COUNT    /* 模式总数，仅用于数组长度和参数检查。 */
} PowerAllocator_Mode;

/**
 * 一次功率分配的计算结果。
 * 所有功率单位均为 mW；未插入端口的功率上限固定为 0mW。
 * 本结构只描述电源能力预算，不表示端口当前实际输出功率。
 */
typedef struct
{
  uint32_t c1_limit_mw;   /* 分配给 USB-C1 的最大功率，单位 mW。 */
  uint32_t c2_limit_mw;   /* 分配给 USB-C2 的最大功率，单位 mW。 */
  uint32_t a1_limit_mw;   /* 分配给 USB-A1 的最大功率，单位 mW。 */
  uint32_t total_limit_mw;/* 当前组合下三路功率上限之和，单位 mW。 */
  uint8_t attached_mask;  /* 本次计算实际采用的在位掩码，已过滤无效位。 */
  PowerAllocator_Mode mode;/* 本次计算采用的充电模式。 */
} PowerAllocator_Plan;

/**
 * @brief  根据充电模式和 C1、C2、A1 的物理在位组合计算三路功率上限。
 * @param  mode：节能、均衡或全速模式；无效值按全速模式处理。
 * @param  attached_mask：POWER_ALLOCATOR_PORT_xxx 的按位组合。
 * @param  plan：输出分配结果，不能为 NULL；空指针时函数直接返回。
 * @retval 无，计算结果写入 plan。
 * @note   本函数只查表计算，不访问 I2C、不修改 PDO，也不触发重新协商。
 * @note   attached_mask 应来自 MP 和 RegC1 的物理在位状态，不要使用实时电流大小推断插拔。
 */
void PowerAllocator_Calculate(PowerAllocator_Mode mode, uint8_t attached_mask,
                              PowerAllocator_Plan *plan);

/** 初始化在位状态、已应用状态和默认全速全零计划，不访问 HY5334。 */
void PowerAllocator_Init(void);

/**
 * @brief  保存用户选择的充电模式，不立即访问 HY5334。
 * @param  mode：新的目标模式。
 * @retval 1=参数有效并已保存；0=模式编号无效。
 * @note   充电中切换只在下一次真实 MP 事件应用，避免在 150ms 窗口外写 PDO。
 */
uint8_t PowerAllocator_SelectMode(PowerAllocator_Mode mode);

/** 读取用户已选择模式，可能与当前 active 功率计划不同。 */
PowerAllocator_Mode PowerAllocator_GetSelectedMode(void);

/** 读取当前 active 功率计划使用的模式，不代表已建立 PD 合约已确认更新。 */
PowerAllocator_Mode PowerAllocator_GetActiveMode(void);

/** 返回 1 表示已选择的新模式仍等待下一次真实 MP 事件应用。 */
uint8_t PowerAllocator_IsModePending(void);

/**
 * @brief  在 MP 插拔事件中，使用轻量 Reg73 状态提前更新 PDO 功率能力。
 * @param  chip：状态来源芯片。
 * @param  state：HY5334_ReadPortState() 的输出。
 * @param  read_status：端口状态读取结果；NOT_ATTACHED 会执行拔出重分配。
 * @retval HY5334_STATUS_OK 或对应的读取、参数、PDO 写入错误。
 * @note   该接口应在完整 HY5334_ReadData() 之前调用，以缩短插入后的配置延迟。
 */
HY5334_Status PowerAllocator_UpdatePortState(HY5334_Chip chip,
                                              const HY5334_PortState *state,
                                              HY5334_Status read_status);

/**
 * @brief  在周期采样中，使用完整 HY5334 数据同步端口组合并应用功率计划。
 * @param  chip：状态来源芯片。
 * @param  data：HY5334_ReadData() 的输出快照。
 * @param  read_status：完整采样结果。
 * @retval HY5334_STATUS_OK 或对应的读取、参数、PDO 写入错误。
 */
HY5334_Status PowerAllocator_UpdateChip(HY5334_Chip chip,
                                        const HY5334_Data *data,
                                        HY5334_Status read_status);

/** 读取当前期望的功率计划副本，不访问 I2C，也不代表硬件已确认生效。 */
void PowerAllocator_GetPlan(PowerAllocator_Plan *plan);

/**
 * @brief  查询某颗芯片指定 PDO 位置的"充电器广播能力上限（CAP）"，用于对照手机请求（REQ）。
 * @param  chip：目标 HY5334。
 * @param  pdo_position：RegCB 的请求 PDO 位置（1 基：1=5V … 5=20V，6/7 为 PPS）。
 * @param  voltage_mv：输出广播电压上限，mV；PPS 时输出该 APDO 电压上限；可为 NULL。
 * @param  current_ma：输出广播电流上限，mA；可为 NULL。
 * @retval 1=该档缓存有效；0=位置无效/未写入/PPS 未启用。
 * @note   返回值是我们写入的广播上限，不是手机请求；协议约束 REQ ≤ CAP。
 * @note   位置 6/7 的电压是 APDO 上限，其下限固定 3.3V（Reg55 全局配置）。
 */
uint8_t PowerAllocator_GetAdvertisedCap(HY5334_Chip chip, uint8_t pdo_position,
                                        uint32_t *voltage_mv, uint32_t *current_ma);

#ifdef __cplusplus
}
#endif

#endif /* __POWER_ALLOCATOR_H */
