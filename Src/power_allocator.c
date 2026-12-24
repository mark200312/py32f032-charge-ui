#include "power_allocator.h"
#include "debug_log.h" /* 统一日志总开关；PDO 组内不写日志，完成后统一输出。 */
#include <stddef.h>

/*
 * 文件职责：保存三口功率分配表，并将分配结果应用到两颗 HY5334。
 *
 * 数据流：MP/RegC1 端口状态 -> 更新三口在位掩码 -> 计算功率计划
 *         -> C 口：先清除出厂 PPS，再按端口预算配置两套 PPS APDO，
 *            同时设置 5V PDO0 电流档和 PDO2～PDO5 固定电压档功率；
 *            A 口：设置 Reg31 的 QC/DPDM 功率字段。
 * 端口映射：芯片 1 只有 C1，走 PDO；芯片 2 同时挂 C2 和 A1，两路各管各的：
 *           C2 只用自己的预算写 PDO，A1 只用自己的预算写 Reg31；
 *           不再把两路预算相加后写进 PDO，否则 C 口可能吃满整颗芯片的合并预算。
 * 协商说明：PDO 写入只改变后续广播能力；广播值发生变化时，ApplyPlan 会写
 *           RegA0 bit6(pdo_resend) 主动重发 Source_Capabilities，使手机按最新
 *           能力重新协商（不拉低 VBUS，不会断充）。广播未变化时不会重发。
 */

#define POWER_ALLOCATOR_FIXED_PDO_CURRENT_STEP_MA 10U /* 手册规定 FPDO2～FPDO5 电流字段为 10mA/bit。 */
/* 各电压档电流硬上限：PD 固定 PDO 最大允许 5A，但超过 3A 需要 5A E-Marker 线缆；
   本机无法识别线缆，统一按 3A 保守宣告，只有 20V 档放宽到 3.25A 以凑满 65W。
   若不加此上限，65W 预算会让 9V 档算成 7.22A、12V 档 5.42A，属协议非法值。 */
#define POWER_ALLOCATOR_RAIL_CAP_MA_9V      3000U /* 9V 档电流上限，3A → 27W。 */
#define POWER_ALLOCATOR_RAIL_CAP_MA_12V     3000U /* 12V 档电流上限，3A → 36W。 */
#define POWER_ALLOCATOR_RAIL_CAP_MA_15V     3000U /* 15V 档电流上限，3A → 45W。 */
#define POWER_ALLOCATOR_RAIL_CAP_MA_20V     3250U /* 20V 档电流上限，3.25A → 65W。 */
/* PPS 两套 APDO 的配置参数：共用 3.3V 下限，分别覆盖低压大电流与高压低电流。
   两路都按"功率预算 ÷ 该路最高电压"算电流，保证任意请求电压都不突破端口预算。 */
#define POWER_ALLOCATOR_PPS_APDO6_MAX_MV   11000U /* APDO6 电压上限 11V（覆盖 3.3～11V）。 */
#define POWER_ALLOCATOR_PPS_APDO7_MAX_MV   21000U /* APDO7 电压上限 21V（覆盖 3.3～21V）。 */
#define POWER_ALLOCATOR_PPS_CURRENT_STEP_MA 50U   /* APDO 电流字段固定 50mA/LSB。 */
#define POWER_ALLOCATOR_PPS_CURRENT_CAP_MA  3000U /* 无 E-Marker 识别，PPS 统一按 3A 保守封顶。 */
#define POWER_ALLOCATOR_PPS_CURRENT_MIN_MA  500U  /* 低于 0.5A 的 APDO 无实用价值，直接禁用。 */
#define POWER_ALLOCATOR_MASK_UNKNOWN        0xFFU /* 强制首次有效组合执行一次配置。 */
#define POWER_ALLOCATOR_MODE_UNKNOWN        0xFFU /* 强制首次有效模式执行一次配置。 */
#define POWER_ALLOCATOR_COMBINATION_COUNT   8U    /* 三个端口共有 0～7 八种在位组合。 */

/** 一个插口组合的三路功率上限，顺序固定为 C1、C2、A1。 */
typedef struct
{
  uint32_t c1_limit_mw;
  uint32_t c2_limit_mw;
  uint32_t a1_limit_mw;
} PowerAllocator_Limits;

/*
 * 三张独立功率表：第一维=充电模式（节能/均衡/全速），第二维=三口在位组合（掩码 0～7）。
 *
 * 【单位】所有数值单位均为 mW（毫瓦），例如 65000U = 65.000W。
 * 【列顺序】每个 {c1, c2, a1} 依次是 C1口、C2口、A1口 的功率上限。
 * 【行顺序】第二维索引 = 在位掩码，0～7 依次对应：
 *   掩码0=无端口    掩码1=C1        掩码2=C2        掩码3=C1+C2
 *   掩码4=A1        掩码5=C1+A1     掩码6=C2+A1     掩码7=C1+C2+A1
 * 【性质】这些是"能力上限（预算）"，不是端口实际输出功率；实际输出由手机请求和负载决定。
 * 【核心结论】三种模式的 PDO 电压档位完全相同（5/9/12/15/20V，在 WriteChip 里写死），
 *   唯一随模式变化的就是这里的功率数值 → 下游用 I=P/V 算出不同的电流上限。
 *   所以"切换充电模式"本质是切换每个 PDO 的最大电流宣告，而不是切换电压。
 */
