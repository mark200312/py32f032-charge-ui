#include "main.h"

/* LCD 使用的 SPI2 句柄，仅在本文件内部使用，避免其他模块意外修改总线状态。 */
static SPI_HandleTypeDef h_lcd_spi2;

/* LCD SPI2 发送 DMA 句柄：把整行像素缓冲交给 DMA 搬到 SPI2->DR，避免逐字节轮询。 */
static DMA_HandleTypeDef h_dma_lcd_tx;

/**
 * @brief  拉低 LCD 的片选信号，开始一次 SPI 通信。
 * @param  无。
 * @retval 无。
 * @note   LCD_CS 为低电平有效。拉低后，LCD 才会接收 SCK 和 MOSI 上的数据。
 *         本函数只控制 CS，不会修改 D/C，也不会自动发送任何数据。
 */
static void LCD_CS_Low(void)
{
  HAL_GPIO_WritePin(LCD_CS_GPIO_PORT, LCD_CS_GPIO_PIN, GPIO_PIN_RESET);
}

/**
 * @brief  拉高 LCD 的片选信号，结束一次 SPI 通信。
 * @param  无。
 * @retval 无。
 * @note   数据发送完成后必须释放 CS，使 LCD 确认本次通信结束。
 *         无论 HAL_SPI_Transmit() 发送成功还是失败，上层发送函数都会调用本函数。
 */
static void LCD_CS_High(void)
{
  HAL_GPIO_WritePin(LCD_CS_GPIO_PORT, LCD_CS_GPIO_PIN, GPIO_PIN_SET);
}

/**
 * @brief  通过 SPI2 连续发送一段数据，并自动管理 LCD 片选信号。
 * @param  data：待发送数据缓冲区的首地址，数据内容不会在驱动中修改。
 * @param  size：待发送的字节数，不是像素数量；例如 RGB565 的 N 个像素需要发送 2*N 字节。
 * @retval HAL_OK：发送完成，或 size 为 0 无需发送。
 *         HAL_ERROR：data 为空指针，或 SPI 外设报告发送错误。
 *         HAL_BUSY：SPI2 正在执行其他传输。
 *         HAL_TIMEOUT：在 LCD_SPI_TIMEOUT_MS 指定的时间内未完成发送。
 * @note   发送流程为“CS 拉低 -> 连续发送 size 字节 -> CS 拉高”。
 *         整段数据共用一个 CS 周期，避免逐字节切换 CS 降低区域绘图速度。
 *         本函数不控制 D/C，命令或数据属性由上层调用函数提前设置。
 */
static HAL_StatusTypeDef LCD_SPI2_Transmit(const uint8_t *data, uint32_t size)
{
  HAL_StatusTypeDef status;

  /* 长度为 0 表示没有数据需要发送，直接视为成功，且不产生 CS 和时钟波形。 */
  if (size == 0U)
  {
    return HAL_OK;
  }

  /* 长度非 0 时缓冲区必须有效，防止 HAL 访问空指针。 */
  if (data == NULL)
  {
    return HAL_ERROR;
  }

  LCD_CS_Low();

  /*
   * HAL 接口使用非 const 指针，但发送过程只读取该缓冲区。
   * 这里进行类型转换以匹配 HAL_SPI_Transmit() 的函数原型。
   */
  status = HAL_SPI_Transmit(&h_lcd_spi2, (uint8_t *)data, size,
                            LCD_SPI_TIMEOUT_MS);

  /* 发送成功或失败都要释放片选，避免 LCD 一直处于选中状态。 */
  LCD_CS_High();

  return status;
}

/**
 * @brief  通过 SPI2 DMA 阻塞发送一段显存数据（用于整行像素搬运）。
 * @param  data 待发送缓冲区首地址。
 * @param  size 待发送字节数。
 * @retval HAL_OK 表示全部字节移出完成，其他值表示 DMA 或 SPI 超时/错误。
 * @note   使用 DMA1_Channel1 映射到 SPI2_TX 请求，函数内轮询 DMA 完成并等待 SPI BSY 清零，
 *         保证返回时最后一个字节已经完整发出，调用者可以安全拉高 CS 或复用缓冲区。
 */
