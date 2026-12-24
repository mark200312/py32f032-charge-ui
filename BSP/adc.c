#include "py32f0xx_hal.h"  /* 引入 PY32 HAL 库，以及 GPIO、ADC 和校准接口的声明。 */
#include "adc.h"            /* 引入本模块公开的状态码、采样结构体和函数声明。 */
#include "debug_log.h"      /* 引入统一日志总开关及信息/错误输出宏。 */
#include <string.h>         /* 引入 memset()，用于将输出结构体初始化为全 0。 */

#define BSP_ADC_SAMPLE_COUNT             16U          /* 每轮结果包含的 CSPX/CSNX 成对采样次数。 */
#define BSP_ADC_MAX_CODE                 4095U        /* 12 位 ADC 的最大原始码。 */
#define BSP_ADC_REFERENCE_UV             3000000ULL   /* ADC 参考电压，按 VCCA=3.0V 换算为 uV。 */
#define BSP_ADC_SHUNT_RESISTOR_MOHM      15ULL        /* 原理图 RS2 阻值，单位 mΩ。 */
#define BSP_ADC_POLL_TIMEOUT_MS          10U          /* 单次规则通道转换的轮询超时，单位 ms。 */
#define BSP_ADC_POWER_SCALE              1000ULL      /* mV×mA 转换为 mW 时使用的除数。 */
/* NTC 通道：原理图 PB0 经 R44=100K 上拉到 VIN_3V，NTC 100K 下接到 SGND。
   数据手册表 3-2 确认 PB0 的附加功能为 ADC_IN8，因此固定占用 Rank3。 */
#define BSP_ADC_NTC_CHANNEL              ADC_CHANNEL_8 /* NTC 使用 ADC_IN8（PB0）。 */
#define BSP_ADC_SEQUENCE_RANKS           3U           /* 规则序列固定为 CSPX、CSNX、NTC 三路。 */

/* 先对 16 次原始码求差再换算时，差分电压公式对应的固定分母：4095×16。 */
#define BSP_ADC_SHUNT_DENOMINATOR \
  ((uint64_t)BSP_ADC_MAX_CODE * BSP_ADC_SAMPLE_COUNT)

/* 电流公式在差分电压分母基础上再乘以 RS2=15mΩ，单位关系为 uV/mΩ=mA。 */
#define BSP_ADC_CURRENT_DENOMINATOR \
  (BSP_ADC_SHUNT_DENOMINATOR * BSP_ADC_SHUNT_RESISTOR_MOHM)

/* ADC1 句柄仅由本模块访问，防止其他代码意外修改规则序列或转换状态。 */
static ADC_HandleTypeDef s_adc_handle;

/* 初始化成功标志：0=尚未初始化或上次失败，1=可以启动规则组采样。 */
static uint8_t s_adc_initialized = 0U;

/**
 * @brief  将 HAL 外设状态转换为 ADC 模块对外状态。
 * @param  hal_status：HAL_ADC_Start()、HAL_ADC_PollForConversion() 等函数的返回值。
 * @retval 对应的 BSP_ADC_Status；HAL_OK 映射为 BSP_ADC_STATUS_OK。
 * @note   所有公开函数使用统一状态，调用者无需依赖 HAL 内部错误码。
 */
static BSP_ADC_Status BSP_ADC_MapHalStatus(HAL_StatusTypeDef hal_status)
{
  if (hal_status == HAL_OK)                  /* 判断本次 HAL 外设操作是否成功完成。 */
  {
    return BSP_ADC_STATUS_OK;                /* HAL 成功时向上层返回本模块的统一成功状态。 */
  }

  if (hal_status == HAL_BUSY)                /* 判断 ADC 是否正在处理其他转换而无法响应。 */
  {
    return BSP_ADC_STATUS_BUSY;              /* 保留“忙”状态，便于调用者稍后重新采样。 */
  }

  if (hal_status == HAL_TIMEOUT)             /* 判断轮询等待是否超过设定的时间。 */
  {
    return BSP_ADC_STATUS_TIMEOUT;           /* 单独返回超时，便于区分外设忙和硬件无响应。 */
  }

  return BSP_ADC_STATUS_ERROR;               /* 其余 HAL_ERROR 等情况统一按外设错误处理。 */
}

/**
 * @brief  启动一次双通道规则序列，依次读取 CSPX 和 CSNX 原始码。
 * @param  cspx_value：输出 PA9/CSPX 的 12 位原始码。
 * @param  csnx_value：输出 PA10/CSNX 的 12 位原始码。
 * @retval BSP_ADC_STATUS_OK 表示两个通道均读取成功；否则返回忙、超时或外设错误。
 * @note   Rank1=CSPX、Rank2=CSNX；每轮读取后停止 ADC，下一轮从 Rank1 重新开始。
 * @note   任一步骤失败都会尝试停止 ADC，且不会向输出变量写入不完整的一对数据。
 */
