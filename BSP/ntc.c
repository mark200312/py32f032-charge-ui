#include "ntc.h"       /* 本模块的温度状态、阈值宏和对外接口。 */
#include "adc.h"       /* 提供 BSP_ADC_ReadNtcRaw() 原始码采样。 */
#include "debug_log.h" /* 提供 APP_LOG_INFO / APP_LOG_ERROR 日志宏。 */

/*
 * 文件职责：把 PB0/NTC 的 ADC 原始码换算成温度，做滤波和两级阈值判断。
 *
 * 换算依据（BMF52B104F3950 + 100K 上拉，VIN 与 ADC 基准同源）：
 *   R_ntc = R25 * exp(B * (1/T - 1/T0))
 *   code  = 4095 * R_ntc / (R_ntc + R_pullup)
 * 下面这张表就是用上式在 -20°C～130°C、每 5°C 一点离线算出的 ADC 码，
 * 运行时只做“查区间 + 线性插值”，避免在 M0+ 上引入 logf 浮点库。
 * 若更换 NTC、上拉电阻或分压电源，必须重新生成该表。
 */
static const uint16_t s_ntc_code_table[] =
{
  3740U, /* -20°C */
  3629U, /* -15°C */
  3495U, /* -10°C */
  3337U, /*  -5°C */
  3156U, /*   0°C */
  2955U, /*   5°C */
  2738U, /*  10°C */
  2510U, /*  15°C */
  2278U, /*  20°C */
  2048U, /*  25°C，R=R25=100K，分压正好一半 */
  1825U, /*  30°C */
  1614U, /*  35°C */
  1419U, /*  40°C */
  1241U, /*  45°C */
  1081U, /*  50°C */
  940U,  /*  55°C */
  815U,  /*  60°C */
  707U,  /*  65°C */
  613U,  /*  70°C */
  532U,  /*  75°C */
  462U,  /*  80°C */
  401U,  /*  85°C */
  350U,  /*  90°C */
  305U,  /*  95°C */
  267U,  /* 100°C */
  234U,  /* 105°C */
  206U,  /* 110°C */
  181U,  /* 115°C */
  160U,  /* 120°C */
  142U,  /* 125°C */
  126U   /* 130°C */
};

#define NTC_TABLE_COUNT        (sizeof(s_ntc_code_table) / sizeof(s_ntc_code_table[0])) /* 表项个数 31。 */
#define NTC_TABLE_LAST_INDEX   (NTC_TABLE_COUNT - 1U)                                     /* 最后一项目下标 30。 */
#define NTC_TABLE_BASE_DECI_C  (-200)   /* 表首温度 -20.0°C，单位 0.1°C。 */
#define NTC_TABLE_STEP_DECI_C  50       /* 相邻表项间隔 5.0°C，单位 0.1°C。 */

/* 最近一次有效温度和等级；valid=0 表示本次采样失败或传感器异常。 */
static NTC_State s_state;

/* 4 点滑动平均的环形缓存、写入位置、已填充数量和当前总和。 */
static uint16_t s_hist_code[NTC_FILTER_DEPTH];
static uint8_t  s_hist_pos;
static uint8_t  s_hist_count;
static uint32_t s_hist_sum;

/* 常态日志分频计数：每 NTC_LOG_PERIOD_UPDATES 次更新打印一行温度。 */
static uint8_t s_log_divider;

/* 传感器故障标志：1=已经打印过故障日志，避免每次更新都刷屏；恢复后自动清零。 */
static uint8_t s_fault_logged;

/*
 * @brief 把 ADC 原始码按码表线性插值成温度。
 * @param code 0～4095 的 12 位原始码。
 * @return 温度，单位 0.1°C；超出表格范围时钳位到 -20.0°C 或 130.0°C。
 * @note 码表随温度升高单调下降；先判断两端，再查找所在区间做线性插值。
 */