static const PowerAllocator_Limits s_power_tables
  [POWER_ALLOCATOR_MODE_COUNT][POWER_ALLOCATOR_COMBINATION_COUNT] =
{
  { /* 模式0 节能：单 C 口封顶 25W。行索引顺序：无,C1,C2,C1+C2,A1,C1+A1,C2+A1,C1+C2+A1 */
    {0U, 0U, 0U},          /* 掩码0 无端口    ：三路全 0mW */
    {25000U, 0U, 0U},      /* 掩码1 仅 C1     ：C1=25W（单口 5V 档选 5A） */
    {0U, 25000U, 0U},      /* 掩码2 仅 C2     ：C2=25W（单口 5V 档选 5A） */
    {15000U, 10000U, 0U},  /* 掩码3 C1+C2     ：C1=15W, C2=10W（C2≥7.5W 才够 5V 最低档 1.5A） */
    {0U, 0U, 12500U},      /* 掩码4 仅 A1     ：A1=12.5W（Reg31 按 1.024W/LSB 四舍五入） */
    {15000U, 0U, 10000U},  /* 掩码5 C1+A1     ：C1=15W, A1=10W */
    {0U, 15000U, 10000U},  /* 掩码6 C2+A1     ：C2=15W, A1=10W */
    {12500U, 7500U, 5000U} /* 掩码7 C1+C2+A1  ：C1=12.5W, C2=7.5W（恰为 5V 最低档边界，低于则 chip2 整组 PDO 失败）, A1=5W */
  },
  { /* 模式1 均衡：单 C 口封顶 45W。行索引顺序同上。 */
    {0U, 0U, 0U},          /* 掩码0 无端口    ：三路全 0mW */
    {45000U, 0U, 0U},      /* 掩码1 仅 C1     ：C1=45W */
    {0U, 45000U, 0U},      /* 掩码2 仅 C2     ：C2=45W */
    {30000U, 15000U, 0U},  /* 掩码3 C1+C2     ：C1=30W, C2=15W（C1 口优先分配） */
    {0U, 0U, 18000U},      /* 掩码4 仅 A1     ：A1=18W */
    {27000U, 0U, 18000U},  /* 掩码5 C1+A1     ：C1=27W, A1=18W */
    {0U, 27000U, 18000U},  /* 掩码6 C2+A1     ：C2=27W, A1=18W */
    {27000U, 9000U, 9000U} /* 掩码7 C1+C2+A1  ：C1=27W, C2=9W, A1=9W */
  },
  { /* 模式2 全速：沿用原来的最高 65W 功率表。行索引顺序同上。 */
    {0U, 0U, 0U},          /* 掩码0 无端口    ：三路全 0mW */
    {65000U, 0U, 0U},      /* 掩码1 仅 C1     ：C1=65W（整机单口最大功率） */
    {0U, 65000U, 0U},      /* 掩码2 仅 C2     ：C2=65W */
    {45000U, 20000U, 0U},  /* 掩码3 C1+C2     ：C1=45W, C2=20W（C1 口优先分配） */
    {0U, 0U, 22500U},      /* 掩码4 仅 A1     ：A1=22.5W */
    {40000U, 0U, 22500U},  /* 掩码5 C1+A1     ：C1=40W, A1=22.5W */
    {0U, 40000U, 22500U},  /* 掩码6 C2+A1     ：C2=40W, A1=22.5W */
    {40000U, 12000U, 12000U}/* 掩码7 C1+C2+A1：C1=40W, C2=12W, A1=12W */
  }
};

static uint8_t s_attached_mask;          /* 最近一次由 MP/Reg73 确认的三口在位组合。 */
static uint8_t s_applied_mask;           /* 已成功完整写入两颗芯片的在位组合。 */
static PowerAllocator_Mode s_selected_mode;/* 用户已选择、可能仍等待下次 MP 事件的模式。 */
static PowerAllocator_Mode s_active_mode;  /* 当前 active 功率计划使用的模式。 */
static PowerAllocator_Mode s_applied_mode; /* 最近一次完整 PDO 写入采用的模式。 */
static PowerAllocator_Plan s_plan;       /* 当前 active 三口功率分配计划。 */

/* 每颗芯片最近一次成功写入的 PDO 广播能力（充电器侧"上限"，区别于手机请求）。
   第二维为 PDO 编号：0=5V(PDO0)，1 未用，2=9V，3=12V，4=15V，5=20V，6/7=PPS APDO；
   6/7 的电压存的是该 APDO 的电压上限，下限固定 3.3V（见 HY5334_ConfigPps）。
   仅在对应 PDO 写寄存器成功后置 valid=1，值才可信；供日志/UI 对照手机的 REQ 使用。 */
static uint32_t s_advertised_voltage_mv[HY5334_CHIP_COUNT][8U];
static uint32_t s_advertised_current_ma[HY5334_CHIP_COUNT][8U];
static uint8_t  s_advertised_valid[HY5334_CHIP_COUNT][8U];

/* 每颗芯片本轮 PDO/APDO 广播值是否发生变化：仅变化时才重发 Source_Capabilities，
   避免对广播未变的稳定端口做无谓的重新协商。 */
static uint8_t s_cap_changed[HY5334_CHIP_COUNT];

/**
 * @brief  更新某一档 PDO 的广播能力缓存，并在值发生变化时登记"需要重发"。
 * @param  chip       目标 HY5334。
 * @param  pdo        缓存第二维下标：0=5V，2～5=固定电压档，6/7=PPS APDO。
 * @param  voltage_mv 新的广播电压上限，mV。
 * @param  current_ma 新的广播电流上限，mA。
 * @param  valid      新值是否有效（0=该档被禁用）。
 * @retval 无。
 * @note   只有电压、电流或有效位任一变化才置 s_cap_changed，避免相同值重复触发重发。
 * @note   本函数只维护软件缓存，不访问 I2C；寄存器写入由调用者先行完成。
 */
static void PowerAllocator_CacheCap(HY5334_Chip chip, uint8_t pdo,
                                    uint32_t voltage_mv, uint32_t current_ma,
                                    uint8_t valid)
{
  /* 与旧缓存逐项比较，任意一项不同即表示本轮广播能力发生了变化。 */
  if ((s_advertised_voltage_mv[chip][pdo] != voltage_mv) ||
      (s_advertised_current_ma[chip][pdo] != current_ma) ||
      (s_advertised_valid[chip][pdo] != valid))
  {
    s_cap_changed[chip] = 1U; /* 登记该芯片需要在本轮配置结束后重发广播。 */
  }
  /* 无论是否变化都刷新缓存，保证下次比较基准是最新写入值。 */
  s_advertised_voltage_mv[chip][pdo] = voltage_mv;
  s_advertised_current_ma[chip][pdo] = current_ma;
  s_advertised_valid[chip][pdo] = valid;
}