static BSP_ADC_Status BSP_ADC_ReadPair(uint16_t *cspx_value,
                                       uint16_t *csnx_value)
{
  HAL_StatusTypeDef hal_status;  /* 保存 HAL 启动、轮询和停止操作的原始返回状态。 */
  uint16_t cspx_raw;             /* 暂存 PA9/CSPX 通道的 12 位 ADC 原始码。 */
  uint16_t csnx_raw;             /* 暂存 PA10/CSNX 通道的 12 位 ADC 原始码。 */
  BSP_ADC_Status result;         /* 保存停止 ADC 后转换得到的本模块状态码。 */

  hal_status = HAL_ADC_Start(&s_adc_handle);  /* 软件启动一次包含 Rank1、Rank2 的规则序列。 */
  if (hal_status != HAL_OK)                   /* 启动失败说明本次没有得到任何有效转换结果。 */
  {
    return BSP_ADC_MapHalStatus(hal_status);  /* 将启动失败原因转换后返回，不继续读取数据寄存器。 */
  }

  /* EOC 配置为单通道转换结束，因此第一次轮询得到 Rank1/CSPX。 */
  hal_status = HAL_ADC_PollForConversion(&s_adc_handle,
                                         BSP_ADC_POLL_TIMEOUT_MS); /* 最多等待 10ms，直到 CSPX 转换完成。 */
  if (hal_status != HAL_OK)                   /* 第一路等待失败时不能形成有效的一对采样值。 */
  {
    (void)HAL_ADC_Stop(&s_adc_handle);         /* 主动停止规则序列，避免 ADC 状态影响下一次采样。 */
    return BSP_ADC_MapHalStatus(hal_status);  /* 返回第一路转换的忙、超时或错误状态。 */
  }
  cspx_raw = (uint16_t)(HAL_ADC_GetValue(&s_adc_handle) & BSP_ADC_MAX_CODE); /* 读取 CSPX 并仅保留低 12 位。 */

  /* 读取 CSPX 后继续等待同一规则序列中的 Rank2/CSNX。 */
  hal_status = HAL_ADC_PollForConversion(&s_adc_handle,
                                         BSP_ADC_POLL_TIMEOUT_MS); /* 继续等待同一序列中的 CSNX 转换完成。 */
  if (hal_status != HAL_OK)                   /* 第二路失败时丢弃已经读取的 CSPX，保证数据成对有效。 */
  {
    (void)HAL_ADC_Stop(&s_adc_handle);         /* 停止未完整结束的序列，恢复可重新启动的状态。 */
    return BSP_ADC_MapHalStatus(hal_status);  /* 返回第二路转换的失败原因。 */
  }
  csnx_raw = (uint16_t)(HAL_ADC_GetValue(&s_adc_handle) & BSP_ADC_MAX_CODE); /* 读取 CSNX 并仅保留低 12 位。 */

  hal_status = HAL_ADC_Stop(&s_adc_handle);    /* 两路均已读取，停止 ADC，下一次启动会重新从 Rank1 开始。 */
  result = BSP_ADC_MapHalStatus(hal_status);   /* 将停止操作的 HAL 状态转换为模块统一状态。 */
  if (result != BSP_ADC_STATUS_OK)             /* 停止失败时不向调用者输出可能不可靠的数据。 */
  {
    return result;                             /* 直接返回停止失败状态，两个输出指针均不被写入。 */
  }

  *cspx_value = cspx_raw;                      /* 两路转换和停止均成功后，写回调用者的 CSPX 变量。 */
  *csnx_value = csnx_raw;                      /* 同时写回 CSNX，保证输出的是同一轮完整采样。 */
  return BSP_ADC_STATUS_OK;                    /* 返回成功，通知上层可以使用这一对原始码。 */
}

/*
 * @brief 对 PB0/NTC 节点执行 16 轮采样，返回四舍五入后的平均 ADC 原始码。
 * @param avg_code 输出 0～4095 的平均原始码，不能为 NULL。
 * @return OK=采样成功；参数、初始化、忙、超时或外设错误返回对应状态。
 * @note 规则序列固定为 CSPX(9)→CSNX(10)→NTC(8)，本函数逐轮读取三个通道，
 *       只保留第三路结果，因此 A1 采样逻辑无需修改。
 * @note 每轮转换后都停止 ADC，下一轮重新从 Rank1 开始，避免序列错位。
 * @note 16 轮共 48 次转换，按 247.5 周期估算约 2ms；只允许在主循环调用。
 */