static int16_t NTC_CodeToDeciC(uint16_t code)
{
  uint8_t index;    /* 插值区间左端（高温侧码值较大）的表下标。 */
  int32_t code_span;/* 区间两端的码值差，作为插值分母。 */
  int32_t code_frac;/* 当前码值距离左端码值的差值，作为插值分子。 */

  if (code >= s_ntc_code_table[0])          /* 比 -20°C 点还大，说明温度更低。 */
  {
    return NTC_TABLE_BASE_DECI_C;           /* 统一钳位到表首温度。 */
  }
  if (code <= s_ntc_code_table[NTC_TABLE_LAST_INDEX]) /* 比 130°C 点还小，温度更高。 */
  {
    return (int16_t)(NTC_TABLE_BASE_DECI_C +
                     (int16_t)(NTC_TABLE_LAST_INDEX * NTC_TABLE_STEP_DECI_C)); /* 钳位到表尾温度。 */
  }

  /* 找到满足 table[index] >= code >= table[index+1] 的区间。 */
  for (index = 0U; index < NTC_TABLE_LAST_INDEX; index++)
  {
    if ((code <= s_ntc_code_table[index]) &&
        (code >= s_ntc_code_table[index + 1U]))
    {
      break;                                /* 命中区间，退出查找。 */
    }
  }

  code_span = (int32_t)s_ntc_code_table[index] - (int32_t)s_ntc_code_table[index + 1U];
  code_frac = (int32_t)s_ntc_code_table[index] - (int32_t)code;
  if (code_span <= 0)                       /* 表数据异常时退回左端温度，避免除零。 */
  {
    return (int16_t)(NTC_TABLE_BASE_DECI_C + (int16_t)index * NTC_TABLE_STEP_DECI_C);
  }

  /* 线性插值：T = 左端温度 + 区间温度跨度 × 码值占比。 */
  return (int16_t)(NTC_TABLE_BASE_DECI_C +
                   (int16_t)index * NTC_TABLE_STEP_DECI_C +
                   (int16_t)((code_frac * NTC_TABLE_STEP_DECI_C) / code_span));
}

/*
 * @brief 按当前温度和上一等级计算新等级，带 3°C 回滞。
 * @param temp_deci_c 当前温度，单位 0.1°C。
 * @param current_level 上一次的等级，见 NTC_Level。
 * @return 新的等级。
 * @note 升档立即生效；降档必须低于“阈值 - 回滞”，防止临界点反复切换。
 */
static uint8_t NTC_CalcLevel(int16_t temp_deci_c, uint8_t current_level)
{
  if (current_level == NTC_LEVEL_PROTECT)   /* 已处于严重等级时优先判断能否降档。 */
  {
    if (temp_deci_c < (NTC_PROTECT_DECI_C - NTC_HYSTERESIS_DECI_C))
    {
      /* 退出严重后还要判断是否仍处于警告区间。 */
      return (temp_deci_c >= (NTC_WARN_DECI_C - NTC_HYSTERESIS_DECI_C)) ?
             NTC_LEVEL_WARN : NTC_LEVEL_NORMAL;
    }
    return NTC_LEVEL_PROTECT;               /* 未低于回滞下限，继续保持严重等级。 */
  }

  if (current_level == NTC_LEVEL_WARN)      /* 已处于警告等级。 */
  {
    if (temp_deci_c >= NTC_PROTECT_DECI_C)
    {
      return NTC_LEVEL_PROTECT;             /* 升到严重阈值立即升档。 */
    }
    if (temp_deci_c < (NTC_WARN_DECI_C - NTC_HYSTERESIS_DECI_C))
    {
      return NTC_LEVEL_NORMAL;              /* 低于警告回滞下限才恢复正常。 */
    }
    return NTC_LEVEL_WARN;
  }

  if (temp_deci_c >= NTC_PROTECT_DECI_C)    /* 正常等级直接按阈值判断。 */
  {
    return NTC_LEVEL_PROTECT;
  }
  if (temp_deci_c >= NTC_WARN_DECI_C)
  {
    return NTC_LEVEL_WARN;
  }
  return NTC_LEVEL_NORMAL;
}