/**
 * @brief  按当前模式和插口组合查表，生成 C1、C2、A1 的功率预算。
 * @param  mode：目标充电模式，无效编号按全速模式处理。
 * @param  attached_mask：三个 POWER_ALLOCATOR_PORT_xxx 掩码的按位组合。
 * @param  plan：输出分配计划；未插入端口和空闲字段均清零。
 * @retval 无。
 */
void PowerAllocator_Calculate(PowerAllocator_Mode mode, uint8_t attached_mask,
                              PowerAllocator_Plan *plan)
{
  const PowerAllocator_Limits *limits; /* 指向功率表中"当前模式+当前掩码"那一行的指针。 */

  if (plan == 0) /* 公共接口首先检查输出指针，避免空指针写入导致硬件异常。 */
  {
    return;
  }
  if (mode >= POWER_ALLOCATOR_MODE_COUNT) /* 模式编号越界（如 0xFF 未知态）时，兜底用全速模式。 */
  {
    mode = POWER_ALLOCATOR_MODE_FULL;
  }

  /* 只保留三个有效位（C1/C2/A1），过滤掉掩码里可能混入的无效高位，
     结果直接作为功率表第二维索引，定位到当前模式下的对应行。 */
  attached_mask &= POWER_ALLOCATOR_PORT_ALL;
  limits = &s_power_tables[mode][attached_mask]; /* 取出该行：三路功率上限（单位 mW）。 */
  plan->c1_limit_mw = limits->c1_limit_mw;       /* C1 口功率预算 → 下游写芯片1的 PDO 电流。 */
  plan->c2_limit_mw = limits->c2_limit_mw;       /* C2 口功率预算 → 芯片2 PD PDO 的电流上限。 */
  plan->a1_limit_mw = limits->a1_limit_mw;       /* A1 口功率预算 → 芯片2 Reg31 的 QC 功率上限。 */
  plan->total_limit_mw = limits->c1_limit_mw +   /* 三口预算求和，仅用于日志显示，不参与电流计算。 */
                         limits->c2_limit_mw +
                         limits->a1_limit_mw;
  plan->attached_mask = attached_mask;           /* 回写本次实际采用的掩码，供调用方核对。 */
  plan->mode = mode;                             /* 回写本次实际采用的模式（越界已被纠正为全速）。 */
}

/**
 * @brief  初始化功率分配运行状态，不访问 HY5334 寄存器。
 * @param  无。
 * @retval 无。
 * @note   默认选择和激活全速模式，首次有效组合会强制执行完整 PDO 配置。
 */
void PowerAllocator_Init(void)
{
  s_attached_mask = 0U;
  s_applied_mask = POWER_ALLOCATOR_MASK_UNKNOWN;
  s_selected_mode = POWER_ALLOCATOR_MODE_FULL;
  s_active_mode = POWER_ALLOCATOR_MODE_FULL;
  s_applied_mode = (PowerAllocator_Mode)POWER_ALLOCATOR_MODE_UNKNOWN;
  PowerAllocator_Calculate(s_active_mode, 0U, &s_plan);
  /* 默认模式仅在内存中激活，首次真实 MP 事件仍会执行完整 PDO 配置。 */
  APP_LOG_INFO("[PWR] init selected=%u active=%u pending=%u\r\n",
               (unsigned int)s_selected_mode, (unsigned int)s_active_mode,
               (unsigned int)PowerAllocator_IsModePending());
}

/**
 * @brief  保存用户选择的新模式，不在当前 PD 合约期间直接写寄存器。
 * @param  mode：节能、均衡或全速模式。
 * @retval 1=保存成功；0=模式编号无效。
 */
uint8_t PowerAllocator_SelectMode(PowerAllocator_Mode mode)
{
  if (mode >= POWER_ALLOCATOR_MODE_COUNT)
  {
    /* 非法模式不修改原选择，输出错误便于定位 UI 或调用参数问题。 */
    APP_LOG_ERROR("[PWR] select invalid mode=%u\r\n", (unsigned int)mode);
    return 0U;
  }
  s_selected_mode = mode;
  /* 这里只保存选择，不访问 I2C；pending=1 表示等待下一次真实 MP 事件。 */
  APP_LOG_INFO("[PWR] mode selected=%u active=%u pending=%u\r\n",
               (unsigned int)s_selected_mode, (unsigned int)s_active_mode,
               (unsigned int)PowerAllocator_IsModePending());
  return 1U;
}

/** 读取用户选择的模式，不访问 I2C。 */
PowerAllocator_Mode PowerAllocator_GetSelectedMode(void)
{
  return s_selected_mode;
}

/** 读取当前 active 功率计划的模式，不访问 I2C。 */
PowerAllocator_Mode PowerAllocator_GetActiveMode(void)
{
  return s_active_mode;
}

/** 判断所选模式是否仍等待下一次真实 MP 事件应用。 */
uint8_t PowerAllocator_IsModePending(void)
{
  return (s_selected_mode != s_active_mode) ? 1U : 0U;
}

/**
 * @brief  根据当前系统组合选择 HY5334 的 5V PDO0 配置模式。
 * @param  chip：即将配置的芯片编号。
 * @param  attached_mask：整机三口在位掩码。
 * @retval 单口、同芯片混合端口或跨芯片混合输出模式。
 */
static HY5334_OutputMode PowerAllocator_SelectOutputMode(HY5334_Chip chip,
                                                          uint8_t attached_mask)
{
  /* 整机只有任意一个物理端口时，该芯片使用单口 1.5～5A 电流档。 */
  if ((attached_mask == POWER_ALLOCATOR_PORT_C1) ||
      (attached_mask == POWER_ALLOCATOR_PORT_C2) ||
      (attached_mask == POWER_ALLOCATOR_PORT_A1))
  {
    return HY5334_OUTPUT_SINGLE_PORT;
  }

  /* 仅芯片 2 的 C2+A1 同时工作时，使用同芯片混合端口配置字段。 */
  if ((chip == HY5334_CHIP_2) &&
      (attached_mask == (POWER_ALLOCATOR_PORT_C2 | POWER_ALLOCATOR_PORT_A1)))
  {
    return HY5334_OUTPUT_MIXED_PORT;
  }

  /* 其余多口组合均跨两颗芯片，使用混合芯片配置字段。 */
  return HY5334_OUTPUT_MIXED_CHIP;
}

