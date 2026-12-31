#include "touch_key.h"
#include "py32f0xx_hal.h"
#include "debug_log.h" /* 统一日志总开关，仅在实际手势完成时输出。 */

/*
 * 文件职责：把一个数字触摸按键的原始电平转换成短按、双击和长按事件。
 * 采样由 SysTick 1ms 定时中断分频出 10ms 节拍驱动，中断内只采样并入队；
 * 主循环只负责打印缓存日志和消费手势队列，不在按键驱动内绘图或操作充电芯片。
 */

/*
 * TTP233H-HA6 Q(1脚) -> BUTTON -> PA1；TOG(6脚)=0、AHLB(4脚)=0（均接 SGND），
 * 规格书真值表 00 = 直接输出、CMOS 高电平有效：空闲 Q=0，触摸 Q=1，松开回 0。
 *
 * 但不同批次/接线若 AHLB 实际接高或 Q 输出反相，PA1 空闲会是高电平，此时必须
 * 使用低有效配置，否则上电即被判为“一直按住”，既没有 down/up/gesture 日志，
 * 25 秒后还会触发 [TOUCH] abnormal long active 异常兜底。
 * 因此把极性集中成一个开关，默认 0 与 git 基线完全一致（高有效 + 内部下拉）；
 * 若串口启动打印显示 PA1 idle=HIGH，只需把 BSP_TOUCH_KEY_ACTIVE_LOW 改为 1U
 * （低有效 + 内部上拉），不需要改动任何手势状态机代码。
 */
#ifndef BSP_TOUCH_KEY_ACTIVE_LOW
#define BSP_TOUCH_KEY_ACTIVE_LOW          0U
#endif

#if BSP_TOUCH_KEY_ACTIVE_LOW
#define BSP_TOUCH_KEY_ACTIVE_LEVEL        GPIO_PIN_RESET
#define BSP_TOUCH_KEY_GPIO_PULL           GPIO_PULLUP
#define BSP_TOUCH_KEY_ACTIVE_STR          "LOW"
#else
#define BSP_TOUCH_KEY_ACTIVE_LEVEL        GPIO_PIN_SET
#define BSP_TOUCH_KEY_GPIO_PULL           GPIO_PULLDOWN
#define BSP_TOUCH_KEY_ACTIVE_STR          "HIGH"
#endif

#if BSP_TOUCH_KEY_ENABLED
#define BSP_TOUCH_KEY_GPIO_PORT           GPIOA
#define BSP_TOUCH_KEY_GPIO_CLK_ENABLE()   __HAL_RCC_GPIOA_CLK_ENABLE()
#define BSP_TOUCH_KEY_GPIO_PIN            GPIO_PIN_1
#endif

static uint8_t s_touch_initialized;  /* 初始化完成后才允许扫描。 */
static uint8_t s_raw_previous;       /* 上一次采样到的原始按下状态。 */
static uint8_t s_stable_pressed;     /* 经过消抖确认的稳定按下状态。 */
static uint8_t s_long_sent;          /* 当前按下过程是否已经上报长按。 */
static uint8_t s_click_pending;      /* 已有一次短释放，正在等待可能的第二次点击。 */
static uint8_t s_second_tap;         /* 当前稳定按下是否为双击窗口内锁定的第二击。 */
static uint8_t s_abnormal_lock;      /* 异常长有效后锁定，直到硬件回到无效电平才解锁。 */
static uint32_t s_raw_change_tick;   /* 原始电平最近一次变化的时间。 */
static uint32_t s_press_tick;        /* 消抖确认按下的时间。 */
static uint32_t s_release_tick;      /* 第一次短释放的时间，用于双击计时。 */

/* SysTick 中断扫描 + 主循环消费的事件/日志队列。
 * 空闲动画页每 180ms 换一帧，192x160 逐行阻塞 SPI 发送会把主循环拖慢，
 * 若按键扫描继续“数主循环次数”，短按会被整段漏采；所以扫描放进 SysTick 中断，
 * 中断里只做 GPIO 采样与入队，printf 与 UI 分发一律留给主循环。 */
#define BSP_TOUCH_EVT_QUEUE_SIZE     4U
#define BSP_TOUCH_LOG_QUEUE_SIZE     8U