/*
 * @brief 打印当前温度，自动处理负号和小数位。
 * @param tag 日志标签，例如 "T"、"WARN"、"PROTECT"、"recovered"。
 * @note 只允许在主循环调用；不要在中断中使用 printf。
 */
static void NTC_PrintTemperature(const char *tag)
{
  int16_t magnitude = s_state.temp_deci_c; /* 取绝对值前的温度副本。 */
  char sign = ' ';                          /* 默认正数不打印符号。 */

  if (magnitude < 0)                        /* 负温度时单独输出负号。 */
  {
    sign = '-';
    magnitude = (int16_t)(-magnitude);
  }

  APP_LOG_INFO("[NTC] %s T=%c%d.%uC\r\n", tag, sign,
               (int)(magnitude / 10), (unsigned int)(magnitude % 10));
}

/*
 * @brief 初始化 NTC 软件状态，必须在 ADC 初始化成功后调用。
 * @note 不访问硬件，只清空滤波缓存、等级和日志分频。
 */
void NTC_Init(void)
{
  uint8_t i;                                /* 滤波缓存清零下标。 */

  s_state.valid = 0U;                       /* 尚未采样，温度状态无效。 */
  s_state.temp_deci_c = 0;                  /* 温度初值 0.0°C，仅占位。 */
  s_state.level = NTC_LEVEL_NORMAL;         /* 等级从正常开始。 */
  s_hist_pos = 0U;                          /* 环形缓存写指针归零。 */
  s_hist_count = 0U;                        /* 尚未填充任何历史值。 */
  s_hist_sum = 0U;                          /* 总和清零，避免旧值参与平均。 */
  s_log_divider = 0U;                       /* 首次更新即可打印一行温度。 */
  s_fault_logged = 0U;                      /* 允许首次故障输出日志。 */
  for (i = 0U; i < NTC_FILTER_DEPTH; i++)
  {
    s_hist_code[i] = 0U;                    /* 逐项清零，避免使用未初始化 RAM。 */
  }
}

/*
 * @brief 执行一次 NTC 采样、换算、滤波、阈值判断和日志输出。
 * @note 由主循环每 500ms 调用一次；单次耗时约 2ms，禁止在中断中调用。
 * @note 采样失败或 NTC 开短路时只把 valid 置 0，不改变已有等级，也不影响充电。
 */
