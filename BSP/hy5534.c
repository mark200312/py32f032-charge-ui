#include "main.h"

/* 输出电压校准偏移，单位 mV，默认 0 与手册换算完全一致。
 * 手册只有电流零点偏移 Reg5D，没有电压校准寄存器；芯片 RegB1/B2 的 50mV/LSB
 * 是板端 VBUS 采样值，与负载端测试仪之间可能存在线损或芯片 ADC 固定偏差。
 * 例如板端显示 9.50V、负载端测试仪 9.28V，填 -200 即可让显示对齐 9.3V；
 * 该偏移在换算 voltage_mv 时一次生效，power_mw 与全部下游显示同步使用校准值。 */
#define HY5334_VOLTAGE_CAL_MV       0

/* 两颗芯片在各自独立总线上的 7 位 I2C 从机地址。 */
#define HY5334_I2C_ADDRESS          0x2DU
/* 手册定义的测量校准、ADC、设备状态和协议状态寄存器地址。 */
#define HY5334_REG_CURRENT_OFFSET   0x5DU
#define HY5334_REG_DEVICE_STATUS    0x73U
#define HY5334_REG_ADC_CURRENT      0xB0U
#define HY5334_REG_PORT_STATUS      0xC1U
#define HY5334_REG_PROTOCOL_STATUS  0xC3U
#define HY5334_REG_PROTOCOL_DETAIL  0xC6U
#define HY5334_REG_PD_REQUEST       0xC7U
#define HY5334_REG_PD_POSITION      0xCBU
/* RegA0：I2C_PD 控制寄存器；bit6=pdo_resend 重发广播，bit1=硬复位，bit0=软fault。 */
#define HY5334_REG_PD_CONTROL       0xA0U
#define HY5334_PD_CTRL_PDO_RESEND   (1U << 6) /* 置1请求重发 Source_Capabilities，芯片发送后自动清零。 */
/* PDO6/PDO7 电流、类型寄存器及需要修改的位域掩码。 */
#define HY5334_REG_PDO6_CURRENT     0x3FU
#define HY5334_REG_PDO7_CURRENT     0x40U
#define HY5334_REG_PDO67_CUR_HIGH   0x47U
#define HY5334_REG_PDO_TYPE         0x72U
#define HY5334_REG_PDO6_VOLTAGE     0x45U /* PDO6 电压上限（PPS 时为 PPS 最高电压），100mV/LSB。 */
#define HY5334_REG_PDO7_VOLTAGE     0x46U /* PDO7 电压上限（PPS 时为 PPS 最高电压），100mV/LSB。 */
#define HY5334_PDO67_CUR_HIGH_MASK  0xF0U
#define HY5334_PDO_TYPE_MASK        0x3FU

/* PPS 相关寄存器与字段：Reg55 bit6 是两个 APDO 共用的电压下限选择位。 */
#define HY5334_REG_PPS_MIN          0x55U /* PPS 电压下限等配置寄存器。 */
#define HY5334_PPS_MIN_33V_MASK     0x40U /* bit6=1 表示 PPS 下限 3.3V；0 表示 5V。 */
/* Reg72[5:0]=pdo_type，0=FPDO/AVS，1=PPS。手册未给出逐位对应表，
   这里按 PDO2→bit0 … PDO7→bit5 的递增顺序实现；若上板实测 PPS 广播位置不符，
   只需调整下面两个宏，不需要改函数逻辑。 */
#define HY5334_PDO_TYPE_PDO6_BIT    (1U << 4) /* 假定 bit4 对应 PDO6。 */
#define HY5334_PDO_TYPE_PDO7_BIT    (1U << 5) /* 假定 bit5 对应 PDO7。 */
#define HY5334_PPS_CURRENT_STEP_MA  50U       /* APDO 电流字段固定 50mA/LSB。 */
#define HY5334_PPS_MIN_CURRENT_MA   500U      /* 低于 0.5A 的 APDO 没有实用价值，直接禁用。 */
#define HY5334_PPS_MAX_CURRENT_MA   5000U     /* PD3.0 PPS 单 APDO 电流上限 5A。 */
#define HY5334_PPS_MIN_VOLTAGE_MV   3300U     /* PPS 电压范围下限 3.3V。 */
#define HY5334_PPS_MAX_VOLTAGE_MV   21000U    /* PPS 电压范围上限 21V。 */

/* Reg31：QC/DPDM 协议功率配置寄存器，bit[5:0]=power_qc，bit[7:6] 保留不可破坏。 */
#define HY5334_REG_QC_POWER         0x31U
#define HY5334_QC_POWER_MASK        0x3FU /* 仅 bit5:0 是功率字段，读-改-写时保留高位。 */
#define HY5334_QC_POWER_STEP_MW     1024U /* 手册定义每 LSB 代表 1024mW，即 1.024W。 */
#define HY5334_QC_POWER_CODE_MIN    1U    /* 最小码值 1（约 1.024W）；0 视为关闭，业务不使用。 */
#define HY5334_QC_POWER_CODE_MAX    63U   /* 6 位字段最大码值 63，对应约 64.512W。 */

/* RegC1：dfp_lock[1:0] 非00表示C口仍处于HardReset、轻载或Attach等在线状态。 */
#define HY5334_PORT_C_STATE_MASK    0x03U
/* RegC1 bit2=USBA设备标志，bit5=USBA1设备标志；任一路有效均表示A口在线。 */
#define HY5334_PORT_A_ATTACH_MASK   0x24U

/* 一段连续可读寄存器的起始地址和长度，用于批量读取手册定义的寄存器。 */
typedef struct
{
  uint8_t first;  /* 连续区间的第一个寄存器地址。 */
  uint8_t length; /* 从 first 起连续读取的字节数。 */
} HY5334_RegisterRange;

/*
 * 手册列出的连续可读寄存器区间。
 * 例如 {0x16, 11} 表示一次从 0x16 开始读取 11 字节，即 0x16～0x20。
 * 地址空洞和手册未定义的地址不会被批量读取。
 */
static const HY5334_RegisterRange hy5334_readable_ranges[] =
{
  {0x16U, 11U},
  {0x31U, 1U},
  {0x37U, 1U},
  {0x3AU, 14U},
  {0x55U, 1U},
  {HY5334_REG_CURRENT_OFFSET, 1U},
  {0x72U, 2U},
  {0xA0U, 1U},
  {HY5334_REG_ADC_CURRENT, 3U},
  {HY5334_REG_PORT_STATUS, 1U},
  {HY5334_REG_PROTOCOL_STATUS, 1U},
  {HY5334_REG_PROTOCOL_DETAIL, 6U}
};

/* 两路 I2C 和 MP GPIO 全部初始化成功后置 1；未初始化时所有公开访问均会报错。 */
static uint8_t hy5334_initialized;
/* 由 EXTI 回调置位、由主循环原子取出的 MP 引脚事件。 */
static volatile uint8_t hy5334_pending_mp_events;

/*
 * @brief 检查芯片编号是否为本驱动支持的两颗器件之一。
 * @param chip 待检查的芯片编号。
 * @return 1=编号有效；0=编号无效。
 */
static uint8_t HY5334_IsValidChip(HY5334_Chip chip)
{
  return ((chip == HY5334_CHIP_1) || (chip == HY5334_CHIP_2));
}

/*
 * @brief 将芯片编号映射到对应的软件 I2C 总线。
 * @param chip 有效的芯片编号；调用前应先通过 HY5334_IsValidChip() 验证。
 * @return 芯片 1 对应 IIC_BUS_1，芯片 2 对应 IIC_BUS_2。
 */
static IIC_Bus HY5334_GetBus(HY5334_Chip chip)
{
  return (chip == HY5334_CHIP_1) ? IIC_BUS_1 : IIC_BUS_2;
}

/*
 * @brief 获取对应芯片的 MP 接入检测引脚。
 * @param chip 芯片编号。
 * @return 芯片 1 返回 PA2，芯片 2 返回 PA3。
 */
static uint16_t HY5334_GetMPPin(HY5334_Chip chip)
{
  return (chip == HY5334_CHIP_1) ? GPIO_PIN_2 : GPIO_PIN_3;
}

/*
 * @brief 读取 MP 硬件事件指示引脚，判断当前是否允许访问外部 I2C。
 * @param chip 芯片编号；其 MP 引脚必须已由 HY5334_Init() 配置。
 * @return 1=MP 高、存在插入事件且可访问 I2C；0=MP 低、禁止访问 I2C。
 * @note MP 无法区分 A/C/双口，具体端口必须继续读取 RegC1 状态字段。
 */
static uint8_t HY5334_IsAttached(HY5334_Chip chip)
{
  return (HAL_GPIO_ReadPin(GPIOA, HY5334_GetMPPin(chip)) == GPIO_PIN_SET);
}