/**
 * @brief  按 C 口功率预算计算并下发两套 PPS APDO。
 * @param  chip      目标 HY5334（芯片1=C1，芯片2=C2）。
 * @param  budget_mw 该 C 口允许分配的功率预算，mW。
 * @retval HY5334_STATUS_OK 表示写入成功；否则返回首个 I2C 错误。
 * @note   两套 APDO 电流都按"功率预算 ÷ 该路最高电压"计算，再向下取整到 50mA，
 *         保证手机在范围内请求任意电压都不会突破预算；低电压时可用功率自然降低。
 * @note   APDO6=3.3～11V（低压大电流），APDO7=3.3～21V（高压低电流），两路共用 3.3V 下限。
 * @note   若某路算出电流低于 0.5A，则向驱动传 0 表示禁用该 APDO；两路均 0 时等价于不启用 PPS。
 * @note   PPS 与固定 PDO 共用同一份端口预算，手机同一时刻只建立一个合约，不会叠加功率。
 */
static HY5334_Status PowerAllocator_ConfigPps(HY5334_Chip chip, uint32_t budget_mw)
{
  uint32_t apdo6_ma; /* APDO6 (3.3～11V) 的电流上限，mA；0 表示禁用。 */
  uint32_t apdo7_ma; /* APDO7 (3.3～21V) 的电流上限，mA；0 表示禁用。 */
  HY5334_Status status; /* 驱动写入结果。 */

  /* APDO6：I = P×1000 / V_max（mW/mV 换算需补 1000 倍），先按 50mA 向下取整，
     再钳到 3A 上限；取整方向向下，保证不超预算。 */
  apdo6_ma = (budget_mw * 1000U) / POWER_ALLOCATOR_PPS_APDO6_MAX_MV;
  apdo6_ma = (apdo6_ma / POWER_ALLOCATOR_PPS_CURRENT_STEP_MA) *
             POWER_ALLOCATOR_PPS_CURRENT_STEP_MA;
  if (apdo6_ma > POWER_ALLOCATOR_PPS_CURRENT_CAP_MA)
  {
    apdo6_ma = POWER_ALLOCATOR_PPS_CURRENT_CAP_MA; /* 超过 3A 时按 3A 保守封顶。 */
  }
  if (apdo6_ma < POWER_ALLOCATOR_PPS_CURRENT_MIN_MA)
  {
    apdo6_ma = 0U; /* 低于 0.5A 时禁用该 APDO，传 0 给驱动。 */
  }

  /* APDO7：规则同 APDO6，只是最高电压取 21V，故电流天然更小。 */
  apdo7_ma = (budget_mw * 1000U) / POWER_ALLOCATOR_PPS_APDO7_MAX_MV;
  apdo7_ma = (apdo7_ma / POWER_ALLOCATOR_PPS_CURRENT_STEP_MA) *
             POWER_ALLOCATOR_PPS_CURRENT_STEP_MA;
  if (apdo7_ma > POWER_ALLOCATOR_PPS_CURRENT_CAP_MA)
  {
    apdo7_ma = POWER_ALLOCATOR_PPS_CURRENT_CAP_MA;
  }
  if (apdo7_ma < POWER_ALLOCATOR_PPS_CURRENT_MIN_MA)
  {
    apdo7_ma = 0U;
  }

  /* 驱动负责寄存器写入、范围校验与写顺序；这里只把预算换算后的参数交下去。 */
  status = HY5334_ConfigPps(chip,
                            POWER_ALLOCATOR_PPS_APDO6_MAX_MV, (uint16_t)apdo6_ma,
                            POWER_ALLOCATOR_PPS_APDO7_MAX_MV, (uint16_t)apdo7_ma);
  /* 成功后打印两路实际广播电流（0.00A 表示该路被禁用），便于 PD 分析仪对照。 */
  if (status == HY5334_STATUS_OK)
  {
    /* 把两路 APDO 的电压上限和电流写入广播能力缓存，供日志对照手机 REQ；
       被禁用的一路 valid=0，查询时返回 0，与"未写入"语义一致。 */
    PowerAllocator_CacheCap(chip, 6U, POWER_ALLOCATOR_PPS_APDO6_MAX_MV,
                            apdo6_ma, (apdo6_ma != 0U) ? 1U : 0U);
    PowerAllocator_CacheCap(chip, 7U, POWER_ALLOCATOR_PPS_APDO7_MAX_MV,
                            apdo7_ma, (apdo7_ma != 0U) ? 1U : 0U);
    APP_LOG_INFO("[PWR] chip=%u PPS apdo6=3.3-11V/%u.%02uA apdo7=3.3-21V/%u.%02uA\r\n",
                 (unsigned int)(chip + 1U),
                 (unsigned int)(apdo6_ma / 1000U), (unsigned int)((apdo6_ma % 1000U) / 10U),
                 (unsigned int)(apdo7_ma / 1000U), (unsigned int)((apdo7_ma % 1000U) / 10U));
  }
  return status;
}

/**
 * @brief  清除出厂 PPS 后，按端口预算重新配置两套 PPS APDO，并把功率写入
 *         5V PDO0 和 PDO2～PDO5。
 * @param  chip：目标 HY5334。
 * @param  output_mode：当前整机组合对应的 5V 配置模式。
 * @param  power_mw：该芯片 PD 端口（芯片1=C1，芯片2=C2）的功率上限。
 * @retval 首个写寄存器错误；全部配置成功时返回 HY5334_STATUS_OK。
 * @note   PDO2～PDO5 固定映射为 9V、12V、15V、20V，FPDO 电流步进为 10mA。
 * @note   各档功率会先按电流硬上限封顶（9/12/15V 为 3A，20V 为 3.25A），
 *         避免把整机 65W 预算直接套到低压档而算出 9V/7.22A 这类协议非法电流。
 * @note   固定 PDO 配置完成后追加两套 PPS APDO，与固定 PDO 共用同一份端口预算；
 *         PPS 电流按"预算 ÷ 该路最高电压"计算，保证任意请求电压都不突破预算。
 */