void NTC_Update(void)
{
  uint16_t code;                            /* 本次 16 轮平均后的 ADC 原始码。 */
  uint16_t filtered;                        /* 4 点滑动平均后的码值。 */
  int16_t temp_deci_c;                      /* 换算后的温度，单位 0.1°C。 */
  uint8_t new_level;                        /* 本次计算出的过温等级。 */
  uint8_t i;                                /* 故障时清空滤波缓存的下标。 */
  BSP_ADC_Status status;                    /* ADC 采样返回状态。 */

  status = BSP_ADC_ReadNtcRaw(&code);       /* 启动一次 NTC 通道采样。 */
  if (status != BSP_ADC_STATUS_OK)          /* ADC 未初始化、忙或超时。 */
  {
    if (s_fault_logged == 0U)               /* 故障只在首次出现时打印，避免刷屏。 */
    {
      s_fault_logged = 1U;
      APP_LOG_ERROR("[NTC] ADC read failed, status=%u\r\n", (unsigned int)status);
    }
    s_state.valid = 0U;                     /* 标记本次温度不可信。 */
    return;                                 /* 保留上一次温度和等级，等待下次恢复。 */
  }

  /* 码值贴近 0 或满量程，说明 NTC 短路或开路，结果不可用于保护判断。 */
  if ((code <= NTC_CODE_SHORT_MAX) || (code >= NTC_CODE_OPEN_MIN))
  {
    if (s_fault_logged == 0U)
    {
      s_fault_logged = 1U;
      APP_LOG_ERROR("[NTC] sensor open/short, code=%u\r\n", (unsigned int)code);
    }
    s_state.valid = 0U;                     /* 故障期间不更新温度。 */
    /* 滤波复位必须连同缓存数组一起清零：只清 sum/pos 会让下一次采样
       减去数组中的旧值，造成 uint32 下溢并输出一次错误低温。 */
    s_hist_pos = 0U;                        /* 清空滤波状态，恢复后重新累积。 */
    s_hist_count = 0U;
    s_hist_sum = 0U;
    for (i = 0U; i < NTC_FILTER_DEPTH; i++) /* 逐项清零历史码值，避免下溢。 */
    {
      s_hist_code[i] = 0U;
    }
    return;
  }

  s_fault_logged = 0U;                      /* 本次采样正常，允许下次故障重新打印。 */

  /* 4 点滑动平均：先减去最旧值，再写入新值，最后按实际样本数求平均。 */
  s_hist_sum -= s_hist_code[s_hist_pos];    /* 去掉即将被覆盖的旧样本。 */
  s_hist_code[s_hist_pos] = code;           /* 记录本次原始码。 */
  s_hist_sum += code;                       /* 累加新样本。 */
  s_hist_pos = (uint8_t)((s_hist_pos + 1U) % NTC_FILTER_DEPTH); /* 写指针循环前移。 */
  if (s_hist_count < NTC_FILTER_DEPTH)      /* 启动初期样本不足，按实际数量平均。 */
  {
    s_hist_count++;
  }
  filtered = (uint16_t)(s_hist_sum / s_hist_count); /* 整数平均，抑制单次采样抖动。 */

  temp_deci_c = NTC_CodeToDeciC(filtered);  /* 查表插值得到 0.1°C 精度温度。 */
  s_state.temp_deci_c = temp_deci_c;        /* 更新对外温度。 */
  s_state.valid = 1U;                       /* 本次结果可信。 */

  new_level = NTC_CalcLevel(temp_deci_c, s_state.level); /* 带迟滞计算新等级。 */
  if (new_level != s_state.level)           /* 等级变化时立即输出明确提示。 */
  {
    s_state.level = new_level;              /* 先保存新等级，日志读取的是新状态。 */
    s_log_divider = 0U;                     /* 重置常态日志分频，避免紧接着重复打印。 */
    if (new_level == NTC_LEVEL_PROTECT)     /* 进入严重过温。 */
    {
      APP_LOG_ERROR("[NTC] PROTECT T=%d.%uC >= %d.%uC\r\n",
                    (int)(temp_deci_c / 10), (unsigned int)(temp_deci_c % 10),
                    (int)(NTC_PROTECT_DECI_C / 10),
                    (unsigned int)(NTC_PROTECT_DECI_C % 10));
    }
    else if (new_level == NTC_LEVEL_WARN)   /* 进入警告。 */
    {
      APP_LOG_INFO("[NTC] WARN T=%d.%uC >= %d.%uC\r\n",
                   (int)(temp_deci_c / 10), (unsigned int)(temp_deci_c % 10),
                   (int)(NTC_WARN_DECI_C / 10),
                   (unsigned int)(NTC_WARN_DECI_C % 10));
    }
    else                                    /* 回落到正常。 */
    {
      NTC_PrintTemperature("recovered");
    }
    return;                                 /* 本周期已经打印，跳过常态日志。 */
  }

  s_log_divider++;                          /* 等级未变时按分频打印常态温度。 */
  if (s_log_divider >= NTC_LOG_PERIOD_UPDATES)
  {
    s_log_divider = 0U;
    NTC_PrintTemperature("T");
  }
}

/*
 * @brief 返回最近一次温度状态的结构体副本。
 * @return NTC_State；valid=0 时 temp_deci_c 为上一次有效值，UI 应显示占位。
 * @note 只在主循环上下文读写，无需关中断保护。
 */
NTC_State NTC_GetState(void)
{
  return s_state;                           /* 结构体拷贝，调用者修改副本不影响内部状态。 */
}