typedef enum
{
  BSP_TOUCH_LOG_NONE = 0,
  BSP_TOUCH_LOG_DOWN,
  BSP_TOUCH_LOG_UP,
  BSP_TOUCH_LOG_TAP2_LOCK,
  BSP_TOUCH_LOG_TAP2_MISS,
  BSP_TOUCH_LOG_GESTURE,
  BSP_TOUCH_LOG_ABNORMAL
} BSP_TouchKeyLogType;

typedef struct
{
  BSP_TouchKeyLogType type;
  uint32_t value;                    /* hold/gap 毫秒数或手势编号。 */
} BSP_TouchKeyLogItem;

static volatile BSP_TouchKeyEvent  s_evt_queue[BSP_TOUCH_EVT_QUEUE_SIZE];
static volatile uint8_t            s_evt_head;
static volatile uint8_t            s_evt_tail;
static volatile uint8_t            s_evt_count;

static volatile BSP_TouchKeyLogItem s_log_queue[BSP_TOUCH_LOG_QUEUE_SIZE];
static volatile uint8_t            s_log_head;
static volatile uint8_t            s_log_tail;
static volatile uint8_t            s_log_count;

/** 进入临界区并返回原 PRIMASK，用于保护单生产者/单消费者队列索引。 */
static uint32_t BSP_TouchKey_EnterCritical(void)
{
  uint32_t primask = __get_PRIMASK();
  __set_PRIMASK(1U);
  return primask;
}

/** 退出临界区，恢复调用前的中断屏蔽状态。 */
static void BSP_TouchKey_ExitCritical(uint32_t primask)
{
  __set_PRIMASK(primask);
}

/** 把手势事件入队；队列满时丢弃，绝不阻塞 SysTick。 */
static void BSP_TouchKey_EventPush(BSP_TouchKeyEvent event)
{
  uint32_t primask;
  uint8_t tail;

  if (event == BSP_TOUCH_KEY_EVENT_NONE)
  {
    return;
  }
  primask = BSP_TouchKey_EnterCritical();
  tail = s_evt_tail;
  if (s_evt_count < BSP_TOUCH_EVT_QUEUE_SIZE)
  {
    s_evt_queue[tail] = event;
    s_evt_tail = (uint8_t)((tail + 1U) & (BSP_TOUCH_EVT_QUEUE_SIZE - 1U));
    s_evt_count++;
  }
  BSP_TouchKey_ExitCritical(primask);
}

/** 把一条按键调试日志入队；队列满时丢弃，绝不在中断里调用 printf。 */
static void BSP_TouchKey_LogPush(BSP_TouchKeyLogType type, uint32_t value)
{
  uint32_t primask;
  uint8_t tail;

  primask = BSP_TouchKey_EnterCritical();
  tail = s_log_tail;
  if (s_log_count < BSP_TOUCH_LOG_QUEUE_SIZE)
  {
    s_log_queue[tail].type = type;
    s_log_queue[tail].value = value;
    s_log_tail = (uint8_t)((tail + 1U) & (BSP_TOUCH_LOG_QUEUE_SIZE - 1U));
    s_log_count++;
  }
  BSP_TouchKey_ExitCritical(primask);
}

#if BSP_TOUCH_KEY_ENABLED
/**
 * @brief  读取触摸按键的瞬时 GPIO 电平，并统一转换成逻辑按下状态。
 * @param  无，GPIO 端口、引脚和有效电平均使用文件顶部的集中配置。
 * @retval 1=当前电平等于 BSP_TOUCH_KEY_ACTIVE_LEVEL，表示按键被按下；
 *         0=当前为无效电平，表示按键未按下。
 * @note   本函数只读取瞬时原始值，不做消抖，也不产生任何手势事件。
 *         无论硬件是低电平有效还是高电平有效，上层状态机统一使用 1/0 判断。
 */
