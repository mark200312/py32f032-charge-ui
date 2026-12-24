#include "main.h"

#define IIC_HALF_PERIOD_US       5U
#define IIC_SCL_TIMEOUT_MS       2U

typedef struct
{
  GPIO_TypeDef *scl_port;
  uint16_t scl_pin;
  GPIO_TypeDef *sda_port;
  uint16_t sda_pin;
} IIC_PinMap;

static const IIC_PinMap iic_pin_map[] =
{
  {GPIOF, GPIO_PIN_1, GPIOF, GPIO_PIN_0},
  {GPIOB, GPIO_PIN_7, GPIOB, GPIO_PIN_8}
};


/**
 * @brief  检查总线编号是否为当前驱动支持的软件 I2C 总线。
 * @param  bus 总线编号，可取 IIC_BUS_1 或 IIC_BUS_2。
 * @retval 1 表示编号有效，0 表示编号无效。
 */
static uint8_t IIC_IsValidBus(IIC_Bus bus)
{
  return ((bus == IIC_BUS_1) || (bus == IIC_BUS_2));
}

/**
 * @brief  根据总线编号获取对应的 SCL、SDA 引脚定义。
 * @param  bus 总线编号，可取 IIC_BUS_1 或 IIC_BUS_2。
 * @retval 成功返回只读引脚映射地址，总线编号无效时返回 NULL。
 */
static const IIC_PinMap *IIC_GetPinMap(IIC_Bus bus)
{
  if (!IIC_IsValidBus(bus))
  {
    return NULL;
  }
  return &iic_pin_map[(uint32_t)bus];
}

/**
 * @brief  产生软件 I2C 半个时钟周期的延时。
 * @param  无。
 * @retval 无。
 * @note   SysTick 已启动时使用递减计数器计时，并正确处理计数器回绕；
 *         SysTick 未启动时退化为 NOP 循环，保证初始化阶段也能形成基本时序。
 */
static void IIC_DelayHalfPeriod(void)
{
  uint32_t period_cycles = (SystemCoreClock / 1000000U) * IIC_HALF_PERIOD_US;
  uint32_t start;
  uint32_t current;
  uint32_t elapsed;
  uint32_t systick_period;

  if (period_cycles == 0U)
  {
    period_cycles = 1U;
  }

  if ((SysTick->CTRL & SysTick_CTRL_ENABLE_Msk) == 0U)
  {
    uint32_t cycles = period_cycles / 4U;
    volatile uint32_t count = (cycles == 0U) ? 1U : cycles;
    while (count > 0U)
    {
      count--;
      __NOP();
    }
    return;
  }

  systick_period = SysTick->LOAD + 1U;
  start = SysTick->VAL;
  do
  {
    current = SysTick->VAL;
    if (start >= current)
    {
      elapsed = start - current;
    }
    else
    {
      elapsed = start + systick_period - current;
    }
  } while (elapsed < period_cycles);
}

/**
 * @brief  设置指定软件 I2C 总线的 SCL 引脚电平。
 * @param  pins  当前总线的引脚映射，不能为 NULL。
 * @param  state GPIO_PIN_SET 释放为高电平，GPIO_PIN_RESET 拉低。
 * @retval 无。
 */
static void IIC_SetSCL(const IIC_PinMap *pins, GPIO_PinState state)
{
  HAL_GPIO_WritePin(pins->scl_port, pins->scl_pin, state);
}

/**
 * @brief  设置指定软件 I2C 总线的 SDA 引脚电平。
 * @param  pins  当前总线的引脚映射，不能为 NULL。
 * @param  state GPIO_PIN_SET 释放为高电平，GPIO_PIN_RESET 拉低。
 * @retval 无。
 * @note   引脚采用开漏模式，输出高电平实际表示释放总线，可用于读取从机数据。
 */
static void IIC_SetSDA(const IIC_PinMap *pins, GPIO_PinState state)
{
  HAL_GPIO_WritePin(pins->sda_port, pins->sda_pin, state);
}

/**
 * @brief  读取 SCL 引脚的实际电平。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @retval 1 表示高电平，0 表示低电平。
 */