BSP_ADC_Status BSP_ADC_ReadNtcRaw(uint16_t *avg_code)
{
  uint32_t code_sum = 0U;              /* 累加 16 轮 NTC 原始码，最大 4095×16，32 位足够。 */
  uint32_t round;                      /* 当前采样轮次，从 0 计数到 15。 */
  uint8_t rank;                        /* 当前规则序列 Rank 下标，0～2。 */
  uint16_t raw_value = 0U;             /* 本轮最后一个 Rank（NTC）的原始码。 */
  HAL_StatusTypeDef hal_status;        /* 保存 HAL 启动、轮询和停止的返回状态。 */

  if (avg_code == NULL)                /* 输出指针为空时无法写回结果。 */
  {
    return BSP_ADC_STATUS_INVALID_PARAM;
  }
  if (s_adc_initialized == 0U)         /* 未初始化时 GPIO、ADC 和校准都不可用。 */
  {
    return BSP_ADC_STATUS_NOT_INITIALIZED;
  }

  /* 逐轮启动完整三通道序列，丢弃前两路，只累计 NTC。 */
  for (round = 0U; round < BSP_ADC_SAMPLE_COUNT; round++)
  {
    hal_status = HAL_ADC_Start(&s_adc_handle); /* 软件启动一次 CSPX→CSNX→NTC 序列。 */
    if (hal_status != HAL_OK)                  /* 启动失败说明本轮没有任何有效转换。 */
    {
      return BSP_ADC_MapHalStatus(hal_status);
    }

    /* 依次等待三个通道的 EOC，raw_value 最终保存 Rank3/NTC 的值。 */
    for (rank = 0U; rank < BSP_ADC_SEQUENCE_RANKS; rank++)
    {
      hal_status = HAL_ADC_PollForConversion(&s_adc_handle, BSP_ADC_POLL_TIMEOUT_MS);
      if (hal_status != HAL_OK)                /* 任一 Rank 超时或出错都丢弃本轮数据。 */
      {
        (void)HAL_ADC_Stop(&s_adc_handle);     /* 停止未完成的序列，恢复可重新启动的状态。 */
        return BSP_ADC_MapHalStatus(hal_status);
      }
      raw_value = (uint16_t)(HAL_ADC_GetValue(&s_adc_handle) & BSP_ADC_MAX_CODE); /* 读当前通道，仅保留 12 位。 */
    }

    hal_status = HAL_ADC_Stop(&s_adc_handle);  /* 三路读完即停止，下一轮从 Rank1 重新开始。 */
    if (hal_status != HAL_OK)                  /* 停止失败时不使用可能被覆盖的采样值。 */
    {
      return BSP_ADC_MapHalStatus(hal_status);
    }

    code_sum += raw_value;                     /* 只累计 NTC 通道，前两路结果直接丢弃。 */
  }

  /* 加半个样本再整除，实现四舍五入，避免平均值系统性偏低。 */
  *avg_code = (uint16_t)((code_sum + (BSP_ADC_SAMPLE_COUNT / 2U)) /
                         BSP_ADC_SAMPLE_COUNT);
  return BSP_ADC_STATUS_OK;
}

/**
 * @brief  初始化 PA9/CSPX、PA10/CSNX 双通道和 PB0/NTC 单通道，并完成硬件校准。
 * @retval BSP_ADC_STATUS_OK 表示初始化成功或此前已经初始化；其他值表示失败。
 * @note   PA9 对应 ADC_IN9，PA10 对应 ADC_IN10，PB0 对应 ADC_IN8，均配置为无上下拉模拟输入。
 * @note   ADC 使用 12 位右对齐、软件触发、三 Rank 扫描和 247.5 周期采样时间。
 * @note   NTC 只在 ReadNtcRaw 中读取，ReadA 仍只使用前两个 Rank，互不影响。
 * @note   必须在 HAL_Init() 和系统时钟配置完成后调用，不使用 DMA 和 ADC 中断。
 */