static uint8_t BSP_TouchKey_ReadRaw(void)
{
  /* 调用 HAL 读取配置引脚的当前电平，结果只会是 GPIO_PIN_SET 或 GPIO_PIN_RESET。 */
  GPIO_PinState level = HAL_GPIO_ReadPin(BSP_TOUCH_KEY_GPIO_PORT,
                                         BSP_TOUCH_KEY_GPIO_PIN);

  /* 当前电平等于配置的有效电平时返回逻辑 1，否则返回逻辑 0，屏蔽硬件高低电平差异。 */
  return (level == BSP_TOUCH_KEY_ACTIVE_LEVEL) ? 1U : 0U;
}
#endif

/**
 * @brief  清零按键手势状态机，并在硬件配置启用时初始化触摸输入 GPIO。
 * @param  无。
 * @retval 无。
 * @note   必须在 BSP_TouchKey_Process() 之前调用一次，通常放在 System_Init() 中。
 * @note   BSP_TOUCH_KEY_ENABLED=0 时只初始化软件变量，不开启 GPIO 时钟、不占用引脚，
 *         因此触摸硬件尚未确定时也不会影响其他外设。
 * @note   上电时若按键已经按住，只同步当前状态并禁止本次长按上报；必须先释放，
 *         再开始下一次完整手势，避免启动过程被误识别为单击或长按。
 */
void BSP_TouchKey_Init(void)
{
  uint8_t idle_high = 0U;         /* 记录上电瞬间 PA1 真实电平，用于串口确认按键极性。 */

  s_touch_initialized = 0U;       /* 初始化期间先禁止扫描，避免未完成的状态被Process使用。 */
  s_raw_previous = 0U;            /* 默认上一次原始输入为未按下。 */
  s_stable_pressed = 0U;          /* 默认消抖后的稳定状态为未按下。 */
  s_long_sent = 0U;               /* 清除长按已发送标志，允许以后识别新的长按。 */
  s_click_pending = 0U;           /* 清除单击等待标志，避免启动后凭空产生短按事件。 */
  s_second_tap = 0U;              /* 清除双击第二击锁定标志。 */
  s_abnormal_lock = 0U;           /* 清除异常长有效锁定，上电后允许正常识别。 */
  {
    uint32_t primask = BSP_TouchKey_EnterCritical();
    s_evt_head = 0U; s_evt_tail = 0U; s_evt_count = 0U;
    s_log_head = 0U; s_log_tail = 0U; s_log_count = 0U;
    BSP_TouchKey_ExitCritical(primask);
  }
  s_raw_change_tick = HAL_GetTick(); /* 以当前系统毫秒值作为原始电平计时起点。 */
  s_press_tick = s_raw_change_tick;  /* 按下时间戳先赋有效初值，防止使用未初始化数据。 */
  s_release_tick = s_raw_change_tick;/* 释放时间戳同样先赋有效初值。 */

#if BSP_TOUCH_KEY_ENABLED
  {
    GPIO_InitTypeDef gpio_init = {0}; /* HAL GPIO 配置结构先整体清零，未使用字段保持默认值。 */

    BSP_TOUCH_KEY_GPIO_CLK_ENABLE();  /* 打开触摸引脚所属 GPIO 端口的时钟，之后才能读写引脚。 */
    gpio_init.Pin = BSP_TOUCH_KEY_GPIO_PIN;       /* 选择集中配置的触摸输入引脚。 */
    gpio_init.Mode = GPIO_MODE_INPUT;             /* 配置为普通数字输入，不启用外部中断。 */
    gpio_init.Pull = BSP_TOUCH_KEY_GPIO_PULL;     /* 按硬件有效电平配置上拉、下拉或无上下拉。 */
    gpio_init.Speed = GPIO_SPEED_FREQ_LOW;        /* 输入按键不需要高速翻转速率，使用低速配置。 */
    gpio_init.Alternate = 0U;                     /* 普通 GPIO 输入不使用复用功能编号。 */
    HAL_GPIO_Init(BSP_TOUCH_KEY_GPIO_PORT, &gpio_init); /* 将上述配置写入 GPIO 硬件寄存器。 */

    /* 上电已经按住时不伪造一次点击或长按，等待先释放再开始识别。 */
    idle_high = (HAL_GPIO_ReadPin(BSP_TOUCH_KEY_GPIO_PORT,
                                  BSP_TOUCH_KEY_GPIO_PIN) == GPIO_PIN_SET) ? 1U : 0U;
    s_raw_previous = BSP_TouchKey_ReadRaw(); /* 读取一次真实电平，作为后续消抖比较的原始初值。 */
    s_stable_pressed = s_raw_previous;       /* 稳定状态与当前输入同步，避免启动时制造虚假边沿。 */
    s_long_sent = s_stable_pressed;          /* 若上电已按住则置1，屏蔽这次持续按住的长按事件。 */
  }
#endif /* BSP_TOUCH_KEY_ENABLED：禁用时不编译上述 GPIO 访问代码。 */

  s_touch_initialized = 1U; /* 软件及可选硬件均准备完成，允许 SysTick 中断开始 10ms 定时扫描。 */
  /* 初始化只打印一次：idle 显示 PA1 上电真实电平，active 显示当前软件有效极性。
   * 若 idle=HIGH 而 active=HIGH，说明极性反了，应把 BSP_TOUCH_KEY_ACTIVE_LOW 改为 1U。 */
  APP_LOG_INFO("[TOUCH] init ok, PA1 idle=%s active=%s enabled=%u\r\n",
               (idle_high != 0U) ? "HIGH" : "LOW",
               BSP_TOUCH_KEY_ACTIVE_STR,
               (unsigned int)BSP_TOUCH_KEY_ENABLED);
}