static HAL_StatusTypeDef LCD_SPI2_TransmitDMA(const uint8_t *data, uint32_t size)
{
  HAL_StatusTypeDef status; /* 保存 DMA 启动和等待结果。 */
  uint32_t tickstart;       /* 等待 SPI 移位完成时的超时计时起点。 */

  /* 空传输不产生时钟，直接返回成功。 */
  if (size == 0U) return HAL_OK;
  /* 非空传输必须提供有效缓冲区。 */
  if (data == NULL) return HAL_ERROR;

  /* 启动 DMA：内存地址递增、外设地址固定为 SPI2->DR，按字节搬运。 */
  status = HAL_DMA_Start(&h_dma_lcd_tx, (uint32_t)data,
                         (uint32_t)&h_lcd_spi2.Instance->DR, size);
  if (status != HAL_OK)
  {
    return status;
  }

  /* 确保 SPI2 已经使能，然后打开 TX DMA 请求。 */
  if ((h_lcd_spi2.Instance->CR1 & SPI_CR1_SPE) != SPI_CR1_SPE)
  {
    __HAL_SPI_ENABLE(&h_lcd_spi2);
  }
  SET_BIT(h_lcd_spi2.Instance->CR2, SPI_CR2_TXDMAEN);

  /* 等待 DMA 把全部字节写入 SPI2 数据寄存器。 */
  status = HAL_DMA_PollForTransfer(&h_dma_lcd_tx, HAL_DMA_FULL_TRANSFER,
                                   LCD_SPI_TIMEOUT_MS);

  /* 等待 SPI 移位寄存器把最后一个字节完整移出，防止 CS 提前拉高截断数据。 */
  tickstart = HAL_GetTick();
  while (__HAL_SPI_GET_FLAG(&h_lcd_spi2, SPI_FLAG_BSY) != RESET)
  {
    if ((HAL_GetTick() - tickstart) > LCD_SPI_TIMEOUT_MS)
    {
      status = HAL_TIMEOUT;
      break;
    }
  }

  /* 关闭 TX DMA 请求，避免后续普通命令发送误触发 DMA。 */
  CLEAR_BIT(h_lcd_spi2.Instance->CR2, SPI_CR2_TXDMAEN);
  return status;
}

/**
 * @brief  初始化 LCD 所需的 SPI2 外设及全部控制引脚。
 * @param  无。
 * @retval HAL_OK：SPI2 初始化成功。
 *         其他 HAL_StatusTypeDef 值：SPI2 初始化失败，具体含义由 HAL 库定义。
 * @note   必须在 HAL_Init() 和系统时钟配置完成后调用。
 *         引脚分配：PA0=SPI2_SCK，PA4=SPI2_MOSI，PA5=CS，PA11=D/C，
 *         PA12=RES，PA8=低有效屏幕 VDD/背光使能，PB2=TE 输入。
 *         SPI2 配置为主机、模式 0、8 位、MSB 先行、软件 NSS、双线只写（MISO 悬空不接）。
 *         分频为 2；当 PCLK 为 72 MHz 时，SCK 为 36 MHz；像素数据使用 DMA 发送。
 *         本函数只初始化通信硬件，不发送 LCD 控制器初始化命令，也不打开背光。
 */