static uint8_t IIC_ReadSCL(const IIC_PinMap *pins)
{
  return (HAL_GPIO_ReadPin(pins->scl_port, pins->scl_pin) == GPIO_PIN_SET);
}

/**
 * @brief  读取 SDA 引脚的实际电平。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @retval 1 表示高电平，0 表示低电平。
 */
static uint8_t IIC_ReadSDA(const IIC_PinMap *pins)
{
  return (HAL_GPIO_ReadPin(pins->sda_port, pins->sda_pin) == GPIO_PIN_SET);
}

/**
 * @brief  等待从机释放 SCL，使时钟线真正变为高电平。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @retval IIC_STATUS_OK 表示等待成功，IIC_STATUS_TIMEOUT 表示超时。
 * @note   支持从机时钟延展；超时时间由 IIC_SCL_TIMEOUT_MS 决定。
 */
static IIC_Status IIC_WaitSCLHigh(const IIC_PinMap *pins)
{
  uint32_t start_tick = HAL_GetTick();

  while (IIC_ReadSCL(pins) == 0U)
  {
    if ((HAL_GetTick() - start_tick) >= IIC_SCL_TIMEOUT_MS)
    {
      return IIC_STATUS_TIMEOUT;
    }
  }
  return IIC_STATUS_OK;
}

/**
 * @brief  在软件 I2C 总线上产生 START 或重复 START 条件。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @retval IIC_STATUS_OK 表示起始条件发送成功，IIC_STATUS_TIMEOUT 表示 SCL 等待超时。
 * @note   时序为 SDA、SCL 均释放后，在 SCL 为高期间拉低 SDA，随后拉低 SCL。
 */
static IIC_Status IIC_Start(const IIC_PinMap *pins)
{
  IIC_SetSDA(pins, GPIO_PIN_SET);
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_SET);
  if (IIC_WaitSCLHigh(pins) != IIC_STATUS_OK)
  {
    return IIC_STATUS_TIMEOUT;
  }
  IIC_DelayHalfPeriod();
  IIC_SetSDA(pins, GPIO_PIN_RESET);
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_RESET);
  IIC_DelayHalfPeriod();
  return IIC_STATUS_OK;
}

/**
 * @brief  在软件 I2C 总线上产生 STOP 条件并释放总线。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @retval IIC_STATUS_OK 表示停止条件发送成功，IIC_STATUS_TIMEOUT 表示 SCL 等待超时。
 * @note   时序为 SCL 为高期间将 SDA 从低电平释放为高电平。
 */
static IIC_Status IIC_Stop(const IIC_PinMap *pins)
{
  IIC_Status status;

  IIC_SetSDA(pins, GPIO_PIN_RESET);
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_SET);
  status = IIC_WaitSCLHigh(pins);
  if (status != IIC_STATUS_OK)
  {
    IIC_SetSCL(pins, GPIO_PIN_RESET);
    IIC_SetSDA(pins, GPIO_PIN_SET);
    return status;
  }
  IIC_DelayHalfPeriod();
  IIC_SetSDA(pins, GPIO_PIN_SET);
  IIC_DelayHalfPeriod();
  return IIC_STATUS_OK;
}

/**
 * @brief  按 MSB 优先顺序发送一个字节，并读取从机 ACK/NACK。
 * @param  pins 当前总线的引脚映射，不能为 NULL。
 * @param  byte 要发送的 8 位数据。
 * @retval IIC_STATUS_OK 表示从机应答；IIC_STATUS_NACK 表示未应答；
 *         IIC_STATUS_TIMEOUT 表示 SCL 等待超时。
 * @note   8 位数据发送后额外产生第 9 个时钟，并释放 SDA 读取应答位。
 */