/**
 * @brief  处理一次消抖后确认的稳定边沿：按下只记录计时起点，释放则分类单击/双击。
 * @param  pressed 确认后的稳定状态：1=按下，0=释放。
 * @param  now     本次扫描的统一毫秒时间戳。
 * @retval BSP_TOUCH_KEY_EVENT_DOUBLE 表示本次释放构成双击；其余情况返回 NONE。
 * @note   长按已上报后的释放不做点击分类，避免长按结束又触发翻页。
 * @note   只被 BSP_TouchKey_Process() 在消抖通过时调用，不读取 GPIO，不入队事件。
 */
static BSP_TouchKeyEvent BSP_TouchKey_OnStableEdge(uint8_t pressed, uint32_t now)
{
  if (pressed != 0U)                 /* 稳定按下：开始新一轮计时。 */
  {
    /* 第一击释放后，在双击窗口内再次按下即锁定为双击第二击。
       判据放在“按下起点”而非“释放时刻”，这样第二下按得稍久也不会
       因为释放间隔超标而被拆成两次单击；若持续按住升级为长按，长按分支会清掉本标志。 */
    if ((s_click_pending != 0U) &&
        ((now - s_release_tick) <= BSP_TOUCH_KEY_DOUBLE_CLICK_MS))
    {
      s_second_tap = 1U;             /* 锁定为双击第二击，等待本次正常释放。 */
      BSP_TouchKey_LogPush(BSP_TOUCH_LOG_TAP2_LOCK, now - s_release_tick);
    }
    else
    {
      s_second_tap = 0U;             /* 窗口外的按下是独立的新一次点击。 */
      if (s_click_pending != 0U)
      {
        BSP_TouchKey_LogPush(BSP_TOUCH_LOG_TAP2_MISS, now - s_release_tick);
      }
    }
    s_press_tick = now;              /* 记录按下起点，供长按判断使用。 */
    s_long_sent = 0U;                /* 新一轮按下允许再次上报一次长按。 */
    return BSP_TOUCH_KEY_EVENT_NONE; /* 按下本身不产生对外事件。 */
  }

  if (s_long_sent != 0U)             /* 长按后的释放不再参与单击/双击识别。 */
  {
    s_second_tap = 0U;
    return BSP_TOUCH_KEY_EVENT_NONE;
  }

  if (s_second_tap != 0U)            /* 已锁定的第二击正常释放，双击成立。 */
  {
    s_click_pending = 0U;            /* 清除第一次点击的等待状态。 */
    s_second_tap = 0U;               /* 清除第二击锁定标志。 */
    return BSP_TOUCH_KEY_EVENT_DOUBLE;
  }

  s_click_pending = 1U;              /* 本次释放登记为第一次点击，等待可能的第二击。 */
  s_release_tick = now;              /* 记录释放时刻，作为双击窗口和单击超时起点。 */
  return BSP_TOUCH_KEY_EVENT_NONE;   /* 仅登记候选，单击要等窗口超时后才上报。 */
}