/*
 * @brief 将底层软件 I2C 错误码转换为 HY5334 驱动错误码。
 * @param status IIC_Write()/IIC_WriteRead() 返回的状态。
 * @return 对应的 HY5334_STATUS_*；底层未知错误转换为 HY5334_STATUS_IIC_ERROR。
 */
static HY5334_Status HY5334_MapIICStatus(IIC_Status status)
{
  switch (status)
  {
    case IIC_STATUS_OK:
      return HY5334_STATUS_OK;
    case IIC_STATUS_NACK:
      return HY5334_STATUS_IIC_NACK;
    case IIC_STATUS_TIMEOUT:
      return HY5334_STATUS_IIC_TIMEOUT;
    case IIC_STATUS_INVALID_PARAM:
    default:
      return HY5334_STATUS_IIC_ERROR;
  }
}

/*
 * @brief 内部单寄存器读取函数。
 * @param chip 已验证且已接入的芯片编号。
 * @param reg 要读取的寄存器地址。
 * @param value 用于接收寄存器字节的输出指针。
 * @return I2C 读取结果转换后的 HY5334_STATUS_*。
 * @note 本函数不做初始化、MP 和空指针检查；仅供已完成参数检查的驱动函数调用。
 */
static HY5334_Status HY5334_ReadRegisterInternal(HY5334_Chip chip,
                                                  uint8_t reg,
                                                  uint8_t *value)
{
  IIC_Bus bus = HY5334_GetBus(chip);
  IIC_Status status = IIC_WriteRead(bus, HY5334_I2C_ADDRESS,
                                   &reg, 1U, value, 1U);
  return HY5334_MapIICStatus(status);
}

/*
 * @brief 内部单寄存器写入函数。
 * @param chip 已验证且已接入的芯片编号。
 * @param reg 要写入的寄存器地址。
 * @param value 要写入的 8 位寄存器内容。
 * @return I2C 写入结果转换后的 HY5334_STATUS_*。
 * @note 本函数本身不检查寄存器是否允许写；调用者必须先做写地址白名单检查。
 */
static HY5334_Status HY5334_WriteRegisterInternal(HY5334_Chip chip,
                                                   uint8_t reg,
                                                   uint8_t value)
{
  uint8_t payload[2];
  IIC_Status status;

  payload[0] = reg;
  payload[1] = value;
  status = IIC_Write(HY5334_GetBus(chip), HY5334_I2C_ADDRESS,
                     payload, sizeof(payload));
  return HY5334_MapIICStatus(status);
}

/*
 * @brief 初始化 MP1/MP2 引脚和共用的 EXTI2_3 中断。
 * @note 两路 I2C 初始化完成后，由 HY5334_Init() 调用。
 */
static void HY5334_MP_EXTI_Init(void)
{
  GPIO_InitTypeDef gpio_init = {0};

  HAL_NVIC_DisableIRQ(EXTI2_3_IRQn);
  __HAL_RCC_GPIOA_CLK_ENABLE();

  gpio_init.Pin = GPIO_PIN_2 | GPIO_PIN_3;
  gpio_init.Mode = GPIO_MODE_IT_RISING_FALLING;
  /* 未插入时 MP 输出为高阻，悬空会被耦合拉高导致误判插入并触发 I2C NACK；
   * 加内部下拉使空闲电平确定为 0，真实插入时芯片 MP 的推挽高电平远强于内部下拉。 */
  gpio_init.Pull = GPIO_PULLDOWN;
  gpio_init.Speed = GPIO_SPEED_FREQ_LOW;
  gpio_init.Alternate = 0U;
  HAL_GPIO_Init(GPIOA, &gpio_init);

  __HAL_GPIO_EXTI_CLEAR_IT(GPIO_PIN_2 | GPIO_PIN_3);
  HAL_NVIC_ClearPendingIRQ(EXTI2_3_IRQn);

  /* 上电时若设备已经接入，也投递一次事件，避免依赖后续边沿。 */
  if (HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_2) == GPIO_PIN_SET)
  {
    hy5334_pending_mp_events |= HY5334_MP_EVENT_1;
  }
  if (HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_3) == GPIO_PIN_SET)
  {
    hy5334_pending_mp_events |= HY5334_MP_EVENT_2;
  }

  HAL_NVIC_SetPriority(EXTI2_3_IRQn, 2U, 0U);
  HAL_NVIC_EnableIRQ(EXTI2_3_IRQn);
}

/*
 * @brief 初始化 HY5334 所需 GPIO 和两路软件 I2C 总线。
 * @return HY5334_STATUS_OK 表示初始化完成；若任一路 I2C 初始化失败则返回错误码。
 * @note 必须在 HAL_Init() 和系统时钟配置之后调用；成功后才能使用其他公开接口。
 *       本函数不会假设端口上已经接有设备，也不会主动读取芯片寄存器。
 */
HY5334_Status HY5334_Init(void)
{
  IIC_Status iic_status;

  hy5334_initialized = 0U;
  hy5334_pending_mp_events = 0U;
  HAL_NVIC_DisableIRQ(EXTI2_3_IRQn);

  iic_status = IIC_Init(IIC_BUS_1);
  if (iic_status != IIC_STATUS_OK)
  {
    /* 芯片 1 对应总线 1，初始化失败时不继续配置另一路和 EXTI。 */
    APP_LOG_ERROR("[HY1] IIC1 init failed, status=%u\r\n",
                  (unsigned int)iic_status);
    return HY5334_MapIICStatus(iic_status);
  }

  iic_status = IIC_Init(IIC_BUS_2);
  if (iic_status != IIC_STATUS_OK)
  {
    /* 芯片 2 对应总线 2，保留底层 NACK、超时或参数错误状态。 */
    APP_LOG_ERROR("[HY2] IIC2 init failed, status=%u\r\n",
                  (unsigned int)iic_status);
    return HY5334_MapIICStatus(iic_status);
  }

  hy5334_initialized = 1U;
  HY5334_MP_EXTI_Init();
  /* 打印上电时 MP 电平累积的初始事件掩码和 PA2/PA3 实时电平，便于与万用表核对。 */
  APP_LOG_INFO("[HY] init ok, initial_mp_mask=0x%02X PA2=%u PA3=%u\r\n",
               (unsigned int)hy5334_pending_mp_events,
               (unsigned int)(HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_2) == GPIO_PIN_SET),
               (unsigned int)(HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_3) == GPIO_PIN_SET));
  return HY5334_STATUS_OK;
}

/*
 * @brief 获取并清除外部中断积累的 MP 事件。
 * @return 当前待处理的事件位。
 */
uint8_t HY5334_GetAndClearMPEvents(void)
{
  uint32_t primask = __get_PRIMASK();
  uint8_t events;

  __disable_irq();
  events = hy5334_pending_mp_events;
  hy5334_pending_mp_events = 0U;
  __set_PRIMASK(primask);

  return events;
}

/*
 * @brief 统一检测任意已配置芯片的端口在位状态。
 * @param chip 芯片编号；底层自动选择对应的 I2C 总线和 MP 引脚。
 * @param state 输出检测状态，不能为 NULL；函数进入时先清零。
 * @return OK=Reg73和RegC1读取、解码成功；NOT_ATTACHED=MP低且未访问I2C；
 *         其他状态表示参数、初始化或I2C错误。
 * @note 固定先判断MP，MP为高才读取寄存器，避免无插入事件时访问芯片。
 * @note C口由RegC1[1:0]非00判定；A口由RegC1 bit2或bit5判定。
 * @note MP 本身不区分端口；NONE、C、A、A+C 统一由 state->port_attach 表示。
 * @note 新增芯片只需扩展底层总线和 MP 映射，上层检测流程无需改变。
 */
HY5334_Status HY5334_ReadPortState(HY5334_Chip chip, HY5334_PortState *state)
{
  HY5334_Status status;

  if (state == NULL)
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  memset(state, 0, sizeof(*state));

  if (!HY5334_IsValidChip(chip))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }

  /* MP 低时没有有效插入事件，按手册要求禁止进行外部 I2C 通信。 */
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }
  state->mp_attached = 1U;

  /* 保留Reg73原始值用于诊断，但手册状态表中的实际端口在线字段位于RegC1。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_DEVICE_STATUS,
                                       &state->device_status_reg);
  if (status != HY5334_STATUS_OK)
  {
    APP_LOG_ERROR("[HY%u] REG73 read failed, status=%u MP(PA%u)=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status,
                  (unsigned int)(chip + 2),
                  (unsigned int)(HAL_GPIO_ReadPin(GPIOA, HY5334_GetMPPin(chip)) ==
                                 GPIO_PIN_SET));
    return status;
  }

  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PORT_STATUS,
                                       &state->port_status_reg);
  if (status != HY5334_STATUS_OK)
  {
    APP_LOG_ERROR("[HY%u] REGC1 read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }

  /* dfp_lock的HardReset和轻载仍属于在线过程，只有00才表示C口无设备。 */
  if ((state->port_status_reg & HY5334_PORT_C_STATE_MASK) != 0U)
  {
    state->port_attach |= HY5334_DEVICE_PORT_C_MASK;
  }
  /* USBA与USBA1任一设备标志有效都表示A口在线，由上层映射到实际A1接口。 */
  if ((state->port_status_reg & HY5334_PORT_A_ATTACH_MASK) != 0U)
  {
    state->port_attach |= HY5334_DEVICE_PORT_A_MASK;
  }
  state->valid = 1U;
  return HY5334_STATUS_OK;
}