BSP_ADC_Status BSP_ADC_Init(void)
{
  GPIO_InitTypeDef gpio_init = {0};         /* GPIO 配置结构体先清零，避免未使用字段含有随机值。 */
  ADC_ChannelConfTypeDef channel_config = {0}; /* 通道配置结构体先清零，再逐项设置 Rank1 和 Rank2。 */
  HAL_StatusTypeDef hal_status;             /* 保存 ADC 初始化、通道配置和校准的 HAL 返回状态。 */
  BSP_ADC_Status result;                    /* 保存校准状态映射后的模块统一状态码。 */

  if (s_adc_initialized != 0U)               /* 检查此前是否已经完成 GPIO、ADC 和校准初始化。 */
  {
    return BSP_ADC_STATUS_OK;                /* 已初始化则直接成功返回，避免重复校准和重复改写寄存器。 */
  }

  /* GPIO 和 ADC 时钟在本模块内集中配置，无需额外修改 HAL MSP 文件。 */
  __HAL_RCC_GPIOA_CLK_ENABLE();              /* 打开 GPIOA 时钟，否则 PA9、PA10 的引脚配置不会生效。 */
  __HAL_RCC_GPIOB_CLK_ENABLE();              /* 打开 GPIOB 时钟，NTC 使用的 PB0 属于 GPIOB。 */
  __HAL_RCC_ADC_CLK_ENABLE();                /* 打开 ADC1 外设时钟，允许后续访问 ADC 寄存器。 */

  gpio_init.Pin = GPIO_PIN_9 | GPIO_PIN_10;  /* 同时选择 PA9/CSPX 和 PA10/CSNX 两个采样引脚。 */
  gpio_init.Mode = GPIO_MODE_ANALOG;         /* 配置为模拟输入，断开数字输入输出通路以减少干扰和功耗。 */
  gpio_init.Pull = GPIO_NOPULL;              /* 关闭内部上下拉，避免附加电流影响采样节点的原始电压。 */
  HAL_GPIO_Init(GPIOA, &gpio_init);          /* 将上述引脚编号、模拟模式和无上下拉配置写入 GPIOA。 */

  /* PB0/NTC 同样配置为模拟输入；外部已有 100K 上拉，内部上下拉必须关闭。 */
  gpio_init.Pin = GPIO_PIN_0;                /* 只选择 PB0 一个引脚，避免影响 GPIOB 上的 I2C 引脚。 */
  HAL_GPIO_Init(GPIOB, &gpio_init);          /* 模拟模式、无上下拉与 CSPX/CSNX 保持一致。 */

  s_adc_handle.Instance = ADC1;              /* 指定本模块使用芯片内部的 ADC1 外设。 */
  s_adc_handle.Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4; /* ADC 使用 PCLK 四分频，降低转换时钟频率。 */
  s_adc_handle.Init.Resolution = ADC_RESOLUTION_12B;           /* 使用 12 位分辨率，原始码范围为 0～4095。 */
  s_adc_handle.Init.DataAlign = ADC_DATAALIGN_RIGHT;           /* 转换结果右对齐，低 12 位直接对应有效原始码。 */
  s_adc_handle.Init.ScanConvMode = ADC_SCAN_ENABLE;            /* 开启扫描，使一次启动能按 Rank 顺序转换两个通道。 */
  s_adc_handle.Init.EOCSelection = ADC_EOC_SINGLE_CONV;        /* 每个通道转换结束都产生 EOC，便于逐通道轮询读取。 */
  s_adc_handle.Init.LowPowerAutoWait = DISABLE;                /* 关闭自动等待，本模块通过软件轮询控制转换节奏。 */
  s_adc_handle.Init.ContinuousConvMode = DISABLE;              /* 关闭连续转换，每次 HAL_ADC_Start() 只执行一轮序列。 */
  s_adc_handle.Init.NbrOfConversion = BSP_ADC_SEQUENCE_RANKS; /* 规则序列：CSPX、CSNX、NTC 共三路。 */
  s_adc_handle.Init.DiscontinuousConvMode = DISABLE;           /* 关闭间断模式，两个 Rank 在一次启动中连续完成。 */
  s_adc_handle.Init.NbrOfDiscConversion = 1U;                  /* 间断数量设为 1；间断模式关闭时该字段不参与转换。 */
  s_adc_handle.Init.ExternalTrigConv = ADC_SOFTWARE_START;     /* 选择软件触发，由 HAL_ADC_Start() 主动启动采样。 */
  s_adc_handle.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE; /* 不使用外部触发边沿。 */
  s_adc_handle.Init.DMAContinuousRequests = DISABLE;           /* 关闭 DMA 连续请求，数据由软件轮询读取。 */
  s_adc_handle.Init.Overrun = ADC_OVR_DATA_PRESERVED;          /* 溢出时保留原数据，防止未读取的数据被新结果覆盖。 */

  hal_status = HAL_ADC_Init(&s_adc_handle);  /* 将以上全部 ADC 工作参数写入硬件并初始化句柄状态。 */
  if (hal_status != HAL_OK)                  /* 检查 ADC 基本初始化是否成功。 */
  {
    /* 输出 HAL 原始状态，区分外设忙、超时和一般硬件错误。 */
    APP_LOG_ERROR("[ADC] HAL init failed, hal=%u\r\n", (unsigned int)hal_status);
    return BSP_ADC_MapHalStatus(hal_status); /* 初始化失败则直接返回，不继续配置通道或执行校准。 */
  }

  /* 第一个转换结果为 CSPX，即 RS2 正向差分电压的高电位采样端。 */
  channel_config.Channel = ADC_CHANNEL_9;    /* Rank1 选择 ADC_IN9，对应原理图 PA9/CSPX。 */
  channel_config.Rank = ADC_REGULAR_RANK_1;  /* 将 CSPX 放在规则序列第 1 个位置，启动后最先转换。 */
  channel_config.SamplingTime = ADC_SAMPLETIME_247CYCLES_5; /* 采样 247.5 周期，延长采样以减小源阻抗影响。 */
  hal_status = HAL_ADC_ConfigChannel(&s_adc_handle, &channel_config); /* 应用 CSPX 的通道、顺序和采样时间。 */
  if (hal_status != HAL_OK)                  /* 检查 Rank1 通道配置是否成功写入。 */
  {
    (void)HAL_ADC_DeInit(&s_adc_handle);     /* 配置失败则反初始化 ADC，避免保留不完整硬件状态。 */
    /* Rank1 对应 PA9/CSPX，打印错误可快速定位到具体通道配置阶段。 */
    APP_LOG_ERROR("[ADC] CSPX config failed, hal=%u\r\n", (unsigned int)hal_status);
    return BSP_ADC_MapHalStatus(hal_status); /* 返回 Rank1 配置失败原因。 */
  }

  /* 第二个转换结果为 CSNX，软件使用 CSPX 减去 CSNX 得到 RS2 压差。 */
  channel_config.Channel = ADC_CHANNEL_10;   /* Rank2 改选 ADC_IN10，对应原理图 PA10/CSNX。 */
  channel_config.Rank = ADC_REGULAR_RANK_2;  /* 将 CSNX 放在规则序列第 2 个位置，紧随 CSPX 转换。 */
  channel_config.SamplingTime = ADC_SAMPLETIME_247CYCLES_5; /* 两路采用相同采样时间，保持采样条件一致。 */
  hal_status = HAL_ADC_ConfigChannel(&s_adc_handle, &channel_config); /* 应用 CSNX 的通道、顺序和采样时间。 */
  if (hal_status != HAL_OK)                  /* 检查 Rank2 通道配置是否成功写入。 */
  {
    (void)HAL_ADC_DeInit(&s_adc_handle);     /* 配置失败则撤销 ADC 初始化，便于后续重新初始化。 */
    /* Rank2 对应 PA10/CSNX，错误日志不参与正常采样路径。 */
    APP_LOG_ERROR("[ADC] CSNX config failed, hal=%u\r\n", (unsigned int)hal_status);
    return BSP_ADC_MapHalStatus(hal_status); /* 返回 Rank2 配置失败原因。 */
  }

  /* 第三个转换结果为 NTC 分压节点；ReadA 不读取它，只有 ReadNtcRaw 使用。 */
  channel_config.Channel = BSP_ADC_NTC_CHANNEL; /* Rank3 选择 ADC_IN8，对应原理图 PB0/NTC。 */
  channel_config.Rank = ADC_REGULAR_RANK_3;     /* 放在序列最后，保证现有 A1 两路顺序完全不变。 */
  channel_config.SamplingTime = ADC_SAMPLETIME_247CYCLES_5; /* 与电流通道一致，减小源阻抗带来的偏差。 */
  hal_status = HAL_ADC_ConfigChannel(&s_adc_handle, &channel_config); /* 应用 NTC 的通道、顺序和采样时间。 */
  if (hal_status != HAL_OK)                     /* 检查 Rank3 通道配置是否成功写入。 */
  {
    (void)HAL_ADC_DeInit(&s_adc_handle);        /* 配置失败时撤销初始化，避免半配置状态被使用。 */
    APP_LOG_ERROR("[ADC] NTC config failed, hal=%u\r\n", (unsigned int)hal_status);
    return BSP_ADC_MapHalStatus(hal_status);    /* 返回 Rank3 配置失败原因。 */
  }

  /* 校准必须在 ADC 禁止且首次规则转换前执行；16 次校准用于提高稳定性。 */
  hal_status = HAL_ADCEx_Calibration_Start(&s_adc_handle,
                                           ADC_CALIBRATION_NUMBER_16); /* 启动 16 次硬件校准，修正内部偏移和电容误差。 */
  if (hal_status != HAL_OK)                  /* 检查校准流程是否能够正常启动和结束。 */
  {
    (void)HAL_ADC_DeInit(&s_adc_handle);     /* 校准失败则反初始化 ADC，禁止使用未校准的采样结果。 */
    /* 校准启动失败时保留 HAL 状态，避免把未校准数据用于电流计算。 */
    APP_LOG_ERROR("[ADC] calibration start failed, hal=%u\r\n",
                  (unsigned int)hal_status);
    return BSP_ADC_MapHalStatus(hal_status); /* 返回校准启动或执行过程中的错误。 */
  }

  /* GetStatus() 内部同时检查 OFFSUC 和 CAPSUC，任一失败都视为校准失败。 */
  hal_status = HAL_ADCEx_Calibration_GetStatus(&s_adc_handle); /* 读取校准结果，确认偏移和电容校准均成功。 */
  result = BSP_ADC_MapHalStatus(hal_status);   /* 将校准检查结果转换为模块统一状态码。 */
  if (result != BSP_ADC_STATUS_OK)             /* 任一校准项目未成功都不能置位初始化完成标志。 */
  {
    (void)HAL_ADC_DeInit(&s_adc_handle);       /* 撤销本次 ADC 配置，保证失败后能够重新执行完整初始化。 */
    /* 输出模块统一状态码，便于与上层 ADC 错误日志对应。 */
    APP_LOG_ERROR("[ADC] calibration status failed, status=%u\r\n",
                  (unsigned int)result);
    return result;                             /* 返回具体校准失败状态，不开放采样接口。 */
  }

  s_adc_initialized = 1U;                      /* GPIO、ADC、双通道和校准全部成功后才允许启动采样。 */
  /* 初始化及 16 次硬件校准全部通过，仅在启动阶段输出一次。 */
  APP_LOG_INFO("[ADC] init ok, 12bit CH9/CH10/CH8 calibration ok\r\n");
  return BSP_ADC_STATUS_OK;                    /* 向上层报告 ADC 初始化完成。 */
}

