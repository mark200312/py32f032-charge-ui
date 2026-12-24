#ifndef __BSP_ADC_H
#define __BSP_ADC_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "hy5534.h"

/*
 * ADC 驱动及混合口拆分接口的统一执行状态。
 * 调用者应先检查返回值，再使用输出结构体中的数据。
 */
typedef enum
{
  BSP_ADC_STATUS_OK = 0,        /* 执行成功，输出数据有效。 */
  BSP_ADC_STATUS_INVALID_PARAM, /* 输入指针为空、输出指针冲突等参数错误。 */
  BSP_ADC_STATUS_NOT_INITIALIZED,/* 尚未成功执行 BSP_ADC_Init()。 */
  BSP_ADC_STATUS_BUSY,          /* ADC 外设忙，本次转换未能开始或完成。 */
  BSP_ADC_STATUS_TIMEOUT,       /* 等待 ADC 转换完成超时。 */
  BSP_ADC_STATUS_ERROR,         /* GPIO、ADC 初始化、校准或转换发生其他错误。 */
  BSP_ADC_STATUS_INVALID_DATA   /* 输入快照无效或换算结果超出输出字段范围。 */
} BSP_ADC_Status;

/*
 * A 口采样电阻的一次完整换算结果。
 * PA9 采集 CSPX，PA10 采集 CSNX，电流方向按 CSPX-CSNX 为正。
 */
typedef struct
{
  uint16_t cspx_avg;   /* 16 次 CSPX 原始 ADC 码的四舍五入平均值，范围 0～4095。 */
  uint16_t csnx_avg;   /* 16 次 CSNX 原始 ADC 码的四舍五入平均值，范围 0～4095。 */
  uint32_t shunt_uv;   /* RS2 两端正向压差，单位 uV；反向或零压差时为 0。 */
  uint32_t current_ma; /* 按 RS2=15mΩ 计算的 A 口正向电流，单位 mA。 */
} BSP_ADC_Sample;

/*
 * @brief 初始化 PA9/CSPX、PA10/CSNX 双通道 ADC 并完成硬件校准。
 * @return BSP_ADC_STATUS_OK 表示初始化成功；其他值表示外设或校准失败。
 * @note 必须在 HAL_Init() 和系统时钟配置完成后调用；重复调用不会重复配置硬件。
 */
BSP_ADC_Status BSP_ADC_Init(void);

/*
 * @brief 对 CSPX、CSNX 进行 16 次成对采样，计算 RS2 压差和 A 口电流。
 * @param sample 输出采样结果指针，不能为 NULL；函数进入时先将其清零。
 * @return BSP_ADC_STATUS_OK 表示 sample 有效；其他值表示参数、初始化或转换错误。
 * @note 本函数只测量采样电阻压差，不把该压差当作 A 口输出电压，因此不直接计算功率。
 * @note 使用轮询方式执行，不使用 DMA 或中断；不要在 ADC 中断回调中重复调用。
 */
BSP_ADC_Status BSP_ADC_ReadA(BSP_ADC_Sample *sample);

/*
 * @brief 对 PB0/NTC 节点执行 16 轮采样，返回四舍五入后的平均 ADC 原始码。
 * @param avg_code 输出 0～4095 的平均原始码，不能为 NULL。
 * @return BSP_ADC_STATUS_OK 表示结果有效；其他值表示参数、初始化或转换错误。
 * @note PB0 在数据手册中的附加功能为 ADC_IN8，NTC 与 R44=100K 构成下分压。
 * @note 本函数与 BSP_ADC_ReadA() 共用 ADC1，均为主循环串行调用，不可在中断中使用。
 * @note 只返回原始码，温度换算与阈值判断由 ntc.c 完成。
 */
BSP_ADC_Status BSP_ADC_ReadNtcRaw(uint16_t *avg_code);

/*
 * @brief 计算 A 口功率，并从 1C1A 混合 HY5334 总线快照中拆分出 C 口数据。
 * @param bus_data 混合 HY5334 通过 I2C 读取的总线数据，必须有效；包含 C+A 总电流和总功率。
 * @param a_current_ma 主控 ADC 测得的 A 口电流，单位 mA，通常取 BSP_ADC_Sample.current_ma。
 * @param a_voltage_mv A 口输出电压，单位 mV，通常取 bus_data->voltage_mv；它不是 RS2 的压差。
 * @param a_data 输出 A 口电气数据；仅电压、电流、功率和 valid 有效，协议及原始寄存器保持为 0。
 * @param c_data 输出 C 口数据；复制总线快照后，仅将电流、功率替换为减去 A 口后的结果。
 * @return BSP_ADC_STATUS_OK 表示拆分成功；其他值表示参数或输入数据无效。
 * @note C 口电压等于总线电压；电流和功率先比较再相减，A 口较大时对应结果钳位为 0。
 * @note C 口保留的协议、PD 请求和原始寄存器仍属于混合总线，并非 C 口独立测量结果。
 * @note 允许 bus_data 与 a_data 或 c_data 指向同一结构体，但 a_data 与 c_data 不能相同。
 * @note 本函数不根据电流推断 A 口插拔状态，也不处理 MP 或端口协议检测。
 */
BSP_ADC_Status BSP_ADC_SplitMixedPort(const HY5334_Data *bus_data,
                                      uint32_t a_current_ma,
                                      uint32_t a_voltage_mv,
                                      HY5334_Data *a_data,
                                      HY5334_Data *c_data);

#ifdef __cplusplus
}
#endif

#endif