static IIC_Status IIC_WriteByte(const IIC_PinMap *pins, uint8_t byte)
{
  uint8_t bit;
  IIC_Status status;

  for (bit = 0U; bit < 8U; bit++)
  {
    IIC_SetSDA(pins, ((byte & 0x80U) != 0U) ? GPIO_PIN_SET : GPIO_PIN_RESET);
    IIC_DelayHalfPeriod();
    IIC_SetSCL(pins, GPIO_PIN_SET);
    status = IIC_WaitSCLHigh(pins);
    if (status != IIC_STATUS_OK)
    {
      IIC_SetSCL(pins, GPIO_PIN_RESET);
      return status;
    }
    IIC_DelayHalfPeriod();
    IIC_SetSCL(pins, GPIO_PIN_RESET);
    byte <<= 1;
  }

  IIC_SetSDA(pins, GPIO_PIN_SET);
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_SET);
  status = IIC_WaitSCLHigh(pins);
  if (status != IIC_STATUS_OK)
  {
    IIC_SetSCL(pins, GPIO_PIN_RESET);
    return status;
  }
  IIC_DelayHalfPeriod();
  status = (IIC_ReadSDA(pins) == 0U) ? IIC_STATUS_OK : IIC_STATUS_NACK;
  IIC_SetSCL(pins, GPIO_PIN_RESET);
  return status;
}

/**
 * @brief  按 MSB 优先顺序接收一个字节，并向从机发送 ACK 或 NACK。
 * @param  pins        当前总线的引脚映射，不能为 NULL。
 * @param  byte        接收数据输出地址，不能为 NULL。
 * @param  acknowledge 非 0 表示接收后继续读取并发送 ACK；0 表示最后一字节并发送 NACK。
 * @retval IIC_STATUS_OK 表示接收完成，IIC_STATUS_TIMEOUT 表示 SCL 等待超时。
 * @note   接收前释放 SDA，在第 9 个时钟期间由主机输出应答位。
 */
static IIC_Status IIC_ReadByte(const IIC_PinMap *pins, uint8_t *byte,
                               uint8_t acknowledge)
{
  uint8_t bit;
  IIC_Status status;

  *byte = 0U;
  IIC_SetSDA(pins, GPIO_PIN_SET);
  for (bit = 0U; bit < 8U; bit++)
  {
    IIC_DelayHalfPeriod();
    IIC_SetSCL(pins, GPIO_PIN_SET);
    status = IIC_WaitSCLHigh(pins);
    if (status != IIC_STATUS_OK)
    {
      IIC_SetSCL(pins, GPIO_PIN_RESET);
      return status;
    }
    IIC_DelayHalfPeriod();
    *byte = (uint8_t)((*byte << 1) | IIC_ReadSDA(pins));
    IIC_SetSCL(pins, GPIO_PIN_RESET);
  }

  IIC_SetSDA(pins, acknowledge ? GPIO_PIN_RESET : GPIO_PIN_SET);
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_SET);
  status = IIC_WaitSCLHigh(pins);
  if (status != IIC_STATUS_OK)
  {
    IIC_SetSCL(pins, GPIO_PIN_RESET);
    IIC_SetSDA(pins, GPIO_PIN_SET);
    return status;
  }
  IIC_DelayHalfPeriod();
  IIC_SetSCL(pins, GPIO_PIN_RESET);
  IIC_SetSDA(pins, GPIO_PIN_SET);
  return IIC_STATUS_OK;
}

/**
 * @brief  在启动总线时序前检查传输参数是否合法。
 * @param  bus     软件 I2C 总线编号。
 * @param  address 7 位从机地址，合法范围为 0x00~0x7F，不包含读写位。
 * @param  data    数据缓冲区地址，length 为 0 时允许为 NULL。
 * @param  length  计划传输的数据字节数。
 * @retval IIC_STATUS_OK 表示参数有效，IIC_STATUS_INVALID_PARAM 表示参数无效。
 */
static IIC_Status IIC_CheckTransfer(IIC_Bus bus, uint8_t address,
                                    const void *data, uint16_t length)
{
  if ((IIC_GetPinMap(bus) == NULL) || (address > 0x7FU) ||
      ((length > 0U) && (data == NULL)))
  {
    return IIC_STATUS_INVALID_PARAM;
  }
  return IIC_STATUS_OK;
}

/**
 * @brief  发送由 7 位从机地址和读写位组成的地址字节。
 * @param  pins    当前总线的引脚映射，不能为 NULL。
 * @param  address 7 位从机地址，不包含最低位读写标志。
 * @param  read    0 表示写方向，非 0 表示读方向。
 * @retval 与 IIC_WriteByte() 相同：OK、NACK 或 TIMEOUT。
 */