static HY5334_Status PowerAllocator_WriteChip(HY5334_Chip chip,
                                               HY5334_OutputMode output_mode,
                                               uint32_t power_mw)
{
  /* PDO2～PDO5 的电压写死为 9/12/15/20V（单位 mV），三种模式都不变；
     唯一随模式变化的是传入的 power_mw，因此下游只改变每个电压档的电流上限。 */
  static const uint16_t pdo_voltages_mv[4] = {9000U, 12000U, 15000U, 20000U};
  /* 每个电压档的电流硬上限（mA），顺序与 pdo_voltages_mv 一一对应。
     用于把"整机功率预算"限制在该档物理/协议允许的范围内。 */
  static const uint16_t pdo_current_cap_ma[4] =
  {
    POWER_ALLOCATOR_RAIL_CAP_MA_9V,  /* 9V  → 3A */
    POWER_ALLOCATOR_RAIL_CAP_MA_12V, /* 12V → 3A */
    POWER_ALLOCATOR_RAIL_CAP_MA_15V, /* 15V → 3A */
    POWER_ALLOCATOR_RAIL_CAP_MA_20V  /* 20V → 3.25A */
  };
  HY5334_Status status;   /* 保存每步 I2C 写寄存器的返回码，非 OK 立即中止。 */
  uint8_t i;              /* 循环下标：0→PDO2(9V)、1→PDO3(12V)、2→PDO4(15V)、3→PDO5(20V)。 */
  uint32_t rail_power_mw; /* 本档实际下发的功率 = min(功率预算, 电压 × 该档电流上限)。 */
  uint32_t written_ma;    /* 驱动出参：本档实际写入的广播电流（已取整），用于缓存对照。 */

  /* 第1步：清除出厂 PPS 类型和 PDO6/PDO7 电流，作为重新配置的起点；
     第4步会按本 C 口预算重新写回两套预算受限的 PPS APDO。 */
  status = HY5334_DisablePps(chip);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 第2步：配置 5V PDO0。电压固定 5V，驱动按 I=P/5V 算出电流后，
     在芯片支持的离散档位（1.5～5A）里选不超过该电流的最大档。 */
  status = HY5334_Set5VPowerLimit(chip, output_mode, power_mw, &written_ma);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  /* 写入成功后缓存 5V 档广播能力；值发生变化时登记需要重发广播。 */
  PowerAllocator_CacheCap(chip, 0U, 5000U, written_ma, 1U);

  /* 第3步：逐档配置 PDO2～PDO5（9/12/15/20V）。
     每档电压固定（取自 pdo_voltages_mv），功率先按该档电流上限封顶，
     再由驱动用 I=P/V 计算电流并按 10mA/LSB 向下取整。 */
  for (i = 0U; i < 4U; i++)
  {
    /* 用"电压 × 该档电流上限"算出本档允许的最大功率（mV × mA / 1000 = mW）。
       例：9V×3A = 27000mW；20V×3.25A = 65000mW。 */
    rail_power_mw = ((uint32_t)pdo_voltages_mv[i] *
                     (uint32_t)pdo_current_cap_ma[i]) / 1000U;
    /* 功率预算比该档上限还小时（节能/均衡模式常见），沿用小预算，否则钳到该档上限。 */
    if (rail_power_mw > power_mw)
    {
      rail_power_mw = power_mw;
    }
    status = HY5334_SetPdoPowerLimit(chip, (uint8_t)(i + 2U), /* pdo 编号 = 下标+2，即 PDO2～PDO5。 */
                                     pdo_voltages_mv[i],      /* 该档固定电压，三种模式相同。 */
                                     rail_power_mw,           /* 已按档位封顶的功率 → 电流不会超该档上限。 */
                                     POWER_ALLOCATOR_FIXED_PDO_CURRENT_STEP_MA, /* FPDO 电流步进 10mA/LSB。 */
                                     &written_ma);            /* 出参：驱动实际写入的取整电流。 */
    if (status != HY5334_STATUS_OK)
    {
      return status; /* 中途失败时保留错误，调用者会在后续采样中重试。 */
    }
    /* 写入成功后缓存本档广播能力；下标 i+2 即 PDO 编号（2/3/4/5）。 */
    PowerAllocator_CacheCap(chip, (uint8_t)(i + 2U), pdo_voltages_mv[i],
                            written_ma, 1U);
  }

  /* 第4步：在固定 PDO 基础上追加两套 PPS APDO，共用本 C 口的功率预算。
     PPS 与固定 PDO 是手机的可选项，同一时刻只建立一个合约，不会叠加功率。 */
  status = PowerAllocator_ConfigPps(chip, power_mw);
  if (status != HY5334_STATUS_OK)
  {
    return status; /* PPS 配置失败时返回错误，调用者会在后续采样中重试。 */
  }

  return HY5334_STATUS_OK;
}

/**
 * @brief  将当前功率计划应用到所有仍在位的 HY5334。
 * @param  无，输入使用模块内保存的 s_plan。
 * @retval 第一颗失败芯片的错误状态；全部成功返回 HY5334_STATUS_OK。
 * @note   芯片 2 的 C2 与 A1 分别配置：C2 写 PDO（只用 C2 预算），
 *         A1 写 Reg31（只用 A1 预算），两路互不叠加，各管各的预算。
 * @note   仅 A1 在位时不写 PDO：A 口没有 PD，避免 Set5VPowerLimit(0) 返回
 *         RANGE 导致整组配置失败。
 * @note   A1 拔出后不主动恢复 Reg31；A 口无设备时残留的功率上限不影响任何输出。
 */
