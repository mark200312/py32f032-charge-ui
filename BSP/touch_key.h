#ifndef __BSP_TOUCH_KEY_H
#define __BSP_TOUCH_KEY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * 触摸按键硬件配置：TTP233H-HA6 的 Q(1脚) 通过 BUTTON 网络连接 PA1。
 * 原理图选项脚：6 脚 TOG=0（SGND，直接输出）、4 脚 AHLB=0（SGND，高电平有效），
 * 即真值表 00 -> 直接模式、CMOS 高电平有效：空闲 Q=0，触摸 Q=1，松开回 0。
 * PA1 配置为高电平有效 + 内部下拉，与 Q 空闲低电平匹配。
 * 富满 TC233A 原理图同为 4 脚 LHO、6 脚 OHO 接 SGND（5 脚 VDD 经跨线弧接 VIN_3V），
 * 与本板 TTP233H-HA6 接线拓扑一致，同为同步/直接输出、高电平有效，同一份驱动通用；
 * 仅 OUT 为开漏（内置上拉），换用时建议实测 PA1 高电平是否达到 VIH。
 */
#ifndef BSP_TOUCH_KEY_ENABLED
#define BSP_TOUCH_KEY_ENABLED             1U
#endif
#define BSP_TOUCH_KEY_DEBOUNCE_MS         15U  /* raw 电平连续稳定该时间后才认可边沿；TTP233H 输出已内部滤波，30ms 会吞掉快速连点的短脉冲。 */
#define BSP_TOUCH_KEY_DOUBLE_CLICK_MS     350U /* 第一次释放到第二次按下的间隔落在此窗口内判定为双击；兼顾单击跟手与正常双击。 */
#define BSP_TOUCH_KEY_LONG_PRESS_MS       2000U /* 持续按下满2秒才上报长按；用于提示页进入设置。 */
#define BSP_TOUCH_KEY_ABNORMAL_HOLD_MS    25000U /* 有效电平(Q高)超过 TTP233H-HA6 最长输出 16s(±35%，上限约21.6s)，判定硬件异常并复位状态机。 */

/** 单触摸按键手势；每次主循环扫描最多返回一个事件。 */
typedef enum
{
  BSP_TOUCH_KEY_EVENT_NONE = 0, /* 没有完成的新手势。 */
  BSP_TOUCH_KEY_EVENT_SHORT,    /* 单击释放，并已过双击等待窗口。 */
  BSP_TOUCH_KEY_EVENT_DOUBLE,   /* 双击窗口内开始第二击并正常释放，未升级为长按。 */
  BSP_TOUCH_KEY_EVENT_LONG      /* 单次持续按下达到长按阈值，只在按下期间上报一次。 */
} BSP_TouchKeyEvent;

/**
 * @brief  初始化触摸按键状态机，并按 BSP_TOUCH_KEY_ENABLED 决定是否配置 GPIO。
 * @param  无。
 * @retval 无。
 * @note   默认禁用时只清零软件状态；启用后的端口和引脚在 touch_key.c 顶部集中修改。
 */
void BSP_TouchKey_Init(void);

/**
 * @brief  在主循环中以约 10ms 周期扫描触摸按键。
 * @param  无。
 * @retval 本次扫描完成的短按、双击或长按事件，无事件时返回 NONE。
 * @note   本函数不绘图、不访问 I2C，调用者负责把事件分发给应用状态机。
 */
BSP_TouchKeyEvent BSP_TouchKey_Process(void);

/**
 * @brief  读取当前（或最近一次）稳定按下的起始时间戳。
 * @param  无。
 * @retval 最近一次消抖确认按下时的 HAL_GetTick() 毫秒值。
 * @note   供应用层判断长按是否真正开始于当前页面显示之后，
 *         避免页面切换瞬间仍为低电平的残留/误触发被误当成新页面上的长按。
 */
uint32_t BSP_TouchKey_GetPressStartTick(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_TOUCH_KEY_H */