/**
 * @brief  对 CSPX、CSNX 进行 16 次成对采样，计算 RS2 压差和 A 口电流。
 * @param  sample：输出采样结果，不能为 NULL；函数进入时先清零。
 * @retval BSP_ADC_STATUS_OK 表示 sample 有效；其他值表示参数、初始化或转换错误。
 * @note   先累计原始码再求差，避免每次采样都进行整数除法而损失精度。
 * @note   Vshunt(uV)=D×3000000/(4095×16)，I(mA)=Vshunt(uV)/15。
 *         D 为 CSPX 原始码总和减 CSNX 原始码总和，反向差值统一钳位为 0。
 * @note   3.0V/12 位时单码约 0.733mV，对 15mΩ 电阻约对应 48.8mA。
 *         平均只能降低随机噪声，不能消除 ADC 失调、VREF 偏差和电阻容差。
 */
BSP_ADC_Status BSP_ADC_ReadA(BSP_ADC_Sample *sample)
{
  uint32_t cspx_sum = 0U;         /* 累加 16 次 CSPX 原始码，最大值为 4095×16=65520。 */
  uint32_t csnx_sum = 0U;         /* 累加 16 次 CSNX 原始码，使用 32 位防止累加溢出。 */
  uint32_t difference_sum;        /* 保存 CSPX 总和减 CSNX 总和的正向差值。 */
  uint32_t sample_index;          /* 记录当前采样轮数，从 0 计数到 15。 */
  uint16_t cspx_raw;              /* 接收本轮 Rank1 得到的 CSPX 12 位原始码。 */
  uint16_t csnx_raw;              /* 接收本轮 Rank2 得到的 CSNX 12 位原始码。 */
  BSP_ADC_Status result;          /* 保存每一轮双通道采样的执行状态。 */

  if (sample == NULL)             /* 检查输出指针，防止后续清零和写结果时访问空地址。 */
  {
    return BSP_ADC_STATUS_INVALID_PARAM; /* 输出指针为空属于调用参数错误，不执行任何 ADC 操作。 */
  }

  (void)memset(sample, 0, sizeof(*sample)); /* 先清空平均码、压差和电流，失败时不会残留上次结果。 */

  if (s_adc_initialized == 0U)    /* 检查 GPIO、ADC 通道和硬件校准是否已全部初始化成功。 */
  {
    return BSP_ADC_STATUS_NOT_INITIALIZED; /* 未初始化时禁止启动转换，提醒先调用 BSP_ADC_Init()。 */
  }

  for (sample_index = 0U; sample_index < BSP_ADC_SAMPLE_COUNT; sample_index++) /* 连续执行 16 轮成对采样。 */
  {
    result = BSP_ADC_ReadPair(&cspx_raw, &csnx_raw); /* 每轮依次读取一次 CSPX 和一次 CSNX。 */
    if (result != BSP_ADC_STATUS_OK)  /* 任一轮失败都会破坏整组平均结果的有效性。 */
    {
      /* 输出失败轮次和状态码；不在 16 轮正常循环内逐次打印。 */
      APP_LOG_ERROR("[ADC] pair read failed, index=%lu status=%u\r\n",
                    (unsigned long)sample_index, (unsigned int)result);
      return result;                  /* 立即返回错误，已经清零的输出中不会写入部分累计结果。 */
    }

    cspx_sum += cspx_raw;             /* 累加本轮 CSPX，先求和再统一换算可保留更多精度。 */
    csnx_sum += csnx_raw;             /* 累加本轮 CSNX，与 CSPX 使用完全相同的采样次数。 */
  }

  /* 平均码保留给调试和上层检查；电气量仍由原始总和计算以减少舍入误差。 */
  sample->cspx_avg = (uint16_t)((cspx_sum + (BSP_ADC_SAMPLE_COUNT / 2U)) /
                                BSP_ADC_SAMPLE_COUNT); /* 加 8 后除以 16，得到四舍五入的 CSPX 平均码。 */
  sample->csnx_avg = (uint16_t)((csnx_sum + (BSP_ADC_SAMPLE_COUNT / 2U)) /
                                BSP_ADC_SAMPLE_COUNT); /* 加 8 后除以 16，得到四舍五入的 CSNX 平均码。 */

  if (cspx_sum <= csnx_sum)           /* 判断差值是否为零或反向，反向电流不属于本接口的正向测量范围。 */
  {
    /* 反向或零差分仍输出双通道平均码，便于判断输入共模和接线状态。 */
    APP_LOG_INFO("[ADC] CSPX=%u CSNX=%u DIFF=0 SHUNT=0.000000V I=0.000A\r\n",
                 (unsigned int)sample->cspx_avg, (unsigned int)sample->csnx_avg);
    return BSP_ADC_STATUS_OK;         /* 保留平均码，压差和电流维持清零值，避免无符号减法下溢。 */
  }

  difference_sum = cspx_sum - csnx_sum; /* 得到 16 次采样的正向差值，供压差和电流共同使用。 */

  /* 加半个分母实现四舍五入；64 位中间值避免原始码总和乘参考电压时溢出。 */
  sample->shunt_uv = (uint32_t)((((uint64_t)difference_sum *
                                  BSP_ADC_REFERENCE_UV) +
                                 (BSP_ADC_SHUNT_DENOMINATOR / 2ULL)) /
                                BSP_ADC_SHUNT_DENOMINATOR); /* 按 D×3000000/(4095×16) 计算 RS2 压差，单位 uV。 */

  /* 电流直接从原始码差换算，避免先得到 uV 再除电阻产生二次舍入。 */
  sample->current_ma = (uint32_t)((((uint64_t)difference_sum *
                                    BSP_ADC_REFERENCE_UV) +
                                   (BSP_ADC_CURRENT_DENOMINATOR / 2ULL)) /
                                  BSP_ADC_CURRENT_DENOMINATOR); /* 再除以 RS2=15mΩ，得到 A 口电流，单位 mA。 */

  /* 每次 A1 采样结束仅打印一次双通道平均码、差分电压和换算电流。 */
  APP_LOG_INFO("[ADC] CSPX=%u CSNX=%u DIFF=%lu SHUNT=%lu.%06luV I=%lu.%03luA\r\n",
               (unsigned int)sample->cspx_avg, (unsigned int)sample->csnx_avg,
               (unsigned long)difference_sum,
               (unsigned long)(sample->shunt_uv / 1000000U),
               (unsigned long)(sample->shunt_uv % 1000000U),
               (unsigned long)(sample->current_ma / 1000U),
               (unsigned long)(sample->current_ma % 1000U));
  return BSP_ADC_STATUS_OK;           /* 16 轮采样和全部换算完成，输出结构体现在有效。 */
}