static HY5334_Status PowerAllocator_ApplyPlan(void)
{
  HY5334_Status first_error = HY5334_STATUS_OK; /* 保存两颗芯片中最先出现的配置错误。 */
  HY5334_Status chip1_status = HY5334_STATUS_OK; /* 保存芯片 1 结果，延后到双芯片配置结束后打印。 */
  HY5334_Status chip2_status = HY5334_STATUS_OK; /* 保存芯片 2 C2 口 PDO 配置结果。 */
  HY5334_Status chip2_qc_status = HY5334_STATUS_OK; /* 保存芯片 2 A1 口 Reg31 QC 功率配置结果。 */
  HY5334_OutputMode chip1_mode = HY5334_OUTPUT_SINGLE_PORT; /* 保存芯片 1 实际使用的输出模式。 */
  HY5334_OutputMode chip2_mode = HY5334_OUTPUT_SINGLE_PORT; /* 保存芯片 2 实际使用的输出模式。 */

  /* 本轮重新配置前清零变化标志：只有真正改动了广播值的芯片才触发重发。 */
  s_cap_changed[HY5334_CHIP_1] = 0U;
  s_cap_changed[HY5334_CHIP_2] = 0U;

  if (s_plan.attached_mask == 0U)
  {
    return HY5334_STATUS_OK; /* 全部拔出时没有仍在线的芯片需要配置。 */
  }

  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C1) != 0U)
  {
    /* 先完成芯片 1 整组 PDO 写入，此处不输出日志。 */
    chip1_mode = PowerAllocator_SelectOutputMode(HY5334_CHIP_1,
                                                  s_plan.attached_mask);
    chip1_status = PowerAllocator_WriteChip(HY5334_CHIP_1, chip1_mode,
                                             s_plan.c1_limit_mw);
    if (chip1_status != HY5334_STATUS_OK)
    {
      first_error = chip1_status; /* 记录首个错误，但仍继续尝试配置芯片 2。 */
    }
  }

  /* 芯片 2 的 C2 口：只把 C2 自己的预算写进 PDO，不再叠加 A1 预算。 */
  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C2) != 0U)
  {
    /* 芯片 1 与芯片 2 之间保持无阻塞打印，尽量缩短完整 MP 配置窗口。 */
    chip2_mode = PowerAllocator_SelectOutputMode(HY5334_CHIP_2,
                                                  s_plan.attached_mask);
    /* C2 在位：PD 侧的 5V/9V/12V/15V/20V 电流上限只按 C2 预算计算。 */
    chip2_status = PowerAllocator_WriteChip(HY5334_CHIP_2, chip2_mode,
                                             s_plan.c2_limit_mw);
    if ((chip2_status != HY5334_STATUS_OK) && (first_error == HY5334_STATUS_OK))
    {
      first_error = chip2_status; /* 保留最先出现的错误，同时仍尝试配置 A1 口。 */
    }
  }

  /* 芯片 2 的 A1 口：A 口没有 CC/PD，功率限制只能走 Reg31 的 QC/DPDM 字段。
     只有 A1 在位时这里不会写 PDO，避免 5V 功率预算为 0 时选档失败。 */
  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_A1) != 0U)
  {
    /* A1 在位：把 A1 自己的预算换算成 1.024W/LSB 的码值写入 Reg31。 */
    chip2_qc_status = HY5334_SetQcPowerLimit(HY5334_CHIP_2,
                                              s_plan.a1_limit_mw);
    if ((chip2_qc_status != HY5334_STATUS_OK) &&
        (first_error == HY5334_STATUS_OK))
    {
      first_error = chip2_qc_status; /* 记录 Reg31 错误，上层会在下一次采样重试。 */
    }
  }

  /* 两颗芯片的全部 PDO 与 Reg31 操作已结束，此后才允许阻塞串口输出。 */
  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C1) != 0U)
  {
    if (chip1_status == HY5334_STATUS_OK)
    {
      APP_LOG_INFO("[PWR] chip=1 PDO ok out_mode=%u active=%u power=%lu.%03luW\r\n",
                   (unsigned int)chip1_mode,        /* 端口拓扑：0单口/1同芯片混合/2双芯片混合。 */
                   (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速，区别于 out_mode。 */
                   (unsigned long)(s_plan.c1_limit_mw / 1000U),
                   (unsigned long)(s_plan.c1_limit_mw % 1000U));
    }
    else
    {
      APP_LOG_ERROR("[PWR] chip=1 PDO failed out_mode=%u active=%u power=%lu.%03luW status=%u\r\n",
                    (unsigned int)chip1_mode,        /* 端口拓扑：0单口/1同芯片混合/2双芯片混合。 */
                    (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速。 */
                    (unsigned long)(s_plan.c1_limit_mw / 1000U),
                    (unsigned long)(s_plan.c1_limit_mw % 1000U),
                    (unsigned int)chip1_status);
    }
  }

  /* C2 口的 PDO 配置结果单独打印，功率只反映 C2 自己的预算。 */
  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C2) != 0U)
  {
    if (chip2_status == HY5334_STATUS_OK)
    {
      APP_LOG_INFO("[PWR] chip=2 PDO ok out_mode=%u active=%u power=%lu.%03luW\r\n",
                   (unsigned int)chip2_mode,        /* 端口拓扑：0单口/1同芯片混合/2双芯片混合。 */
                   (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速。 */
                   (unsigned long)(s_plan.c2_limit_mw / 1000U),
                   (unsigned long)(s_plan.c2_limit_mw % 1000U));
    }
    else
    {
      APP_LOG_ERROR("[PWR] chip=2 PDO failed out_mode=%u active=%u power=%lu.%03luW status=%u\r\n",
                    (unsigned int)chip2_mode,        /* 端口拓扑：0单口/1同芯片混合/2双芯片混合。 */
                    (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速。 */
                    (unsigned long)(s_plan.c2_limit_mw / 1000U),
                    (unsigned long)(s_plan.c2_limit_mw % 1000U),
                    (unsigned int)chip2_status);
    }
  }

  /* A1 口的 Reg31 功率配置结果单独打印，与 C2 的 PDO 结果相互独立。 */
  if ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_A1) != 0U)
  {
    if (chip2_qc_status == HY5334_STATUS_OK)
    {
      APP_LOG_INFO("[PWR] A1 QC ok active=%u power=%lu.%03luW\r\n",
                   (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速。 */
                   (unsigned long)(s_plan.a1_limit_mw / 1000U),
                   (unsigned long)(s_plan.a1_limit_mw % 1000U));
    }
    else
    {
      APP_LOG_ERROR("[PWR] A1 QC failed active=%u power=%lu.%03luW status=%u\r\n",
                    (unsigned int)s_active_mode,     /* 充电模式：0节能/1均衡/2全速。 */
                    (unsigned long)(s_plan.a1_limit_mw / 1000U),
                    (unsigned long)(s_plan.a1_limit_mw % 1000U),
                    (unsigned int)chip2_qc_status);
    }
  }

  /* 本轮 PDO/APDO 已全部写完：对广播值发生变化且仍在位的 C 口触发重发。
     pdo_resend 只重发 Source_Capabilities，不拉低 VBUS，因此不会断充；
     手机收到新能力后会重新 Request，使 REQ 落在最新 CAP 范围内。
     仅在对应芯片本次写 PDO 成功时重发，避免把半成品广播发给手机。
     重发失败只记录日志，不影响已完成的功率配置，也不触发整组重试。 */
  if ((chip1_status == HY5334_STATUS_OK) &&
      ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C1) != 0U) &&
      (s_cap_changed[HY5334_CHIP_1] != 0U))
  {
    HY5334_Status resend1 = HY5334_RequestPdoResend(HY5334_CHIP_1); /* 芯片 1 重发结果。 */
    if (resend1 == HY5334_STATUS_OK)
    {
      APP_LOG_INFO("[PWR] chip=1 pdo resend\r\n"); /* 便于 PD 分析仪对照新广播。 */
    }
    else
    {
      APP_LOG_ERROR("[PWR] chip=1 pdo resend failed status=%u\r\n",
                    (unsigned int)resend1); /* 重发失败不影响功率配置本身。 */
    }
  }

  if ((chip2_status == HY5334_STATUS_OK) &&
      ((s_plan.attached_mask & POWER_ALLOCATOR_PORT_C2) != 0U) &&
      (s_cap_changed[HY5334_CHIP_2] != 0U))
  {
    HY5334_Status resend2 = HY5334_RequestPdoResend(HY5334_CHIP_2); /* 芯片 2 重发结果。 */
    if (resend2 == HY5334_STATUS_OK)
    {
      APP_LOG_INFO("[PWR] chip=2 pdo resend\r\n"); /* 便于 PD 分析仪对照新广播。 */
    }
    else
    {
      APP_LOG_ERROR("[PWR] chip=2 pdo resend failed status=%u\r\n",
                    (unsigned int)resend2); /* 重发失败不影响功率配置本身。 */
    }
  }

  return first_error;
}