/**
 * @brief  周期采样原始按键电平，依次完成消抖、释放分类、长按和单击超时判断。
 * @param  无；函数内部使用 HAL_GetTick() 获取从系统启动开始的毫秒时间戳。
 * @retval BSP_TOUCH_KEY_EVENT_NONE：本次扫描没有完成的新手势；
 *         BSP_TOUCH_KEY_EVENT_SHORT：单击释放后 350ms 内没有第二次按下；
 *         BSP_TOUCH_KEY_EVENT_DOUBLE：双击窗口内开始第二击并正常释放；
 *         BSP_TOUCH_KEY_EVENT_LONG：同一次持续按下达到长按阈值，只上报一次。
 * @note   仅由 BSP_TouchKey_SysTick() 在 SysTick 中断中每 10ms 调用一次。
 *         函数只查询时间和 GPIO，并把手势与日志入队，不延时、不打印、不阻塞。
 * @note   处理顺序：原始电平变化重新计时 -> 连续稳定 15ms 后确认按下/释放
 *         -> 普通释放进入单击等待或完成双击 -> 独立检查长按 -> 单击等待超时。
 * @note   每次调用最多返回一个事件；长按后的释放被明确排除，避免释放时又触发翻页。
 * @note   所有时间差均采用无符号减法，因此 HAL_GetTick() 计数回绕后仍能正确计算。
 */