/**
 * @brief  计算 A 口功率，并从 1C1A 混合 HY5334 总线快照中拆分出 C 口数据。
 * @param  bus_data：混合 HY5334 总线快照，其电流和功率包含 C 口与 A 口。
 * @param  a_current_ma：主控 ADC 测得的 A 口电流，单位 mA。
 * @param  a_voltage_mv：A 口输出电压，单位 mV，通常使用总线 voltage_mv。
 * @param  a_data：输出 A 口电气数据；协议字段沿用总线的 RegC3/RegC6，其余原始寄存器保持 0。
 * @param  c_data：输出 C 口数据，电流和功率为总线值减去 A 口后的结果。
 * @retval BSP_ADC_STATUS_OK 表示成功；其他值表示参数、总线快照或功率范围无效。
 * @note   A功率(mW)=A电压(mV)×A电流(mA)/1000，使用 64 位中间乘法。
 * @note   C电压=总线电压，C电流=max(总电流-A电流,0)，C功率=max(总功率-A功率,0)。
 * @note   C 口协议、PD 请求和原始寄存器来自混合总线，并非 C 口独立测得。
 * @note   A 口协议位同样来自共享 RegC3/RegC6；A、C 同插时其中可能混有 C 口 PD/UFCS 位，
 *         因此上层显示 A 口协议时必须使用 HY5334_DPDMProtocolText() 过滤 PD/UFCS。
 * @note   A 口 attached 不由电流推断，保持为 0；valid=1 仅表示本次电气换算有效。
 * @note   使用局部结果最后一次性写回，允许 bus_data 与任一输出别名，失败时不部分更新。
 */