HAL_StatusTypeDef BSP_LCD_SPI2_Init(void)
{
  GPIO_InitTypeDef gpio_init = {0}; /* GPIO 配置先清零，未使用的复用字段保持确定值。 */
  HAL_StatusTypeDef status;         /* 保存 SPI 初始化结果，失败时直接向上返回。 */

  /* 使能 GPIOA、GPIOB 和 SPI2 时钟，之后才能访问对应寄存器。 */
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();
  __HAL_RCC_SPI2_CLK_ENABLE();

  /*
   * 配置 SPI2 时钟引脚 PA0：PY32F032 数据手册表 3-3 中 PA0 的 AF0 为 SPI2_SCK。
   * LCD 的 SDO 未连接，因此无需配置 MISO。
   * 复用推挽和高速模式用于产生清晰的高速时钟及数据波形。
   */
  gpio_init.Pin = LCD_SCL_GPIO_PIN;
  gpio_init.Mode = GPIO_MODE_AF_PP;
  gpio_init.Pull = GPIO_NOPULL;
  gpio_init.Speed = GPIO_SPEED_FREQ_HIGH;
  gpio_init.Alternate = LCD_SCL_GPIO_AF;
  HAL_GPIO_Init(LCD_SCL_GPIO_PORT, &gpio_init);

  /*
   * 配置 SPI2 数据引脚 PA4：数据手册表 3-3 中 PA4 的 AF0 是 SPI1_NSS，
   * AF2 才是 SPI2_MOSI；两个引脚复用编号不同，必须分开初始化。
   */
  gpio_init.Pin = LCD_SDA_GPIO_PIN;
  gpio_init.Alternate = LCD_SDA_GPIO_AF;
  HAL_GPIO_Init(LCD_SDA_GPIO_PORT, &gpio_init);

  /*
   * 在引脚切换为输出前预先写入空闲电平：
   * CS=1 表示不选中 LCD，D/C=1 表示数据状态，RES=1 表示不复位。
   * LCD_EN2 默认输出高电平，使 Q10 保持关闭；R33 在 MCU 复位期间也提供相同默认状态。
   */
  /* CS、D/C、RES、LCD_EN2 都在 GPIOA 上，可一次写入相同的空闲高电平。 */
  HAL_GPIO_WritePin(GPIOA,
                    LCD_CS_GPIO_PIN | LCD_DC_GPIO_PIN | LCD_RES_GPIO_PIN | LCD_BL_GPIO_PIN,
                    GPIO_PIN_SET);

  /* CS、D/C、RES 和背光使能均为软件控制的普通推挽输出。 */
  gpio_init.Pin = LCD_CS_GPIO_PIN | LCD_DC_GPIO_PIN |
                  LCD_RES_GPIO_PIN | LCD_BL_GPIO_PIN;
  gpio_init.Mode = GPIO_MODE_OUTPUT_PP;
  gpio_init.Pull = GPIO_NOPULL;
  gpio_init.Speed = GPIO_SPEED_FREQ_HIGH;
  gpio_init.Alternate = 0U;
  HAL_GPIO_Init(GPIOA, &gpio_init);

  /* PB2 配置为 TE 输入；当前驱动只预留该信号，不开启外部中断。 */
  gpio_init.Pin = LCD_TE_GPIO_PIN;
  gpio_init.Mode = GPIO_MODE_INPUT;
  gpio_init.Pull = GPIO_NOPULL;
  gpio_init.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(LCD_TE_GPIO_PORT, &gpio_init);

  /* 选择 SPI2，并由 MCU 主动产生 SCK，因此工作在主机模式。 */
  h_lcd_spi2.Instance = LCD_SPI_INSTANCE;
  h_lcd_spi2.Init.Mode = SPI_MODE_MASTER;

  /*
   * 使用标准双线模式：MOSI 发送、MISO 悬空不接。
   * 单线模式（BIDIMODE=1）依赖 HAL 在每次发送前关闭 SPI 并置位 BIDIOE 切换方向，
   * 状态机更脆弱；双线模式下 MOSI 方向固定，HAL 发送结束会自动清 OVR 标志，
   * MISO 悬空不会阻塞发送。改用双线可排除单线方向切换带来的不确定性。
   */
  h_lcd_spi2.Init.Direction = SPI_DIRECTION_2LINES;
  h_lcd_spi2.Init.DataSize = SPI_DATASIZE_8BIT;

  /* CPOL=0、CPHA=0，即 SPI 模式 0：空闲低电平，第一个时钟沿采样。 */
  h_lcd_spi2.Init.CLKPolarity = SPI_POLARITY_LOW;
  h_lcd_spi2.Init.CLKPhase = SPI_PHASE_1EDGE;

  /* CS 由软件 GPIO 控制，不使用 SPI 外设的硬件 NSS。 */
  h_lcd_spi2.Init.NSS = SPI_NSS_SOFT;

  /* SCK=PCLK/2；系统 PCLK 为 72 MHz 时对应 36 MHz，满足 ST7789P3 时序要求。 */
  h_lcd_spi2.Init.BaudRatePrescaler = LCD_SPI_BAUDRATE_PRESCALER;

  /* 每个字节从最高位开始发送，符合常见 LCD 控制器时序。 */
  h_lcd_spi2.Init.FirstBit = SPI_FIRSTBIT_MSB;

  /* 使用 Motorola SPI 帧格式，不使用 TI 模式。 */
  h_lcd_spi2.Init.TIMode = SPI_TIMODE_DISABLE;

  /* LCD 通信不需要 SPI 硬件 CRC，关闭 CRC 并保留默认多项式配置。 */
  h_lcd_spi2.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
  h_lcd_spi2.Init.CRCPolynomial = 7U;
  h_lcd_spi2.Init.CRCLength = SPI_CRC_LENGTH_DATASIZE;

  /* 初始化 SPI2 外设。 */
  status = HAL_SPI_Init(&h_lcd_spi2);
  if (status != HAL_OK)
  {
    /* SPI2 未初始化成功时打印 HAL 状态，上层会停止 LCD 控制器配置。 */
    APP_LOG_ERROR("[SPI2] init failed, hal=%u\r\n", (unsigned int)status);
    return status; /* 初始化失败时由上层停止后续 LCD 初始化。 */
  }

  /* 配置 DMA1_Channel1 用于 SPI2_TX，整行像素由 DMA 搬运，避免 HAL 逐字节轮询拖慢刷新。 */
  __HAL_RCC_DMA1_CLK_ENABLE();
  h_dma_lcd_tx.Instance = DMA1_Channel1;
  h_dma_lcd_tx.Init.Direction = DMA_MEMORY_TO_PERIPH;
  h_dma_lcd_tx.Init.PeriphInc = DMA_PADDR_FIX;
  h_dma_lcd_tx.Init.MemInc = DMA_MADDR_INC;
  h_dma_lcd_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
  h_dma_lcd_tx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
  h_dma_lcd_tx.Init.Mode = DMA_NORMAL;
  h_dma_lcd_tx.Init.Priority = DMA_PRIORITY_2;
  h_dma_lcd_tx.Init.PeriphReload = DMA_PRELOAD_DISABLE;
  h_dma_lcd_tx.Init.MemReload = DMA_MRELOAD_DISABLE;
  h_dma_lcd_tx.Init.BlockLen = 1U;
  h_dma_lcd_tx.Init.TransMode = DMA_TRANSFER_SINGLE;
  h_dma_lcd_tx.Init.ArbMode = DMA_ARB_FAST;
  h_dma_lcd_tx.Init.BTCSuspend = DMA_BTC_SUSPEND_DISABLE;
  status = HAL_DMA_Init(&h_dma_lcd_tx);
  if (status != HAL_OK)
  {
    APP_LOG_ERROR("[SPI2] TX DMA init failed, hal=%u\r\n", (unsigned int)status);
    return status;
  }
  HAL_DMA_ChannelMap(&h_dma_lcd_tx, DMA_CHANNEL_MAP_SPI2_TX);
  h_lcd_spi2.hdmatx = &h_dma_lcd_tx;

  /* CS 已在 GPIO 配置阶段保持高电平，总线初始处于未选中状态。 */
  /* 72MHz PCLK 二分频对应 36MHz SCK，仅在初始化完成时打印一次。 */
  APP_LOG_INFO("[SPI2] init ok, mode0 SCK=36MHz, TX DMA=ch1\r\n");
  return HAL_OK;
}