static BSP_TouchKeyEvent BSP_TouchKey_Process(void)
{
  /* 每次扫描默认没有事件，只有满足某个完整手势条件时才改为对应事件。 */
  BSP_TouchKeyEvent event = BSP_TOUCH_KEY_EVENT_NONE;
  uint32_t now;       /* 保存本次扫描的统一时间戳，保证各判断使用同一时刻。 */
  uint8_t raw_pressed;/* 保存本次读取的逻辑电平：1=按下，0=释放。 */

  if (s_touch_initialized == 0U) /* 尚未初始化时不读取状态机，也不返回任何手势。 */
  {
    return BSP_TOUCH_KEY_EVENT_NONE; /* 直接返回无事件，等待 System_Init() 完成初始化。 */
  }

#if BSP_TOUCH_KEY_ENABLED
  raw_pressed = BSP_TouchKey_ReadRaw(); /* 硬件启用时读取真实 GPIO，并转换为逻辑按下状态。 */
#else
  raw_pressed = 0U; /* 引脚未配置时保持无输入，应用事件接口仍可供后续调试复用。 */
#endif /* BSP_TOUCH_KEY_ENABLED */
  now = HAL_GetTick(); /* 读取当前系统毫秒计数，本次扫描后续时间差均以此为准。 */

  /* 异常长有效锁定期间不再识别任何手势，直到 PA1 真正回到无效电平。
   * 避免硬件一直有效时每 25 秒复位一次后又立刻 down -> 长按，导致页面反复乱跳。 */
  if (s_abnormal_lock != 0U)
  {
    if (raw_pressed == 0U) /* 硬件已释放，清零全部状态并解除锁定。 */
    {
      s_abnormal_lock = 0U;
      s_raw_previous = 0U;
      s_stable_pressed = 0U;
      s_raw_change_tick = now;
      s_press_tick = now;
      s_long_sent = 0U;
      s_click_pending = 0U;
      s_second_tap = 0U;
    }
    else
    {
      s_raw_previous = raw_pressed; /* 保持原始值同步，解锁瞬间不会制造假边沿。 */
      s_raw_change_tick = now;
      return BSP_TOUCH_KEY_EVENT_NONE;
    }
  }

  /* 原始电平每次变化都重新计时，连续稳定 15ms 才更新消抖状态。 */
  if (raw_pressed != s_raw_previous) /* 检测本次原始输入是否与上一次采样不同。 */
  {
    s_raw_previous = raw_pressed; /* 保存最新原始状态，供下一次扫描检测电平变化。 */
    s_raw_change_tick = now;      /* 记录变化时刻，消抖时间从这次变化重新计算。 */
  }

  /* 原始状态与稳定状态不同且已持续 15ms，才认可一次真实按下或释放。 */
  if ((raw_pressed != s_stable_pressed) &&
      ((now - s_raw_change_tick) >= BSP_TOUCH_KEY_DEBOUNCE_MS))
  {
    s_stable_pressed = raw_pressed; /* 消抖通过，把原始输入更新为新的稳定按键状态。 */
    /* 按下/释放边沿各入队一条日志，由主循环打印，便于核对开始与持续时间。 */
    if (s_stable_pressed != 0U)
    {
      BSP_TouchKey_LogPush(BSP_TOUCH_LOG_DOWN, 0U); /* 记录稳定按下开始时刻。 */
    }
    else
    {
      BSP_TouchKey_LogPush(BSP_TOUCH_LOG_UP, now - s_press_tick); /* 记录本次按住总时长。 */
    }
    /* 按下记录长按起点；释放按双击窗口分类，只有构成双击时返回事件。 */
    event = BSP_TouchKey_OnStableEdge(s_stable_pressed, now);
  }

  /* 长按只发一次，并取消可能残留的单击等待，防止释放后再次翻页。 */
  if ((s_stable_pressed != 0U) && (s_long_sent == 0U) &&
      ((now - s_press_tick) >= BSP_TOUCH_KEY_LONG_PRESS_MS))
  {
    s_long_sent = 1U;               /* 标记本轮长按已经发送，持续按住不会重复触发。 */
    s_click_pending = 0U;           /* 取消旧的单击等待，避免长按结束后又产生短按。 */
    s_second_tap = 0U;              /* 第二击若升级为长按，不再按双击处理。 */
    event = BSP_TOUCH_KEY_EVENT_LONG;/* 达到长按阈值立刻上报，无需等待用户释放按键。 */
  }

  /* 异常长有效电平兜底：TTP233H-HA6 直接模式最长输出约 16s(±35%，上限约21.6s)，
     正常触摸不可能让 PA1 高超过 25s；超过则说明有物体持续覆盖或芯片异常，
     打印告警并复位状态机，避免后续事件一直沿用错误的按下起点。 */
  if ((s_stable_pressed != 0U) &&
      ((now - s_press_tick) >= BSP_TOUCH_KEY_ABNORMAL_HOLD_MS))
  {
    BSP_TouchKey_LogPush(BSP_TOUCH_LOG_ABNORMAL, 0U);
    s_stable_pressed = 0U;          /* 强制回到未按下状态，等待硬件恢复正常电平。 */
    s_raw_previous = raw_pressed;   /* 同步当前真实原始电平，避免复位后立即产生假边沿。 */
    s_raw_change_tick = now;        /* 消抖计时从本次复位重新起算。 */
    s_long_sent = 0U;               /* 清除长按已发送标志。 */
    s_click_pending = 0U;           /* 清除单击等待，防止复位后补发 SHORT。 */
    s_second_tap = 0U;              /* 清除双击第二击锁定标志。 */
    s_abnormal_lock = 1U;           /* 锁定状态机，等待硬件有效电平真正消失后才恢复。 */
    BSP_TouchKey_EventPush(event);  /* 本轮若已产生长按也照常入队，不继续判断单击超时。 */
    return event;
  }

  /* 双击窗口内没有第二次按下，才把第一次操作正式上报为短按。 */
  if ((event == BSP_TOUCH_KEY_EVENT_NONE) && (s_click_pending != 0U) &&
      (s_stable_pressed == 0U) &&
      ((now - s_release_tick) > BSP_TOUCH_KEY_DOUBLE_CLICK_MS))
  {
    s_click_pending = 0U;                /* 单击已经确定，清除等待状态，避免重复上报。 */
    event = BSP_TOUCH_KEY_EVENT_SHORT;   /* 双击等待超时后向应用层返回一次短按事件。 */
  }

  /* 只有完整短按、双击或长按手势才入队日志/事件，10ms 空扫描保持静默。 */
  if (event != BSP_TOUCH_KEY_EVENT_NONE)
  {
    BSP_TouchKey_LogPush(BSP_TOUCH_LOG_GESTURE, (uint32_t)event);
    BSP_TouchKey_EventPush(event);
  }
  return event; /* 返回本次扫描结果；非中断模式调用者也可直接使用该返回值。 */
}