/*
 * @brief HAL GPIO EXTI 回调；只记录事件，不在中断中访问 I2C。
 * @param GPIO_Pin 触发中断的引脚位。
 */
void HAL_GPIO_EXTI_Callback(uint16_t GPIO_Pin)
{
  if ((GPIO_Pin & GPIO_PIN_2) != 0U)
  {
    hy5334_pending_mp_events |= HY5334_MP_EVENT_1;
  }
  if ((GPIO_Pin & GPIO_PIN_3) != 0U)
  {
    hy5334_pending_mp_events |= HY5334_MP_EVENT_2;
  }
}

/*
 * @brief 通过指定芯片对应的 I2C 总线读取一个寄存器原始值。
 * @param chip 目标芯片编号。
 * @param reg 目标寄存器地址；调用者负责确认该地址可读。
 * @param value 寄存器值输出指针，不能为 NULL。
 * @return 成功、未初始化、MP 未接入或 I2C 失败状态。
 * @note 此通用接口不限制读取地址。不要读取手册未定义或具有读取副作用的地址。
 */
HY5334_Status HY5334_ReadRegister(HY5334_Chip chip, uint8_t reg,
                                  uint8_t *value)
{
  if (!HY5334_IsValidChip(chip) || (value == NULL))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  return HY5334_ReadRegisterInternal(chip, reg, value);
}

/*
 * @brief 兼容旧版名称的配置寄存器写接口。
 * @param chip 目标芯片编号。
 * @param reg 允许 0x37、PDO 配置区 0x3A～0x47 或 PDO 类型寄存器 0x72。
 * @param value 要写入的寄存器内容。
 * @return 与 HY5334_WriteRegister() 相同。
 * @note 新业务代码建议直接调用 HY5334_WriteRegister() 或专用限功率接口。
 */
HY5334_Status HY5334_WriteConfigRegister(HY5334_Chip chip, uint8_t reg,
                                         uint8_t value)
{
  return HY5334_WriteRegister(chip, reg, value);
}

/*
 * @brief 向手册允许配置的寄存器写入一个字节。
 * @param chip 目标芯片编号。
 * @param reg 只接受 0x31、0x37、PDO 配置区 0x3A～0x47、PPS 下限 0x55、
 *            PDO 类型 0x72 或 PD 控制寄存器 0xA0。
 * @param value 要写入的原始寄存器值；调用者需按手册编码字段。
 * @return 写入成功或对应的参数、初始化、接入、I2C 错误状态。
 * @note 对其他寄存器的写入会在触发 I2C 之前拒绝，防止误写状态寄存器。
 *       修改寄存器中的单个位域时，请先读回旧值并掩码合并，保留无关位。
 */
HY5334_Status HY5334_WriteRegister(HY5334_Chip chip, uint8_t reg,
                                   uint8_t value)
{
  if (!HY5334_IsValidChip(chip) ||
      ((reg != 0x37U) && (reg != HY5334_REG_QC_POWER) &&
       (reg != HY5334_REG_PPS_MIN) && (reg != HY5334_REG_PDO_TYPE) &&
       (reg != HY5334_REG_PD_CONTROL) &&
       ((reg < 0x3AU) || (reg > HY5334_REG_PDO67_CUR_HIGH))))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  return HY5334_WriteRegisterInternal(chip, reg, value);
}

/*
 * @brief 请求芯片重新广播当前 PDO 能力（RegA0 bit6 pdo_resend）。
 * @param chip 目标芯片编号。
 * @return OK=重发位已写入；其他=参数、未初始化、未接入或 I2C 错误。
 * @note  bit6 只触发 Source_Capabilities 重发，不会拉低 VBUS，因此不会断充；
 *        芯片发送完成后该位自动清零，MCU 无需再清除。
 * @note  必须在同类 PDO/APDO 寄存器全部写完后调用，否则手机可能收到不完整广播。
 * @note  无设备接入时返回 NOT_ATTACHED，调用方按"无需重发"处理，不应视为故障。
 * @warning 禁止在中断中调用；本函数包含 1 次读和 1 次写 I2C 事务。
 */
HY5334_Status HY5334_RequestPdoResend(HY5334_Chip chip)
{
  HY5334_Status status;
  uint8_t reg_value;

  if (!HY5334_IsValidChip(chip))
  {
    return HY5334_STATUS_INVALID_PARAM; /* 芯片编号越界，直接拒绝。 */
  }
  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED; /* 驱动尚未初始化，禁止访问 I2C。 */
  }
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED; /* 无设备接入时没有 Sink 可通知，直接返回。 */
  }

  /* 先读回 RegA0：bit1/bit0 分别控制硬复位和软 fault，不能误置位。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PD_CONTROL, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status; /* 读取失败时不写回，避免用未知值覆盖控制寄存器。 */
  }
  /* 只置 bit6 请求重发广播，保留其余控制位原值。 */
  reg_value = (uint8_t)(reg_value | HY5334_PD_CTRL_PDO_RESEND);
  return HY5334_WriteRegister(chip, HY5334_REG_PD_CONTROL, reg_value);
}

/*
 * @brief 关闭 PDO2～PDO7 的 PPS 类型，并将 PDO6/PDO7 广播电流清零。
 * @param chip 目标芯片编号。
 * @return 全部寄存器操作成功返回 HY5334_STATUS_OK，否则返回首个错误。
 * @note 先清除 PDO6/PDO7 的 10 位电流，再清除 Reg72[5:0]，避免配置过程中
 *       将仍带旧电流的 PDO6/PDO7 临时转换为固定 PDO；Reg47 和 Reg72 的保留位不变。
 * @note 该函数只修改后续广播能力，不主动重新协商当前 PD 合约；零电流 PDO
 *       是否从 Source Capabilities 列表中省略由芯片协议栈决定，需用功率计实测。
 * @warning 必须在 MP 拉高后的 150ms 内调用，且不能在 ISR 中执行。
 */
HY5334_Status HY5334_DisablePps(HY5334_Chip chip)
{
  HY5334_Status status;
  uint8_t reg_value;

  /* 先将 PDO6 电流低 8 位清零，开始关闭出厂 PPS 的电流能力。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO6_CURRENT, 0U);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 再将 PDO7 电流低 8 位清零，禁止其继续按原 PPS 电流广播。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO7_CURRENT, 0U);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 读取 PDO6/PDO7 电流高位所在寄存器，保留低 4 位保留字段。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PDO67_CUR_HIGH,
                                       &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  /* 清除 bit7:4，确保 PDO6/PDO7 的 10 位电流配置都等于零。 */
  reg_value = (uint8_t)(reg_value & (uint8_t)~HY5334_PDO67_CUR_HIGH_MASK);
  /* 写回 PDO6/PDO7 电流高位，避免只清低 8 位后仍残留非零电流。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO67_CUR_HIGH, reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 读取 PDO 类型寄存器，保留 bit7:6 的手册保留字段。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PDO_TYPE, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  /* 清除 pdo_type[5:0]，使 PDO2～PDO7 全部不再声明为 PPS。 */
  reg_value = (uint8_t)(reg_value & (uint8_t)~HY5334_PDO_TYPE_MASK);
  /* 写回 PDO 类型；后续固定 PDO2～PDO5 因而采用手册规定的 10mA/LSB。 */
  return HY5334_WriteRegister(chip, HY5334_REG_PDO_TYPE, reg_value);
}