static IIC_Status IIC_SendAddress(const IIC_PinMap *pins, uint8_t address,
                                  uint8_t read)
{
  return IIC_WriteByte(pins, (uint8_t)((address << 1) | (read ? 1U : 0U)));
}

/**
 * @brief  结束一次 I2C 传输，始终尝试发送 STOP 并汇总最终状态。
 * @param  pins            当前总线的引脚映射，不能为 NULL。
 * @param  transfer_status STOP 之前已经产生的传输结果。
 * @retval STOP 成功时返回原传输结果；STOP 失败时优先返回停止阶段的错误。
 * @note   即使地址或数据阶段出现 NACK/超时，也会调用本函数释放总线。
 */
static IIC_Status IIC_FinishTransfer(const IIC_PinMap *pins,
                                     IIC_Status transfer_status)
{
  IIC_Status stop_status = IIC_Stop(pins);
  return (stop_status == IIC_STATUS_OK) ? transfer_status : stop_status;
}

/**
 * @brief  初始化指定软件 I2C 总线的 GPIO，并将总线释放为空闲状态。
 * @param  bus 总线编号：IIC_BUS_1 使用 PF1/PF0，IIC_BUS_2 使用 PB7/PB8。
 * @retval IIC_STATUS_OK 表示初始化成功，IIC_STATUS_INVALID_PARAM 表示总线编号无效。
 * @note   SCL、SDA 均配置为带上拉的开漏输出；结束时两线均为高电平。
 */
IIC_Status IIC_Init(IIC_Bus bus)
{
  GPIO_InitTypeDef gpio_init = {0};
  const IIC_PinMap *pins = IIC_GetPinMap(bus);

  if (pins == NULL)
  {
    /* 总线编号无效时不访问引脚表，并输出参数错误便于定位调用来源。 */
    APP_LOG_ERROR("[IIC] init invalid bus=%u\r\n", (unsigned int)bus);
    return IIC_STATUS_INVALID_PARAM;
  }

  __HAL_RCC_GPIOB_CLK_ENABLE();
  __HAL_RCC_GPIOF_CLK_ENABLE();

  gpio_init.Pin = pins->scl_pin | pins->sda_pin;
  gpio_init.Mode = GPIO_MODE_OUTPUT_OD;
  gpio_init.Pull = GPIO_PULLUP;
  gpio_init.Speed = GPIO_SPEED_FREQ_HIGH;
  gpio_init.Alternate = 0U;
  HAL_GPIO_Init(pins->scl_port, &gpio_init);
  if (pins->sda_port != pins->scl_port)
  {
    gpio_init.Pin = pins->sda_pin;
    HAL_GPIO_Init(pins->sda_port, &gpio_init);
  }

  IIC_SetSCL(pins, GPIO_PIN_SET);
  IIC_SetSDA(pins, GPIO_PIN_SET);
  /* GPIO 已配置且两条总线均释放为高电平，初始化阶段只打印一次。 */
  APP_LOG_INFO("[IIC] bus=%u init ok\r\n", (unsigned int)(bus + 1));
  return IIC_STATUS_OK;
}

/**
 * @brief  向指定 7 位地址的 I2C 从机连续写入一段数据。
 * @param  bus     软件 I2C 总线编号。
 * @param  address 7 位从机地址，不包含读写位。
 * @param  data    待发送数据缓冲区，不能为 NULL。
 * @param  length  待发送字节数，必须大于 0。
 * @retval IIC_STATUS_OK 表示全部数据获得应答；可能返回 INVALID_PARAM、NACK 或 TIMEOUT。
 * @note   完整时序：START -> 地址+W -> 数据字节 -> STOP；任何阶段失败都会结束本次传输。
 */
IIC_Status IIC_Write(IIC_Bus bus, uint8_t address,
                     const uint8_t *data, uint16_t length)
{
  const IIC_PinMap *pins = IIC_GetPinMap(bus);
  IIC_Status status;
  uint16_t i;

  status = IIC_CheckTransfer(bus, address, data, length);
  if ((status != IIC_STATUS_OK) || (length == 0U))
  {
    return (status == IIC_STATUS_OK) ? IIC_STATUS_INVALID_PARAM : status;
  }
  status = IIC_Start(pins);
  if (status == IIC_STATUS_OK)
  {
    status = IIC_SendAddress(pins, address, 0U);
  }
  for (i = 0U; (i < length) && (status == IIC_STATUS_OK); i++)
  {
    status = IIC_WriteByte(pins, data[i]);
  }
  return IIC_FinishTransfer(pins, status);
}