/**
 * @brief  SysTick 每 1ms 调用一次，内部按 10ms 节拍扫描按键。
 * @param  无。
 * @retval 无。
 * @note   扫描与 LCD 阻塞 SPI 发送彻底解耦，空闲动画页也不会漏掉短按。
 */
void BSP_TouchKey_SysTick(void)
{
  static uint8_t s_systick_div = 0U; /* 1ms 节拍分频，累计 10 次即 10ms 扫描一次。 */

  s_systick_div++;
  if (s_systick_div >= 10U)
  {
    s_systick_div = 0U;
    (void)BSP_TouchKey_Process();
  }
}

/**
 * @brief  从手势队列取出一个已完成的事件，供主循环分发给应用状态机。
 * @param  无。
 * @retval BSP_TOUCH_KEY_EVENT_NONE 表示队列为空；否则返回一个完整手势。
 */
BSP_TouchKeyEvent BSP_TouchKey_PopEvent(void)
{
  uint32_t primask;
  uint8_t head;
  BSP_TouchKeyEvent event = BSP_TOUCH_KEY_EVENT_NONE;

  primask = BSP_TouchKey_EnterCritical();
  head = s_evt_head;
  if (s_evt_count != 0U)
  {
    event = s_evt_queue[head];
    s_evt_head = (uint8_t)((head + 1U) & (BSP_TOUCH_EVT_QUEUE_SIZE - 1U));
    s_evt_count--;
  }
  BSP_TouchKey_ExitCritical(primask);
  return event;
}

/**
 * @brief  打印中断扫描期间缓存的按键日志，把 printf 移出 SysTick 中断。
 * @param  无。
 * @retval 无。
 */
void BSP_TouchKey_FlushLogs(void)
{
  BSP_TouchKeyLogItem item;
  uint32_t primask;
  uint8_t head;

  for (;;)
  {
    primask = BSP_TouchKey_EnterCritical();
    head = s_log_head;
    if (s_log_count == 0U)
    {
      BSP_TouchKey_ExitCritical(primask);
      break;
    }
    item = s_log_queue[head];
    s_log_head = (uint8_t)((head + 1U) & (BSP_TOUCH_LOG_QUEUE_SIZE - 1U));
    s_log_count--;
    BSP_TouchKey_ExitCritical(primask);

    switch (item.type)
    {
      case BSP_TOUCH_LOG_DOWN:
        APP_LOG_INFO("[TOUCH] down\r\n");
        break;
      case BSP_TOUCH_LOG_UP:
        APP_LOG_INFO("[TOUCH] up hold=%lums\r\n", (unsigned long)item.value);
        break;
      case BSP_TOUCH_LOG_TAP2_LOCK:
        APP_LOG_INFO("[TOUCH] tap2 lock, gap=%lums\r\n", (unsigned long)item.value);
        break;
      case BSP_TOUCH_LOG_TAP2_MISS:
        APP_LOG_INFO("[TOUCH] tap2 miss, gap=%lums\r\n", (unsigned long)item.value);
        break;
      case BSP_TOUCH_LOG_GESTURE:
        APP_LOG_INFO("[TOUCH] gesture=%u (1=short 2=double 3=long)\r\n",
                     (unsigned int)item.value);
        break;
      case BSP_TOUCH_LOG_ABNORMAL:
        APP_LOG_INFO("[TOUCH] abnormal long active, reset state\r\n");
        break;
      case BSP_TOUCH_LOG_NONE:
      default:
        break;
    }
  }
}

/**
 * @brief  返回当前（或最近一次）稳定按下的起始时间戳。
 * @param  无。
 * @retval 最近一次消抖确认按下时的 HAL_GetTick() 毫秒值。
 * @note   长按事件在按下期间上报，应用层可用该时间戳判断按压是否开始于页面进入之后。
 */
uint32_t BSP_TouchKey_GetPressStartTick(void)
{
  return s_press_tick; /* 返回消抖确认按下时记录的起始时刻。 */
}
