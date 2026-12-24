#ifndef __APP_UI_H
#define __APP_UI_H

#ifdef __cplusplus
extern "C" {
#endif

#include "hy5534.h"

/** 单触摸按键手势对应的 UI 事件，由主循环分发，不在中断中调用。 */
typedef enum
{
  APP_UI_EVENT_NEXT = 0,  /* 单击：进入子页面、切换选项或切换详情端口。 */
  APP_UI_EVENT_BACK,      /* 预留返回事件，当前单键手势不使用。 */
  APP_UI_EVENT_SELECT,    /* 双击：在模式页确认并保存当前临时模式。 */
  APP_UI_EVENT_SETTINGS   /* 长按满2秒：从齿轮提示页进入模式选择页。 */
} AppUI_Event;

/** 初始化 LCD、内置资源、页面状态机并完成首次全屏绘制。 */
void AppUI_Init(void);

/** 主循环非阻塞调度 Logo 展开、吉祥物、真实数据刷新和插拔页面切换。 */
void AppUI_Process(void);

/**
 * @brief 更新一颗 HY5334 对应的独立 C 口快照。
 * @param chip 芯片编号，分别对应 UI 的 C1/C2。
 * @param data 独立 C 口数据，仅 OK、valid、attached 且 port_attach 非 NONE 时采用。
 * @param status 采样或混合口拆分状态，用于区分 IDLE 和 ERR。
 */
void AppUI_UpdatePort(HY5334_Chip chip, const HY5334_Data *data,
                      HY5334_Status status);

/**
 * @brief 更新主控 ADC 对应的 A1 物理端口快照。
 * @param data 混合口拆分后的 A 口电压、电流和功率，可为 NULL。
 * @param status NOT_ATTACHED 显示空闲，OK 显示有效数据，其他状态显示错误。
 */
void AppUI_UpdateAPort(const HY5334_Data *data, HY5334_Status status);

/** 单键手势由主循环传入并执行页面切换或模式选择，不要在中断中直接绘图。 */
void AppUI_HandleEvent(AppUI_Event event);

#ifdef __cplusplus
}
#endif

#endif /* __APP_UI_H */