/**
 * @brief  更新一颗芯片对应的物理端口组合，并在组合变化时应用新计划。
 * @param  chip：状态来源芯片。
 * @param  port_attach：该芯片最新的 RegC1 A/C 解码结果。
 * @retval PDO 应用结果；读取错误由 Public 更新接口直接返回。
 */
static HY5334_Status PowerAllocator_UpdateAttachment(HY5334_Chip chip,
                                                      uint8_t port_attach)
{
  uint8_t chip_ports;
  uint8_t new_port_bits = 0U;
  uint8_t new_mask;
  HY5334_Status status;

  if (chip == HY5334_CHIP_1)
  {
    chip_ports = POWER_ALLOCATOR_PORT_C1;
    if (HY5334_PORT_HAS_C(port_attach))
    {
      new_port_bits = POWER_ALLOCATOR_PORT_C1;
    }
  }
  else if (chip == HY5334_CHIP_2)
  {
    chip_ports = POWER_ALLOCATOR_PORT_C2 | POWER_ALLOCATOR_PORT_A1;
    if (HY5334_PORT_HAS_C(port_attach))
    {
      new_port_bits |= POWER_ALLOCATOR_PORT_C2;
    }
    if (HY5334_PORT_HAS_A(port_attach))
    {
      new_port_bits |= POWER_ALLOCATOR_PORT_A1;
    }
  }
  else
  {
    return HY5334_STATUS_INVALID_PARAM;
  }

  /* 先清除该芯片旧状态，再填入最新 Reg73 结果，另一颗芯片状态保持不变。 */
  new_mask = (uint8_t)((s_attached_mask & (uint8_t)~chip_ports) |
                       new_port_bits);

  /* 组合、active 模式和已应用状态均一致时，不重复写寄存器。 */
  if ((new_mask == s_attached_mask) && (new_mask == s_applied_mask) &&
      (s_active_mode == s_applied_mode))
  {
    return HY5334_STATUS_OK;
  }

  s_attached_mask = new_mask;
  PowerAllocator_Calculate(s_active_mode, new_mask, &s_plan);
  status = PowerAllocator_ApplyPlan();
  /* 完整 PDO 流程结束后才打印三口计划，避免串口阻塞占用 MP 配置窗口。 */
  APP_LOG_INFO("[PWR] attach=0x%02X active=%u C1=%lu.%03luW C2=%lu.%03luW A1=%lu.%03luW total=%lu.%03luW status=%u\r\n",
               (unsigned int)new_mask, (unsigned int)s_active_mode,
               (unsigned long)(s_plan.c1_limit_mw / 1000U),
               (unsigned long)(s_plan.c1_limit_mw % 1000U),
               (unsigned long)(s_plan.c2_limit_mw / 1000U),
               (unsigned long)(s_plan.c2_limit_mw % 1000U),
               (unsigned long)(s_plan.a1_limit_mw / 1000U),
               (unsigned long)(s_plan.a1_limit_mw % 1000U),
               (unsigned long)(s_plan.total_limit_mw / 1000U),
               (unsigned long)(s_plan.total_limit_mw % 1000U),
               (unsigned int)status);
  if (status == HY5334_STATUS_OK)
  {
    /* 只有完整成功才同时记录组合和模式，失败后允许后续采样重试。 */
    s_applied_mask = new_mask;
    s_applied_mode = s_active_mode;
  }
  return status;
}