/**
 * @brief  从指定 7 位地址的 I2C 从机连续读取一段数据。
 * @param  bus     软件 I2C 总线编号。
 * @param  address 7 位从机地址，不包含读写位。
 * @param  data    接收数据缓冲区，不能为 NULL。
 * @param  length  计划读取字节数，必须大于 0。
 * @retval IIC_STATUS_OK 表示读取完成；可能返回 INVALID_PARAM、NACK 或 TIMEOUT。
 * @note   完整时序：START -> 地址+R -> 连续接收 -> STOP；除最后一字节发送 NACK 外，
 *         其余字节接收后均发送 ACK，以便从机继续输出数据。
 */
IIC_Status IIC_Read(IIC_Bus bus, uint8_t address,
                    uint8_t *data, uint16_t length)
{
  const IIC_PinMap *pins = IIC_GetPinMap(bus);
  IIC_Status status;
  uint16_t i;

  status = IIC_CheckTransfer(bus, address, data, length);
  if ((status != IIC_STATUS_OK) || (length == 0U))
  {
    return (status == IIC_STATUS_OK) ? IIC_STATUS_INVALID_PARAM : status;
  }
  status = IIC_Start(pins);
  if (status == IIC_STATUS_OK)
  {
    status = IIC_SendAddress(pins, address, 1U);
  }
  for (i = 0U; (i < length) && (status == IIC_STATUS_OK); i++)
  {
    status = IIC_ReadByte(pins, &data[i], (i + 1U) < length);
  }
  return IIC_FinishTransfer(pins, status);
}

/**
 * @brief  先写寄存器地址或命令，再通过重复 START 从同一从机读取数据。
 * @param  bus          软件 I2C 总线编号。
 * @param  address      7 位从机地址，不包含读写位。
 * @param  write_data   写阶段数据缓冲区，通常包含寄存器地址，不能为 NULL。
 * @param  write_length 写阶段字节数，必须大于 0。
 * @param  read_data    读阶段接收缓冲区，不能为 NULL。
 * @param  read_length  读阶段字节数，必须大于 0。
 * @retval IIC_STATUS_OK 表示写读均完成；可能返回 INVALID_PARAM、NACK 或 TIMEOUT。
 * @note   时序：START -> 地址+W -> 写数据 -> 重复START -> 地址+R -> 读数据 -> STOP；
 *         写读之间不会发送 STOP，适用于读取 HY5334 等器件的寄存器。
 */
IIC_Status IIC_WriteRead(IIC_Bus bus, uint8_t address,
                         const uint8_t *write_data, uint16_t write_length,
                         uint8_t *read_data, uint16_t read_length)
{
  const IIC_PinMap *pins = IIC_GetPinMap(bus);
  IIC_Status status;
  uint16_t i;

  status = IIC_CheckTransfer(bus, address, write_data, write_length);
  if ((status != IIC_STATUS_OK) || (read_data == NULL) ||
      (write_length == 0U) || (read_length == 0U))
  {
    return (status == IIC_STATUS_OK) ? IIC_STATUS_INVALID_PARAM : status;
  }

  status = IIC_Start(pins);
  if (status == IIC_STATUS_OK)
  {
    status = IIC_SendAddress(pins, address, 0U);
  }
  for (i = 0U; (i < write_length) && (status == IIC_STATUS_OK); i++)
  {
    status = IIC_WriteByte(pins, write_data[i]);
  }
  if (status == IIC_STATUS_OK)
  {
    status = IIC_Start(pins);
  }
  if (status == IIC_STATUS_OK)
  {
    status = IIC_SendAddress(pins, address, 1U);
  }
  for (i = 0U; (i < read_length) && (status == IIC_STATUS_OK); i++)
  {
    status = IIC_ReadByte(pins, &read_data[i], (i + 1U) < read_length);
  }
  return IIC_FinishTransfer(pins, status);
}