/*
 * @brief 配置 PDO6/PDO7 两个 PPS APDO，两路共用 3.3V 电压下限。
 * @param chip 要配置的芯片编号。
 * @param pdo6_max_mv PDO6 的 PPS 电压上限，mV；范围 3300～21000，按 100mV 向下取整。
 * @param pdo6_current_ma PDO6 的 PPS 电流上限，mA；0=禁用该 APDO，否则 500～5000。
 * @param pdo7_max_mv PDO7 的 PPS 电压上限，mV；范围 3300～21000，按 100mV 向下取整。
 * @param pdo7_current_ma PDO7 的 PPS 电流上限，mA；0=禁用该 APDO，否则 500～5000。
 * @return HY5334_STATUS_OK 表示全部写入成功；参数、接入或 I2C 错误返回对应状态。
 * @note 两路都启用时要求 pdo6_max_mv <= pdo7_max_mv，保证 PPS APDO 按最大电压升序广播。
 * @note 电流按 50mA 向下取整，保证任何请求电压都不超过上层给出的功率预算。
 * @note 写顺序：先清 Reg72 类型位 → 电压上限 → 电流高位/低位 → Reg55 下限 → 最后置类型位；
 *       避免配置过程中芯片广播出不完整的 APDO。
 * @note 本函数只修改 Reg45/46、Reg3F/40、Reg47[7:4]、Reg55[6]、Reg72[5:4]，
 *       不改变固定 PDO2～PDO5，也不主动重新协商已建立的 PD 合约。
 * @warning 必须在 MP 拉高后的 150ms 内调用，禁止在中断中执行。
 */
HY5334_Status HY5334_ConfigPps(HY5334_Chip chip,
                               uint16_t pdo6_max_mv, uint16_t pdo6_current_ma,
                               uint16_t pdo7_max_mv, uint16_t pdo7_current_ma)
{
  uint8_t voltage6_code = 0U;    /* PDO6 电压上限码值，100mV/LSB。 */
  uint8_t voltage7_code = 0U;    /* PDO7 电压上限码值，100mV/LSB。 */
  uint16_t current6_code = 0U;   /* PDO6 电流码值，50mA/LSB。 */
  uint16_t current7_code = 0U;   /* PDO7 电流码值，50mA/LSB。 */
  uint8_t type_set = 0U;         /* 需要在 Reg72 中置 1 的类型位集合。 */
  uint8_t type_value = 0U;       /* 第1步清位后的 Reg72 原值，最后一步在此基础上置位。 */
  uint8_t reg_value;             /* 读-改-写寄存器时的临时值。 */
  HY5334_Status status;          /* 每步 I2C 操作的返回码。 */

  if (!HY5334_IsValidChip(chip)) /* 芯片编号必须有效。 */
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U) /* 驱动未初始化时禁止访问硬件。 */
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U) /* MP 为低表示无插入事件，禁止 I2C。 */
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  /* PDO6：电流为 0 表示禁用；否则校验电压和电流范围。 */
  if (pdo6_current_ma != 0U)
  {
    if ((pdo6_max_mv < HY5334_PPS_MIN_VOLTAGE_MV) ||
        (pdo6_max_mv > HY5334_PPS_MAX_VOLTAGE_MV) ||
        (pdo6_current_ma < HY5334_PPS_MIN_CURRENT_MA) ||
        (pdo6_current_ma > HY5334_PPS_MAX_CURRENT_MA))
    {
      return HY5334_STATUS_RANGE; /* 超出 PPS 字段允许范围。 */
    }
    /* 电压按 100mV 向下取整，电流按 50mA 向下取整，取整方向保证不超预算。 */
    voltage6_code = (uint8_t)(pdo6_max_mv / 100U);
    current6_code = (uint16_t)(pdo6_current_ma / HY5334_PPS_CURRENT_STEP_MA);
    type_set |= HY5334_PDO_TYPE_PDO6_BIT; /* 记录需要在 Reg72 中置位的 PDO6 类型位。 */
  }

  /* PDO7：规则与 PDO6 相同，0mA 表示禁用。 */
  if (pdo7_current_ma != 0U)
  {
    if ((pdo7_max_mv < HY5334_PPS_MIN_VOLTAGE_MV) ||
        (pdo7_max_mv > HY5334_PPS_MAX_VOLTAGE_MV) ||
        (pdo7_current_ma < HY5334_PPS_MIN_CURRENT_MA) ||
        (pdo7_current_ma > HY5334_PPS_MAX_CURRENT_MA))
    {
      return HY5334_STATUS_RANGE; /* 超出 PPS 字段允许范围。 */
    }
    voltage7_code = (uint8_t)(pdo7_max_mv / 100U);
    current7_code = (uint16_t)(pdo7_current_ma / HY5334_PPS_CURRENT_STEP_MA);
    type_set |= HY5334_PDO_TYPE_PDO7_BIT;
  }

  /* 两个 APDO 同时启用时，PD 规范要求按最大电压升序广播，否则手机会解析异常。 */
  if ((type_set == (HY5334_PDO_TYPE_PDO6_BIT | HY5334_PDO_TYPE_PDO7_BIT)) &&
      (pdo6_max_mv > pdo7_max_mv))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }

  /* 第1步：先清掉 PDO6/PDO7 的类型位，配置期间这两条不会以 PPS 形式对外广播。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PDO_TYPE, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  reg_value = (uint8_t)(reg_value &
                        (uint8_t)~(HY5334_PDO_TYPE_PDO6_BIT | HY5334_PDO_TYPE_PDO7_BIT));
  type_value = reg_value; /* 保存清位后的 Reg72，供最后一步置位时复用，避免重复读取。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO_TYPE, reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 第2步：写入两路上限电压（未启用的 APDO 保持原电压不动）。 */
  if ((type_set & HY5334_PDO_TYPE_PDO6_BIT) != 0U)
  {
    status = HY5334_WriteRegister(chip, HY5334_REG_PDO6_VOLTAGE, voltage6_code);
    if (status != HY5334_STATUS_OK)
    {
      return status;
    }
  }
  if ((type_set & HY5334_PDO_TYPE_PDO7_BIT) != 0U)
  {
    status = HY5334_WriteRegister(chip, HY5334_REG_PDO7_VOLTAGE, voltage7_code);
    if (status != HY5334_STATUS_OK)
    {
      return status;
    }
  }

  /* 第3步：读-改-写 Reg47，只更新 PDO6/PDO7 的电流高 2 位，保留低 4 位。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PDO67_CUR_HIGH, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  reg_value = (uint8_t)(reg_value & 0x0FU); /* 清零原 PDO6/PDO7 高位，保留低 4 位。 */
  reg_value |= (uint8_t)(((current6_code >> 8) & 0x03U) << 6); /* PDO6 高位 → bit7:6。 */
  reg_value |= (uint8_t)(((current7_code >> 8) & 0x03U) << 4); /* PDO7 高位 → bit5:4。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO67_CUR_HIGH, reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 第4步：写入两路电流低 8 位；禁用时写 0，确保不会残留旧电流。 */
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO6_CURRENT,
                                (uint8_t)(current6_code & 0xFFU));
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  status = HY5334_WriteRegister(chip, HY5334_REG_PDO7_CURRENT,
                                (uint8_t)(current7_code & 0xFFU));
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 第5步：只要有 APDO 启用，就把 PPS 下限设为 3.3V；无 APDO 时保持原下限不变。 */
  if (type_set != 0U)
  {
    status = HY5334_ReadRegisterInternal(chip, HY5334_REG_PPS_MIN, &reg_value);
    if (status != HY5334_STATUS_OK)
    {
      return status;
    }
    reg_value = (uint8_t)(reg_value | HY5334_PPS_MIN_33V_MASK); /* 只置 bit6，保留其他位。 */
    status = HY5334_WriteRegister(chip, HY5334_REG_PPS_MIN, reg_value);
    if (status != HY5334_STATUS_OK)
    {
      return status;
    }
  }

  /* 第6步：最后置类型位，前五步已就绪，芯片此时看到的 APDO 参数才完整。 */
  return HY5334_WriteRegister(chip, HY5334_REG_PDO_TYPE,
                              (uint8_t)(type_value | type_set));
}

/*
 * @brief 检查寄存器快照中指定地址的有效标记。
 * @param map HY5334_ReadAllRegisters() 输出的快照指针。
 * @param reg 需要检查的寄存器地址，范围 0x00～0xFF。
 * @return 1=该寄存器读取成功；0=map 为空或该地址没有有效数据。
 * @note 对无效位图返回 0 时不得使用 map->value[reg] 作为芯片实际值。
 */
uint8_t HY5334_IsRegisterValid(const HY5334_RegisterMap *map, uint8_t reg)
{
  if (map == NULL)
  {
    return 0U;
  }
  return (uint8_t)((map->valid[reg >> 3] & (uint8_t)(1U << (reg & 0x07U))) != 0U);
}

/*
 * @brief 批量读取寄存器手册列出的所有可读寄存器。
 * @param chip 目标芯片编号。
 * @param map 输出寄存器值和有效位图的结构体指针，不能为 NULL。
 * @return 全部区间读取成功返回 OK；首个 I2C 错误发生时停止并返回错误码。
 * @note 开始时会清空整个 map。每成功读取一个连续区间，就设置该区间的有效位；
 *       因此发生错误时，之前读到的数据仍可通过 HY5334_IsRegisterValid() 单独使用。
 * @note 采用连续读区间减少 I2C 事务数量，但只覆盖手册明示的可读寄存器；
 *       地址空洞、未定义地址及只写地址不会被触碰。
 */