/**
 * @brief  使用轻量 MP/Reg73+RegC1 检测结果更新并应用功率计划。
 * @param  chip：状态来源芯片。
 * @param  state：HY5334_ReadPortState() 输出的端口状态，可为 NULL。
 * @param  read_status：端口状态读取结果。
 * @retval 成功、参数错误或 PDO 写入错误。
 * @note   NOT_ATTACHED 是正常拔出事件，会清除该芯片状态并重新分配其余端口。
 */
HY5334_Status PowerAllocator_UpdatePortState(HY5334_Chip chip,
                                              const HY5334_PortState *state,
                                              HY5334_Status read_status)
{
  if (read_status == HY5334_STATUS_NOT_ATTACHED)
  {
    /* 真实拔出事件也允许激活所选模式，并重分配其余仍在位端口。 */
    s_active_mode = s_selected_mode;
    return PowerAllocator_UpdateAttachment(chip, HY5334_PORT_NONE);
  }
  if (read_status != HY5334_STATUS_OK)
  {
    return read_status; /* 读取失败时保留最后确认状态，避免误清除其他端口预算。 */
  }
  if ((state == NULL) || (state->valid == 0U) || (state->mp_attached == 0U))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }

  /* 只有真实 MP 事件才激活选择，周期采样不会越过 PDO 配置时间窗。 */
  s_active_mode = s_selected_mode;
  return PowerAllocator_UpdateAttachment(chip, state->port_attach);
}

/**
 * @brief  使用完整 HY5334 采样快照更新并应用功率计划。
 * @param  chip：状态来源芯片。
 * @param  data：HY5334_ReadData() 输出的数据快照，可为 NULL。
 * @param  read_status：完整采样读取结果。
 * @retval 成功、采样错误或 PDO 写入错误。
 */
HY5334_Status PowerAllocator_UpdateChip(HY5334_Chip chip,
                                        const HY5334_Data *data,
                                        HY5334_Status read_status)
{
  if (read_status == HY5334_STATUS_NOT_ATTACHED)
  {
    return PowerAllocator_UpdateAttachment(chip, HY5334_PORT_NONE);
  }
  if (read_status != HY5334_STATUS_OK)
  {
    return read_status;
  }
  if ((data == NULL) || (data->valid == 0U) || (data->attached == 0U))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }

  return PowerAllocator_UpdateAttachment(chip, data->port_attach);
}

/**
 * @brief  读取当前期望的功率分配计划，不访问 I2C。
 * @param  plan：输出计划副本，空指针时直接返回。
 * @retval 无。
 * @note   即使最近一次硬件写入失败，这里仍返回期望计划而非确认已生效计划。
 */
void PowerAllocator_GetPlan(PowerAllocator_Plan *plan)
{
  if (plan != NULL)
  {
    *plan = s_plan;
  }
}

/**
 * @brief  查询某颗芯片指定 PDO 位置的"充电器广播能力上限"（电压/电流），用于对照手机 REQ。
 * @param  chip：目标 HY5334。
 * @param  pdo_position：来自 RegCB 的请求 PDO 位置（手册 1 基：1=5V，2=9V … 5=20V，6/7=PPS）。
 * @param  voltage_mv：输出广播电压上限，mV；PPS 时输出该 APDO 的电压上限；空指针不输出。
 * @param  current_ma：输出广播电流上限，mA；空指针不输出。
 * @retval 1=该档有成功写入的缓存且值有效；0=位置无效/该档未写入/PPS 未启用。
 * @note   返回的是"我们写入芯片的广播上限（CAP）"，不是手机实际请求（REQ）；
 *         协议约束 REQ ≤ CAP，两者对照可快速判断电流异常来自宣告还是来自手机。
 * @note   位置 0 视为无请求（不映射到 5V），避免把空闲态误判为 5V 广播。
 * @note   位置 6/7 返回的电压是 APDO 电压上限，其下限固定为 3.3V（由 Reg55 全局配置）。
 */
uint8_t PowerAllocator_GetAdvertisedCap(HY5334_Chip chip, uint8_t pdo_position,
                                        uint32_t *voltage_mv, uint32_t *current_ma)
{
  uint8_t pdo;

  /* 入参基本校验：芯片越界，或两个输出指针全空（无意义调用）时直接判定无效。 */
  if ((chip >= HY5334_CHIP_COUNT) ||
      ((voltage_mv == 0) && (current_ma == 0)))
  {
    return 0U;
  }

  /* RegCB 为手册 1 基编号（PDO1~PDO7）：1=5V，2=9V，3=12V，4=15V，5=20V；
     缓存数组中 5V 存于下标 0，其余位置号与下标一致；0=无请求、越界值不映射。 */
  if (pdo_position == 1U)
  {
    pdo = 0U; /* 5V */
  }
  else if ((pdo_position >= 2U) && (pdo_position <= 5U))
  {
    pdo = pdo_position; /* 9/12/15/20V */
  }
  else if ((pdo_position == 6U) || (pdo_position == 7U))
  {
    pdo = pdo_position; /* PPS APDO6 / APDO7；电压字段存的是上限，valid=0 表示该路被禁用。 */
  }
  else
  {
    return 0U; /* 0=无请求，或越界。 */
  }

  if (s_advertised_valid[chip][pdo] == 0U) /* 该档从未成功写入，缓存不可信。 */
  {
    if (voltage_mv != 0) { *voltage_mv = 0U; }
    if (current_ma != 0) { *current_ma = 0U; }
    return 0U;
  }

  /* 仅在 valid 时输出，保证 CAP 与芯片实际广播一致（写失败不会污染缓存）。 */
  if (voltage_mv != 0) { *voltage_mv = s_advertised_voltage_mv[chip][pdo]; }
  if (current_ma != 0) { *current_ma = s_advertised_current_ma[chip][pdo]; }
  return 1U;
}