BSP_ADC_Status BSP_ADC_SplitMixedPort(const HY5334_Data *bus_data,
                                      uint32_t a_current_ma,
                                      uint32_t a_voltage_mv,
                                      HY5334_Data *a_data,
                                      HY5334_Data *c_data)
{
  HY5334_Data a_result;             /* 局部保存拆分后的 A 口结果，全部成功后再一次性写回。 */
  HY5334_Data c_result;             /* 局部保存拆分后的 C 口结果，避免失败时只更新部分字段。 */
  uint64_t a_power_mw;              /* 使用 64 位保存电压与电流的乘法结果，防止中间值溢出。 */

  if ((bus_data == NULL) || (a_data == NULL) || (c_data == NULL) ||
      (a_data == c_data))           /* 检查三个指针均有效，并禁止 A、C 输出指向同一结构体。 */
  {
    return BSP_ADC_STATUS_INVALID_PARAM; /* 参数不满足要求时直接返回，避免空指针访问或输出互相覆盖。 */
  }

  if (bus_data->valid == 0U)        /* 只有有效的 HY5334 总线快照才能作为拆分依据。 */
  {
    return BSP_ADC_STATUS_INVALID_DATA; /* 总线数据无效时拒绝计算，避免生成看似有效的 C 口结果。 */
  }

  (void)memset(&a_result, 0, sizeof(a_result)); /* 清零 A 口结构体，只填写可确定的电气和协议数据。 */
  /* A 口与 C 口共用芯片 2 的 RegC3/RegC6，协议原始值必须跟随总线透传；
     否则 A 口协议会一直是 NONE。上层用 HY5334_DPDMProtocolText() 过滤掉 C 口的 PD/UFCS 位。 */
  a_result.protocol_status_reg = bus_data->protocol_status_reg; /* 复制 RegC3 原始值，供 A 口协议解码。 */
  a_result.protocol_detail_reg = bus_data->protocol_detail_reg; /* 复制 RegC6 原始值，供 QC/FCP 版本解码。 */
  c_result = *bus_data;             /* 先复制完整总线快照，保留 C 口需要沿用的协议和寄存器信息。 */

  a_power_mw = ((uint64_t)a_voltage_mv * (uint64_t)a_current_ma) /
               BSP_ADC_POWER_SCALE; /* 按 mV×mA/1000 计算 A 口功率，最终单位为 mW。 */
  if (a_power_mw > UINT32_MAX)      /* 检查换算结果是否超过 HY5334_Data.power_mw 的 32 位范围。 */
  {
    return BSP_ADC_STATUS_INVALID_DATA; /* 超出范围时不写回任何输出，防止强制转换造成数据截断。 */
  }

  a_result.valid = 1U;              /* 标记本次 A 口电压、电流和功率换算结果有效。 */
  a_result.voltage_mv = a_voltage_mv; /* 保存调用者提供的 A 口输出电压，不是 RS2 两端的压差。 */
  a_result.current_ma = a_current_ma; /* 保存主控 ADC 根据 RS2 压差计算出的 A 口电流。 */
  a_result.power_mw = (uint32_t)a_power_mw; /* 范围检查通过后，将 64 位功率结果写入 32 位字段。 */

  c_result.voltage_mv = bus_data->voltage_mv; /* C 口与混合总线共用输出电压，因此直接沿用总线电压。 */
  if (bus_data->current_ma > a_current_ma) /* 先比较总电流与 A 口电流，确认可以安全执行无符号减法。 */
  {
    c_result.current_ma = bus_data->current_ma - a_current_ma; /* 总电流减去 A 口电流，得到 C 口电流。 */
  }
  else
  {
    c_result.current_ma = 0U;       /* A 口电流大于或等于总电流时钳位为 0，避免无符号下溢。 */
  }

  if (bus_data->power_mw > a_result.power_mw) /* 先比较总功率与 A 口功率，避免直接相减产生下溢。 */
  {
    c_result.power_mw = bus_data->power_mw - a_result.power_mw; /* 总功率减去 A 口功率，得到 C 口功率。 */
  }
  else
  {
    c_result.power_mw = 0U;         /* A 口功率大于或等于总功率时，将 C 口功率限制为 0。 */
  }

  *a_data = a_result;               /* 所有计算均成功后，一次性输出完整的 A 口结构体。 */
  *c_data = c_result;               /* 同时输出完整的 C 口结构体，支持 bus_data 与输出别名。 */
  /* 拆分日志同时给出 A1 和扣除后的 C2，便于核对总线总量是否守恒。 */
  APP_LOG_INFO("[ADC] split A1=%lu.%03luV/%lu.%03luA/%lu.%03luW C2=%lu.%03luV/%lu.%03luA/%lu.%03luW\r\n",
               (unsigned long)(a_result.voltage_mv / 1000U),
               (unsigned long)(a_result.voltage_mv % 1000U),
               (unsigned long)(a_result.current_ma / 1000U),
               (unsigned long)(a_result.current_ma % 1000U),
               (unsigned long)(a_result.power_mw / 1000U),
               (unsigned long)(a_result.power_mw % 1000U),
               (unsigned long)(c_result.voltage_mv / 1000U),
               (unsigned long)(c_result.voltage_mv % 1000U),
               (unsigned long)(c_result.current_ma / 1000U),
               (unsigned long)(c_result.current_ma % 1000U),
               (unsigned long)(c_result.power_mw / 1000U),
               (unsigned long)(c_result.power_mw % 1000U));
  return BSP_ADC_STATUS_OK;
}