HY5334_Status HY5334_ReadAllRegisters(HY5334_Chip chip,
                                      HY5334_RegisterMap *map)
{
  uint32_t i;
  HY5334_Status status;
  IIC_Status iic_status;
  uint8_t reg;
  const HY5334_RegisterRange *range;

  if ((map == NULL) || !HY5334_IsValidChip(chip))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  memset(map, 0, sizeof(*map));

  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  for (i = 0U;
       i < (sizeof(hy5334_readable_ranges) / sizeof(hy5334_readable_ranges[0]));
       i++)
  {
    range = &hy5334_readable_ranges[i];
    reg = range->first;
    iic_status = IIC_WriteRead(HY5334_GetBus(chip), HY5334_I2C_ADDRESS,
                               &reg, 1U, &map->value[range->first],
                               range->length);
    status = HY5334_MapIICStatus(iic_status);
    if (status != HY5334_STATUS_OK)
    {
      /* 批量读取失败时输出区间首地址，已读有效位仍按原逻辑保留。 */
      APP_LOG_ERROR("[HY%u] range read failed, reg=0x%02X len=%u status=%u\r\n",
                    (unsigned int)(chip + 1), (unsigned int)range->first,
                    (unsigned int)range->length, (unsigned int)status);
      return status;
    }
    while (reg < (uint8_t)(range->first + range->length))
    {
      map->valid[reg >> 3] |= (uint8_t)(1U << (reg & 0x07U));
      reg++;
    }
  }

  return HY5334_STATUS_OK;
}

/*
 * @brief 设置 Reg37 中指定模式对应的 PD 5V PDO0 电流档位。
 * @param chip 要设置的芯片编号。
 * @param mode 输出组合模式，决定 Reg37 中要更新的电流配置字段。
 * @param max_current_ma 目标电流，必须与手册列出的离散档位完全一致。
 * @return 配置写入结果；不支持的档位返回 HY5334_STATUS_RANGE。
 * @note 单口模式使用 Reg37[3:1]，档位为 1.5/2.0/2.4/3.0/3.5/4.0/4.5/5.0A；
 *       混合端口使用 Reg37[5:4]，混合芯片使用 Reg37[7:6]，两者仅支持前四档。
 *       函数先读取 Reg37 保留其他位，再写回更新后的字节。
 * @warning 请在 MP 拉高后的 150ms 内调用，并确保模式和总功率预算符合产品实际连接方式。
 */
HY5334_Status HY5334_Set5VCurrentLimit(HY5334_Chip chip,
                                       HY5334_OutputMode mode,
                                       uint16_t max_current_ma)
{
  static const uint16_t current_levels_ma[] =
  {
    1500U, 2000U, 2400U, 3000U, 3500U, 4000U, 4500U, 5000U
  };
  uint8_t value;
  uint8_t setting;
  uint8_t field_mask;
  uint8_t field_shift;
  uint8_t level;
  uint32_t i;
  HY5334_Status status;

  if (!HY5334_IsValidChip(chip) ||
      ((mode != HY5334_OUTPUT_SINGLE_PORT) &&
       (mode != HY5334_OUTPUT_MIXED_PORT) &&
       (mode != HY5334_OUTPUT_MIXED_CHIP)))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U)
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U)
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  field_shift = 0U;
  if (mode == HY5334_OUTPUT_SINGLE_PORT)
  {
    field_mask = 0x0EU;
  }
  else
  {
    field_mask = (mode == HY5334_OUTPUT_MIXED_PORT) ? 0x30U : 0xC0U;
    field_shift = (mode == HY5334_OUTPUT_MIXED_PORT) ? 4U : 6U;
  }

  level = 0xFFU;
  for (i = 0U; i < (sizeof(current_levels_ma) / sizeof(current_levels_ma[0]));
       i++)
  {
    if (current_levels_ma[i] == max_current_ma)
    {
      if ((mode == HY5334_OUTPUT_SINGLE_PORT) || (i < 4U))
      {
        level = (uint8_t)i;
      }
      break;
    }
  }
  if (level == 0xFFU)
  {
    return HY5334_STATUS_RANGE;
  }

  /* 按单口/混合端口/混合芯片选择对应字段，保留其余配置位。 */
  status = HY5334_ReadRegisterInternal(chip, 0x37U, &value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  if (mode == HY5334_OUTPUT_SINGLE_PORT)
  {
    field_shift = 1U;
  }
  setting = (uint8_t)((value & (uint8_t)~field_mask) |
                      (uint8_t)(level << field_shift));
  return HY5334_WriteRegister(chip, 0x37U, setting);
}

/*
 * @brief 把 5V PDO0 功率上限转换成芯片支持的离散电流档位并写入。
 * @param chip 要配置的芯片编号。
 * @param mode 输出组合模式，决定允许选择的最大电流档位。
 * @param max_power_mw 目标功率上限，单位 mW；必须足以达到该模式的最小电流档。
 * @return HY5334_STATUS_OK 表示选档和写寄存器成功；输入不合法或功率低于最小档时返回错误。
 * @note 先按 I=P/V、V=5V 计算最大允许电流，再选不超过该电流的最大可用档位。
 *       单口最大可选 5A；混合端口和混合芯片最大可选 3A。
 * @warning 最终值是芯片支持的离散档位，实际限制可能低于请求功率，不会向上超出上限。
 */
HY5334_Status HY5334_Set5VPowerLimit(HY5334_Chip chip,
                                     HY5334_OutputMode mode,
                                     uint32_t max_power_mw,
                                     uint32_t *written_current_ma)
{
  /* 5V PDO0 不支持连续电流，只能选芯片预定义的离散档位（单位 mA）。
     从小到大排列：1.5A / 2A / 2.4A / 3A / 3.5A / 4A / 4.5A / 5A。 */
  static const uint16_t current_levels_ma[] =
  {
    1500U, 2000U, 2400U, 3000U, 3500U, 4000U, 4500U, 5000U
  };
  uint32_t level_count;              /* 本次允许选用的档位数量：单口8档，混合口4档。 */
  uint32_t i;                        /* 遍历档位的循环下标。 */
  uint16_t selected_current_ma = 0U; /* 最终选中的电流档（mA），初始0表示尚未选中。 */
  uint64_t max_current_ma;           /* 由功率预算反算出的电流上限（mA），用64位防溢出。 */
  HY5334_Status status;              /* 底层写寄存器的返回码；仅 OK 时才回填出参。 */

  /* 入参校验：输出模式必须是三种合法值之一，否则拒绝配置。 */
  if ((mode != HY5334_OUTPUT_SINGLE_PORT) &&
      (mode != HY5334_OUTPUT_MIXED_PORT) &&
      (mode != HY5334_OUTPUT_MIXED_CHIP))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (max_power_mw == 0U) /* 功率预算为0时无法选档，直接报错。 */
  {
    return HY5334_STATUS_RANGE;
  }

  /* 【核心计算】5V 档电压固定为 5000mV，由功率反算最大允许电流。
     公式：I(mA) = P(mW) × 1000 / V(mV)，这里 V = 5000mV。
     例：P=65000mW → I = 65000×1000/5000 = 13000mA（远超5A，后续会被离散档钳到5A）。
     用 uint64 中间量避免 max_power_mw×1000 在 32 位乘法下溢出。 */
  max_current_ma = ((uint64_t)max_power_mw * 1000ULL) / 5000ULL;
  /* 单口模式可用全部8档（最高5A）；混合端口/混合芯片因输出总线共享，
     只允许前4档（最高3A），防止单路抽电流过大影响另一路。 */
  level_count = (mode == HY5334_OUTPUT_SINGLE_PORT) ? 8U : 4U;
  /* 从小到大遍历档位：凡是 ≤ 电流上限的都记录，循环结束后留下的就是
     "不超过功率预算的最大离散电流档"（向下取整到芯片支持的档位）。 */
  for (i = 0U; i < level_count; i++)
  {
    if ((uint64_t)current_levels_ma[i] <= max_current_ma) /* 该档电流未超计算上限 → 候选。 */
    {
      selected_current_ma = current_levels_ma[i]; /* 覆盖式更新，最后留下最大可用档。 */
    }
  }
  if (selected_current_ma == 0U) /* 仍为0 → 功率太小，连最小档1.5A都达不到（P < 7.5W）。 */
  {
    return HY5334_STATUS_RANGE;
  }

  /* 把选中的离散电流档交给底层，写入 Reg37（5V PDO0 电流配置寄存器）。 */
  status = HY5334_Set5VCurrentLimit(chip, mode, selected_current_ma);
  if ((status == HY5334_STATUS_OK) && (written_current_ma != 0))
  {
    *written_current_ma = (uint32_t)selected_current_ma; /* 实际广播的 5V 电流上限。 */
  }
  return status;
}