/**
 * @brief  向 LCD 控制器发送一个 8 位命令字节。
 * @param  command：LCD 控制器命令码，例如 Sleep Out、Display On 或列地址设置命令。
 * @retval 返回 LCD_SPI2_Transmit() 的发送结果；HAL_OK 表示发送成功。
 * @note   发送前将 D/C 拉低，告诉 LCD 当前字节为命令。
 *         CS 的拉低和拉高由 LCD_SPI2_Transmit() 自动完成。
 *         命令后的参数应使用 BSP_LCD_WriteData() 或 BSP_LCD_WriteDataBuffer() 发送。
 */
HAL_StatusTypeDef BSP_LCD_WriteCommand(uint8_t command)
{
  HAL_GPIO_WritePin(LCD_DC_GPIO_PORT, LCD_DC_GPIO_PIN, GPIO_PIN_RESET);
  return LCD_SPI2_Transmit(&command, 1U);
}

/**
 * @brief  向 LCD 控制器发送一个 8 位数据字节。
 * @param  data：要发送的数据，可作为命令参数或显存数据的一部分。
 * @retval HAL_OK 表示发送成功；其他返回值表示 SPI 发送失败或超时。
 * @note   本函数复用连续数据发送接口，发送前 D/C 会被拉高。
 *         适合发送少量命令参数；大量像素数据应使用 BSP_LCD_WriteDataBuffer()。
 */
HAL_StatusTypeDef BSP_LCD_WriteData(uint8_t data)
{
  return BSP_LCD_WriteDataBuffer(&data, 1U);
}