/*
 * @brief 依据功率上限配置 PDO2～PDO5 的 PDO 电压和电流能力。
 * @param chip 要配置的芯片编号。
 * @param pdo PDO 编号，支持 PDO2、PDO3、PDO4、PDO5。
 * @param max_voltage_mv 目标 PDO 电压上限，按 100mV 向下取整，最大可表示 25.5V。
 * @param max_power_mw 目标 PDO 输出功率上限；用 P/V 计算电流后按步进向下取整。
 * @param current_step_ma 该 PDO 电流字段的 LSB；仅能传 10mA 或 50mA，按当前协议配置选择。
 * @return HY5334_STATUS_OK 表示配置完成；不合法参数返回 INVALID_PARAM，编码越界返回 RANGE。
 * @note PDO2～PDO5 电流低 8 位分别位于 Reg3B～Reg3E，高 2 位位于 Reg3A；
 *       对应电压字节分别位于 Reg41～Reg44。函数保留 Reg3A 中其他 PDO 的高位配置。
 * @note 更新顺序为：先将本 PDO 电流暂设为 0，更新电流高位和电压，再写入最终电流低位。
 *       这可降低配置过程中短暂使用旧电流上限的风险，但 I2C 失败仍可能造成部分更新。
 * @warning 必须在 MP 拉高后的 150ms 内完成 PDO 修改。该函数只修改广播能力，不会重新协商
 *          已经建立的 PD 合约；若要立刻改变当前输出，还需由协议控制流程触发重新协商。
 */
HY5334_Status HY5334_SetPdoPowerLimit(HY5334_Chip chip, uint8_t pdo,
                                      uint32_t max_voltage_mv,
                                      uint32_t max_power_mw,
                                      uint16_t current_step_ma,
                                      uint32_t *written_current_ma)
{
  uint8_t current_reg;       /* 本 PDO 电流低 8 位寄存器地址：PDO2→0x3B … PDO5→0x3E。 */
  uint8_t voltage_reg;       /* 本 PDO 电压寄存器地址：PDO2→0x41 … PDO5→0x44。 */
  uint8_t current_high_reg;  /* PDO2～PDO5 电流高 2 位共用寄存器，固定 0x3A。 */
  uint8_t current_high;      /* 本 PDO 电流码的高 2 位（bit9:8）。 */
  uint8_t current_low;       /* 本 PDO 电流码的低 8 位（bit7:0）。 */
  uint8_t voltage_value;     /* 写入电压寄存器的值，单位 100mV/bit（如 200 表示 20.0V）。 */
  uint8_t high_shift;        /* 本 PDO 高 2 位在 Reg3A 中的左移量。 */
  uint8_t high_mask;         /* 本 PDO 高 2 位在 Reg3A 中的位掩码，用于读-改-写时保留其他 PDO。 */
  uint8_t reg_value;         /* 读-改-写 Reg3A 时的临时寄存器值。 */
  uint32_t voltage_limit_mv; /* 向下取整到 100mV 后的实际电压（mV），用于电流计算。 */
  uint32_t current_limit_ma; /* 由功率算出的电流上限（mA），截断到 32 位。 */
  uint32_t current_code;     /* 最终写入寄存器的电流码 = 电流mA / 步进（向下取整），10 位宽。 */
  uint64_t requested_current_ma; /* 64 位中间量：P×1000/V，防 32 位乘法溢出。 */
  HY5334_Status status;      /* 每步 I2C 操作的返回码。 */

  /* 入参校验：芯片合法、pdo 必须是 2～5、电压/功率非0、电流步进只能是 10 或 50mA。 */
  if (!HY5334_IsValidChip(chip) || (pdo < 2U) || (pdo > 5U) ||
      (max_voltage_mv == 0U) || (max_power_mw == 0U) ||
      ((current_step_ma != 10U) && (current_step_ma != 50U)))
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U) /* 驱动未初始化，拒绝访问硬件。 */
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U) /* MP 未接入（无设备）时 I2C 不可用，直接返回。 */
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  /* 【电压计算】PDO2～PDO5 电压字段为 8 位、100mV/bit，因此先把请求电压向下取整到 100mV。
     例：max_voltage_mv=20000 → 20000/100×100=20000mV，无损失；
     若传入 20050 → 取整为 20000mV（丢弃不足 100mV 的零头）。 */
  voltage_limit_mv = (max_voltage_mv / 100U) * 100U;
  voltage_value = (uint8_t)(voltage_limit_mv / 100U); /* 换算成寄存器码：20000mV → 200。 */
  if ((voltage_limit_mv == 0U) || (voltage_limit_mv > 25500U) ||
      (voltage_value == 0U)) /* 8 位字段最大 255 → 25.5V；越界报错。 */
  {
    return HY5334_STATUS_RANGE;
  }

  /* 【电流计算】核心公式 I = P / V，注意单位：
     P 是 mW、V 是 mV，所以 I(mA) = P(mW) × 1000 / V(mV)。
     例：P=65000mW, V=20000mV → I = 65000×1000/20000 = 3250mA（即 3.25A）。
     用 uint64 算避免 P×1000 溢出（65000×1000=6.5e7，32 位尚可，但留足余量）。 */
  requested_current_ma = ((uint64_t)max_power_mw * 1000ULL) /
                         (uint64_t)voltage_limit_mv;
  /* 把 64 位结果安全截断到 32 位（理论上不会超，这里做防御性处理）。 */
  current_limit_ma = (requested_current_ma > 0xFFFFFFFFULL) ?
                     0xFFFFFFFFU : (uint32_t)requested_current_ma;
  /* 换算成寄存器电流码：除以步进（FPDO=10mA）。整数除法 = 向下取整，
     保证实际宣告电流绝不超过功率预算。例：3250mA / 10 = 325（码值）。 */
  current_code = current_limit_ma / current_step_ma;
  if ((current_code == 0U) || (current_code > 0x03FFU)) /* 电流字段 10 位，最大 0x3FF=1023；
                                                            10mA 步长下对应最大 10.23A。 */
  {
    return HY5334_STATUS_RANGE;
  }

  /* 【寄存器地址映射】PDO2～PDO5 各自的电流低8位 / 电压寄存器地址随 pdo 线性偏移。
     PDO2: cur=0x3B, volt=0x41 | PDO3: cur=0x3C, volt=0x42
     PDO4: cur=0x3D, volt=0x43 | PDO5: cur=0x3E, volt=0x44 */
  current_reg = (uint8_t)(0x3BU + (pdo - 2U));
  voltage_reg = (uint8_t)(0x41U + (pdo - 2U));
  current_high_reg = 0x3AU; /* PDO2～PDO5 的电流高 2 位都挤在 Reg3A 里。 */
  /* 计算本 PDO 高 2 位在 Reg3A 中的位置：
     PDO2→shift6(bit7:6)、PDO3→shift4(bit5:4)、PDO4→shift2(bit3:2)、PDO5→shift0(bit1:0)。
     位分配以 HY5334 手册为准，若实测不符需调整此处。 */
  high_shift = (uint8_t)((5U - pdo) * 2U);
  high_mask = (uint8_t)(0x03U << high_shift); /* 本 PDO 的 2 位掩码，读-改-写时清这两位。 */
  /* 把 10 位电流码拆成低 8 位 + 高 2 位，分别写两个寄存器。 */
  current_low = (uint8_t)current_code;                    /* bit7:0 → 写入 current_reg。 */
  current_high = (uint8_t)((current_code >> 8) & 0x03U);  /* bit9:8 → 写入 Reg3A 的对应位。 */

  /* 【写寄存器顺序】先把电流低8位临时清0，避免在更新电压/高位的过程中，
     芯片用"旧电流 + 新电压"临时广播出超出预算的功率。 */
  status = HY5334_WriteRegister(chip, current_reg, 0U);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 读-改-写 Reg3A：先读出当前值，清掉本 PDO 的 2 位，再填入新高 2 位，
     这样不会破坏其他三个 PDO 已经写好的高 2 位。 */
  status = HY5334_ReadRegisterInternal(chip, current_high_reg, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  reg_value = (uint8_t)((reg_value & (uint8_t)~high_mask) | /* 清除本 PDO 旧的高 2 位。 */
                        (uint8_t)(current_high << high_shift)); /* 写入本 PDO 新的高 2 位。 */
  status = HY5334_WriteRegister(chip, current_high_reg, reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }

  /* 写入本 PDO 的电压寄存器（100mV/bit）。 */
  status = HY5334_WriteRegister(chip, voltage_reg, voltage_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  /* 最后写回电流低 8 位，此时电压和高位都已就位，完整宣告生效。 */
  status = HY5334_WriteRegister(chip, current_reg, current_low);
  if ((status == HY5334_STATUS_OK) && (written_current_ma != 0))
  {
    /* 实际广播电流 = 电流码 × 步进（已向下取整），即 PDO 宣告的电流上限。 */
    *written_current_ma = (uint32_t)current_code * (uint32_t)current_step_ma;
  }
  return status;
}

/*
 * @brief 配置 Reg31 中的 QC/DPDM 协议功率上限（power_qc 字段）。
 * @param chip 要配置的芯片编号。
 * @param max_power_mw 目标功率上限，单位 mW；驱动换算成 1.024W/LSB 的 6 位码值。
 * @return HY5334_STATUS_OK 表示读-改-写成功；参数、初始化、接入或 I2C 错误返回对应状态。
 * @note 码值按四舍五入换算：code = (max_power_mw + 512) / 1024，再钳位到 1～63。
 *       例：22500mW → 22 码 ≈ 22.528W（21 码只有 21.504W，取 22 更贴近 22.5W 目标）。
 * @note 先读回 Reg31，仅替换 bit5:0，保留 bit7:6，避免破坏手册保留字段。
 * @note 手册明确该字段作用于 QC；FCP/SCP/AFC 是否同样受限需上板实测确认。
 * @warning 必须在 MP 拉高后调用，禁止在中断中执行；只改变后续协议广播能力，
 *          不会主动重新协商已经完成的快充合约。
 */
HY5334_Status HY5334_SetQcPowerLimit(HY5334_Chip chip, uint32_t max_power_mw)
{
  uint8_t reg_value;    /* 读-改-写 Reg31 时的寄存器临时值。 */
  uint8_t power_code;   /* 换算后的 6 位功率码值，单位 1.024W。 */
  HY5334_Status status; /* 底层 I2C 操作返回码。 */

  if (!HY5334_IsValidChip(chip)) /* 芯片编号必须有效。 */
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  if (hy5334_initialized == 0U) /* 驱动未初始化时禁止访问硬件。 */
  {
    return HY5334_STATUS_NOT_INITIALIZED;
  }
  if (HY5334_IsAttached(chip) == 0U) /* MP 为低表示无插入事件，禁止 I2C。 */
  {
    return HY5334_STATUS_NOT_ATTACHED;
  }

  /* 四舍五入换算：(mw + 半步) / 步进；uint32 最大值约 4.29e9，加 512 不会溢出。 */
  power_code = (uint8_t)((max_power_mw + (HY5334_QC_POWER_STEP_MW / 2U)) /
                         HY5334_QC_POWER_STEP_MW);
  if (power_code < HY5334_QC_POWER_CODE_MIN) /* 低于最小码值时钳到 1，避免关闭 QC 输出。 */
  {
    power_code = HY5334_QC_POWER_CODE_MIN;
  }
  if (power_code > HY5334_QC_POWER_CODE_MAX) /* 超过 6 位字段上限时钳到 63。 */
  {
    power_code = HY5334_QC_POWER_CODE_MAX;
  }

  /* 先读回 Reg31，保留 bit7:6 的手册保留位。 */
  status = HY5334_ReadRegisterInternal(chip, HY5334_REG_QC_POWER, &reg_value);
  if (status != HY5334_STATUS_OK)
  {
    return status;
  }
  /* 仅替换 bit5:0 的 power_qc 字段，其他位保持原值。 */
  reg_value = (uint8_t)((reg_value & (uint8_t)~HY5334_QC_POWER_MASK) |
                        power_code);
  return HY5334_WriteRegister(chip, HY5334_REG_QC_POWER, reg_value);
}

/*
 * @brief 读取并换算一颗芯片的实时测量值、设备状态和协议协商信息。
 * @param chip 要读取的芯片编号。
 * @param data 输出快照指针，不能为 NULL；函数开始时会清零。
 * @return HY5334_STATUS_OK 表示所有本函数依赖的寄存器均读取成功；
 *         其他状态表示参数、初始化、MP 接入或 I2C 错误。
 * @note 读取 RegB0～B2 和 Reg5D 计算电流/电压/功率，同时读取 Reg73、RegC1、
 *       RegC3、RegC6、RegC7～CB 获取设备、端口、协议和 PD 请求信息。
 * @note 输出电流按 max(ADC电流码 - Reg5D偏移, 0) * 20mA 计算；
 *       输出电压为 ADC电压码 * 50mV + HY5334_VOLTAGE_CAL_MV（默认 0），功率为 V * I / 1000。
 *       PD 请求电压和电流分别按 20mV/LSB 与 10mA/LSB 换算。
 * @note MP 只决定是否允许 I2C 通信；函数先复用 HY5334_ReadPortState() 完成
 *       MP 和 RegC1 状态检测，再读取其他数据，port_attach 用于区分 NONE、C、A、A+C。
 * @note 只有返回 OK 且 data->valid 为 1 时，整个快照才可用于业务判断；
 *       失败时数据结构保持清零或只包含 MP/已读端口状态，不应使用部分换算数据。
 */
HY5334_Status HY5334_ReadData(HY5334_Chip chip, HY5334_Data *data)
{
  HY5334_Data sample;
  HY5334_PortState port_state;
  IIC_Bus bus;
  IIC_Status iic_status;
  HY5334_Status status;
  uint8_t reg;
  uint8_t adc[3];
  uint8_t request[4];
  uint8_t current_offset;
  uint8_t port_status;
  uint8_t protocol_status;
  uint8_t protocol_detail;
  uint8_t position;
  uint16_t requested_voltage_raw;
  uint16_t requested_current_raw;
  uint16_t corrected_current_raw;

  if (data == NULL)
  {
    return HY5334_STATUS_INVALID_PARAM;
  }
  memset(data, 0, sizeof(*data));

  /* 完整数据读取与独立端口检测共用同一套 MP -> Reg73 判断流程。 */
  status = HY5334_ReadPortState(chip, &port_state);
  if (status != HY5334_STATUS_OK)
  {
    data->attached = port_state.mp_attached;
    data->device_status_reg = port_state.device_status_reg;
    data->port_attach = port_state.port_attach;
    return status;
  }

  memset(&sample, 0, sizeof(sample));
  sample.attached = port_state.mp_attached;
  sample.device_status_reg = port_state.device_status_reg;
  sample.port_attach = port_state.port_attach;
  bus = HY5334_GetBus(chip);

  /* 读取 ADC 电流、电压高 8 位和低 1 位。 */
  reg = HY5334_REG_ADC_CURRENT;
  iic_status = IIC_WriteRead(bus, HY5334_I2C_ADDRESS,
                             &reg, 1U, adc, sizeof(adc));
  status = HY5334_MapIICStatus(iic_status);
  if (status != HY5334_STATUS_OK)
  {
    sample.valid = 0U;
    *data = sample;
    /* ADC 原始码块读取失败，保留已确认的 Reg73 状态供上层诊断。 */
    APP_LOG_ERROR("[HY%u] REGB0-B2 read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }

  /* 手册规定实际电流为 ADC 读数减去 Reg5D 零点偏移。 */
  reg = HY5334_REG_CURRENT_OFFSET;
  status = HY5334_ReadRegisterInternal(chip, reg, &current_offset);
  if (status != HY5334_STATUS_OK)
  {
    *data = sample;
    /* 零点偏移缺失时不换算电流，明确记录 Reg5D 错误。 */
    APP_LOG_ERROR("[HY%u] REG5D read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }
  /* 端口状态已在统一入口读取，直接复用，避免同一快照重复访问RegC1。 */
  port_status = port_state.port_status_reg;
  reg = HY5334_REG_PROTOCOL_STATUS;
  status = HY5334_ReadRegisterInternal(chip, reg, &protocol_status);
  if (status != HY5334_STATUS_OK)
  {
    *data = sample;
    /* 协议状态寄存器读取失败时记录 RegC3。 */
    APP_LOG_ERROR("[HY%u] REGC3 read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }
  reg = HY5334_REG_PROTOCOL_DETAIL;
  status = HY5334_ReadRegisterInternal(chip, reg, &protocol_detail);
  if (status != HY5334_STATUS_OK)
  {
    *data = sample;
    /* 协议详情寄存器读取失败时记录 RegC6。 */
    APP_LOG_ERROR("[HY%u] REGC6 read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }
  /* C7～CA 分别为请求电压和请求电流的高、低字节。 */
  reg = HY5334_REG_PD_REQUEST;
  iic_status = IIC_WriteRead(bus, HY5334_I2C_ADDRESS,
                             &reg, 1U, request, sizeof(request));
  status = HY5334_MapIICStatus(iic_status);
  if (status != HY5334_STATUS_OK)
  {
    *data = sample;
    /* PD 请求块读取失败时记录 RegC7-CA，避免使用不完整请求值。 */
    APP_LOG_ERROR("[HY%u] REGC7-CA read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }
  reg = HY5334_REG_PD_POSITION;
  status = HY5334_ReadRegisterInternal(chip, reg, &position);
  if (status != HY5334_STATUS_OK)
  {
    *data = sample;
    /* PDO 位置读取失败时记录 RegCB，其他已读字段仍保留在快照中。 */
    APP_LOG_ERROR("[HY%u] REGCB read failed, status=%u\r\n",
                  (unsigned int)(chip + 1), (unsigned int)status);
    return status;
  }
  sample.adc_current_raw = (uint16_t)(((uint16_t)adc[0] << 1) |
                                      ((adc[2] >> 1) & 0x01U));
  sample.adc_voltage_raw = (uint16_t)(((uint16_t)adc[1] << 1) |
                                      (adc[2] & 0x01U));
  sample.current_offset_raw = current_offset;
  sample.port_status_reg = port_status;
  sample.protocol_status_reg = protocol_status;
  sample.protocol_detail_reg = protocol_detail;

  corrected_current_raw = (sample.adc_current_raw > current_offset) ?
                          (uint16_t)(sample.adc_current_raw - current_offset) :
                          0U;
  /* 手册换算：ADC_V(高8位<<1 | b2 bit0) × 50mV/LSB，再叠加标定偏移（默认 0）。 */
  {
    int32_t calibrated_mv = (int32_t)((uint32_t)sample.adc_voltage_raw * 50U) +
                            HY5334_VOLTAGE_CAL_MV;
    sample.voltage_mv = (calibrated_mv > 0) ? (uint32_t)calibrated_mv : 0U;
  }
  sample.current_ma = (uint32_t)corrected_current_raw * 20U;
  sample.power_mw = (sample.voltage_mv * sample.current_ma) / 1000U;

  requested_voltage_raw = (uint16_t)(((uint16_t)request[0] << 8) | request[1]);
  requested_current_raw = (uint16_t)(((uint16_t)request[2] << 8) | request[3]);
  sample.requested_voltage_mv = (uint32_t)requested_voltage_raw * 20U;
  sample.requested_current_ma = (uint32_t)requested_current_raw * 10U;
  sample.requested_position = position;
  sample.valid = 1U;
  *data = sample;

  /* 每次完整采样只打印一次原始 ADC 和校准偏移，换算值及协议由 main 输出。 */
  APP_LOG_INFO("[HY%u] ADC raw I=%u V=%u OFFSET=%u REG73=0x%02X\r\n",
               (unsigned int)(chip + 1), (unsigned int)sample.adc_current_raw,
               (unsigned int)sample.adc_voltage_raw, (unsigned int)current_offset,
               (unsigned int)sample.device_status_reg);
  return HY5334_STATUS_OK;
}

/*
 * @brief 将 RegC3 协议状态和 RegC6 协议细节解码为可显示、可打印的协议名称。
 * @param data 已完成读取的数据快照；函数只读，不访问 I2C。
 * @return 指向静态只读字符串的指针；无协议或参数为空时返回 "NONE"。
 * @note 多协议位同时置位时按 PD、UFCS、QC、FCP/SCP/AFC、PE 的顺序返回首个匹配项。
 * @note 返回值是只读常量，不占用静态 RAM，可同时被串口日志和 LCD 详情页引用。
 */
const char *HY5334_ProtocolText(const HY5334_Data *data)
{
  /* 空指针直接返回 NONE，避免上层在驱动异常时解引用。 */
  if (data == NULL)
  {
    return "NONE";
  }

  /* RegC3 bit3：USB PD。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_PD) != 0U)
  {
    return "PD";
  }
  /* RegC3 bit2：UFCS 融合快充。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_UFCS) != 0U)
  {
    return "UFCS";
  }
  /* QC 大类需要再根据 RegC6[7:5] 区分版本。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_QC) != 0U)
  {
    switch (HY5334_QC_MODE(data->protocol_detail_reg))
    {
      case HY5334_QC_2_0_5V:  /* QC2.0 5V 档。 */
      case HY5334_QC_2_0_9V:  /* QC2.0 9V 档。 */
      case HY5334_QC_2_0_12V: /* QC2.0 12V 档。 */
      case HY5334_QC_2_0_20V: /* QC2.0 20V 档。 */
        return "QC2.0";
      case HY5334_QC_3_0:     /* QC3.0。 */
        return "QC3.0";
      case HY5334_QC_3_PLUS:  /* QC3+。 */
        return "QC3+";
      default:                /* 保留编码只显示大类，不伪造具体版本。 */
        return "QC";
    }
  }
  /* FCP 大类根据 RegC6[4:2] 区分 FCP、SCP、AFC。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_FCP) != 0U)
  {
    switch (HY5334_FCP_MODE(data->protocol_detail_reg))
    {
      case HY5334_FCP_5V:   /* FCP 5V。 */
      case HY5334_FCP_9V:   /* FCP 9V。 */
      case HY5334_FCP_12V:  /* FCP 12V。 */
        return "FCP";
      case HY5334_SCP:      /* SCP。 */
        return "SCP";
      case HY5334_AFC_9V:   /* AFC 9V。 */
      case HY5334_AFC_5V:   /* AFC 5V。 */
      case HY5334_AFC_12V:  /* AFC 12V。 */
        return "AFC";
      default:              /* 保留编码只显示 FCP。 */
        return "FCP";
    }
  }
  /* RegC3 bit6：PE2.0。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_PE2) != 0U)
  {
    return "PE2.0";
  }
  /* RegC3 bit7：PE1.0。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_PE1) != 0U)
  {
    return "PE1.0";
  }
  return "NONE"; /* 所有已定义协议位均未置位。 */
}

/*
 * @brief 仅解码 A 口可用的 DPDM 类协议（QC、FCP/SCP/AFC、PE）。
 * @param data 已完成读取的数据快照；函数只读，不访问 I2C。
 * @return 指向静态只读字符串的指针；未检测到 DPDM 协议或参数为空时返回 "NONE"。
 * @note A 口与 C 口挂在同一颗芯片上时，RegC3 的 pd_lock/ufcs_lock 可能被 C 口的
 *       PD/UFCS 协商置位；若复用 HY5334_ProtocolText() 会把 A 口误显示为 PD/UFCS。
 *       因此本函数故意忽略 PD、UFCS 位，只看 DPDM 侧协议位。
 * @note 优先级顺序与 HY5334_ProtocolText() 保持一致：QC → FCP/SCP/AFC → PE。
 * @note 返回值是只读常量，不占用静态 RAM，可被 LCD 详情页和串口日志共用。
 */
const char *HY5334_DPDMProtocolText(const HY5334_Data *data)
{
  /* 空指针直接返回 NONE，避免上层在驱动异常时解引用。 */
  if (data == NULL)
  {
    return "NONE";
  }

  /* RegC3 bit5：QC2.0/QC3.0/QC3+；具体版本由 RegC6[7:5] 决定。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_QC) != 0U)
  {
    switch (HY5334_QC_MODE(data->protocol_detail_reg))
    {
      case HY5334_QC_2_0_5V:  /* QC2.0 5V 档。 */
      case HY5334_QC_2_0_9V:  /* QC2.0 9V 档。 */
      case HY5334_QC_2_0_12V: /* QC2.0 12V 档。 */
      case HY5334_QC_2_0_20V: /* QC2.0 20V 档。 */
        return "QC2.0";
      case HY5334_QC_3_0:     /* QC3.0。 */
        return "QC3.0";
      case HY5334_QC_3_PLUS:  /* QC3+。 */
        return "QC3+";
      default:                /* 保留编码只显示大类，不伪造具体版本。 */
        return "QC";
    }
  }
  /* RegC3 bit4：FCP/SCP/AFC；具体类型由 RegC6[4:2] 决定。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_FCP) != 0U)
  {
    switch (HY5334_FCP_MODE(data->protocol_detail_reg))
    {
      case HY5334_FCP_5V:   /* FCP 5V。 */
      case HY5334_FCP_9V:   /* FCP 9V。 */
      case HY5334_FCP_12V:  /* FCP 12V。 */
        return "FCP";
      case HY5334_SCP:      /* SCP。 */
        return "SCP";
      case HY5334_AFC_9V:   /* AFC 9V。 */
      case HY5334_AFC_5V:   /* AFC 5V。 */
      case HY5334_AFC_12V:  /* AFC 12V。 */
        return "AFC";
      default:              /* 保留编码只显示 FCP。 */
        return "FCP";
    }
  }
  /* RegC3 bit6：PE2.0（DPDM 私有协议）。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_PE2) != 0U)
  {
    return "PE2.0";
  }
  /* RegC3 bit7：PE1.0（DPDM 私有协议）。 */
  if ((data->protocol_status_reg & HY5334_PROTOCOL_PE1) != 0U)
  {
    return "PE1.0";
  }
  return "NONE"; /* 没有任何 DPDM 协议位被置位。 */
}