/**
 * @brief  向 LCD 控制器连续发送一段数据或像素缓冲区。
 * @param  data：数据缓冲区首地址，不能为空；size 为 0 时可以为空。
 * @param  size：发送字节数。传输 RGB565 像素时，字节数为像素数的 2 倍。
 * @retval HAL_OK：全部数据发送完成，或 size 为 0。
 *         HAL_ERROR/HAL_BUSY/HAL_TIMEOUT：发送失败、总线忙或发送超时。
 * @note   发送前将 D/C 拉高，并在整个缓冲区发送期间保持 CS 为低。
 *         该函数采用阻塞方式，返回时数据已经发送完毕，可继续处理下一批扫描行。
 *         调用前应先通过 LCD 命令设置好目标显示窗口和显存写入地址。
 */
HAL_StatusTypeDef BSP_LCD_WriteDataBuffer(const uint8_t *data, uint32_t size)
{
  HAL_GPIO_WritePin(LCD_DC_GPIO_PORT, LCD_DC_GPIO_PIN, GPIO_PIN_SET);
  return LCD_SPI2_Transmit(data, size);
}

/**
 * @brief  通过 RES 引脚对 LCD 控制器执行一次完整的硬件复位。
 * @param  无。
 * @retval 无。
 * @note   复位时序为：RES 高电平 20 ms -> 低电平 20 ms -> 高电平并等待 120 ms。
 *         最后的等待用于给 LCD 控制器留出内部上电和复位恢复时间。
 *         本函数使用 HAL_Delay() 阻塞等待，必须在 BSP_LCD_SPI2_Init() 之后调用。
 *         复位完成后，还需要发送具体 LCD 控制器型号对应的初始化命令序列。
 */
void BSP_LCD_HardwareReset(void)
{
  HAL_GPIO_WritePin(LCD_RES_GPIO_PORT, LCD_RES_GPIO_PIN, GPIO_PIN_SET);
  HAL_Delay(20U);

  HAL_GPIO_WritePin(LCD_RES_GPIO_PORT, LCD_RES_GPIO_PIN, GPIO_PIN_RESET);
  HAL_Delay(20U);

  HAL_GPIO_WritePin(LCD_RES_GPIO_PORT, LCD_RES_GPIO_PIN, GPIO_PIN_SET);
  HAL_Delay(120U);
}

/**
 * @brief  通过 LCD_EN2 控制 Q10，从而开启或关闭屏幕 VDD 和背光公共电源。
 * @param  enable：0 表示关闭；任意非 0 值表示开启。
 * @retval 无。
 * @note   Q10 为低电平导通：enable=1 时 PA8 输出低电平，enable=0 时输出高电平。
 *         J1 的 VCC 和 LEDA 共用 VDD，因此本函数不能独立控制背光亮度。
 *         必须在硬件复位和 ST7789P3 初始化命令之前开启，不能等到初始化结束才上电。
 */
void BSP_LCD_SetBacklight(uint8_t enable)
{
  HAL_GPIO_WritePin(LCD_BL_GPIO_PORT, LCD_BL_GPIO_PIN,
                    (enable != 0U) ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

/**
 * @brief  开始一次连续显存数据会话。
 * @param  无。
 * @retval 无。
 * @note   RAMWR 已由此前的短命令发送；这里重新选中 LCD 并保持 D/C 为数据状态。
 */
void BSP_LCD_DataSessionBegin(void)
{
  HAL_GPIO_WritePin(LCD_DC_GPIO_PORT, LCD_DC_GPIO_PIN, GPIO_PIN_SET);
  LCD_CS_Low();
}

/**
 * @brief  在连续显存会话中阻塞发送一段数据。
 * @param  data 待发送缓冲区首地址。
 * @param  size 待发送字节数。
 * @retval HAL_OK 表示发送完成；其他值表示参数、总线或超时错误。
 * @note   函数返回前不会允许调用者改写缓冲区，因此单缓冲即可安全复用。
 */
HAL_StatusTypeDef BSP_LCD_DataSessionWrite(const uint8_t *data, uint32_t size)
{
  /* 空传输不访问指针，也不产生 SPI 时钟。 */
  if (size == 0U) return HAL_OK;
  /* 非空传输必须提供有效缓冲区。 */
  if (data == NULL) return HAL_ERROR;

  /* CS 和 D/C 由会话接口保持，这里用 DMA 阻塞搬运整行像素，最大化刷新速度。 */
  return LCD_SPI2_TransmitDMA(data, size);
}

/**
 * @brief  结束连续显存数据会话。
 * @param  无。
 * @retval 无。
 */
void BSP_LCD_DataSessionEnd(void)
{
  /* 阻塞写已经等待 SPI 完成，现在释放 CS 不会截断最后一个像素。 */
  LCD_CS_High();
}
