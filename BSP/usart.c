#include "main.h"

/* ============================================================================
 * USART1 句柄：TX 始终用于 printf 日志；
 * RX 的 DMA + 空闲中断接收仅在 BSP_FLASH_LOADER_ENABLED=1 时编译，
 * 关闭时连 RX DMA 缓冲、NVIC 中断都不创建，彻底消除串口对按键链路的干扰。
 * ============================================================================ */
static USART_HandleTypeDef husart1;

#if BSP_FLASH_LOADER_ENABLED
static DMA_HandleTypeDef   hdma_usart1_rx;

/* 双缓冲：每块 512 字节，共 1024 字节静态 SRAM。
 * 生产者是中断(DMA TC / USART IDLE)，消费者是主循环 FlashLoader_Process()。
 * 两块缓冲区交替使用，避免主循环写 Flash 时 DMA 覆盖同一块内存。 */
static uint8_t s_rx_buf[BSP_USART_RX_BUF_COUNT][BSP_USART_RX_CHUNK_SIZE];

/* 已满缓冲队列：用 head/tail/count 实现单生产者单消费者环形队列，
 * 队列元素只存缓冲区编号(0/1)和有效长度，不拷贝数据。 */
static volatile uint8_t  s_rx_active_idx   = 0U;  /* 当前交给 DMA 写入的缓冲编号 */
static volatile uint8_t  s_rx_queue_idx[BSP_USART_RX_BUF_COUNT];
static volatile uint16_t s_rx_queue_len[BSP_USART_RX_BUF_COUNT];
static volatile uint8_t  s_rx_queue_head   = 0U;  /* 主循环取走位置 */
static volatile uint8_t  s_rx_queue_tail   = 0U;  /* 中断放入位置 */
static volatile uint8_t  s_rx_queue_count  = 0U;  /* 队列中待处理的块数 0~2 */
static volatile uint8_t  s_rx_dma_stopped  = 0U;  /* 因队列满而暂停 DMA，等主循环消费后重启 */
static volatile uint32_t s_rx_overrun_cnt  = 0U;  /* 吞吐不足次数 */
static volatile uint32_t s_rx_error_cnt    = 0U;  /* USART 错误次数 */

/* 前向声明 */
static void BSP_USART_RxDmaConfig(void);
static HAL_StatusTypeDef BSP_USART_RxStart(uint8_t buf_idx);
static void BSP_USART_RxCommit(uint16_t len, uint8_t from_idle);
static void BSP_USART_RxDmaCpltCallback(DMA_HandleTypeDef *hdma);
static void BSP_USART_RxDmaErrorCallback(DMA_HandleTypeDef *hdma);
#endif /* BSP_FLASH_LOADER_ENABLED */

/* 前向声明 */
static void BSP_USART_GPIO_Config(void);

/**
 * @brief  配置 USART1 的 TX(PA7 AF8) 与 RX(PA15 AF1) 引脚。
 * @param  无。
 * @retval 无。
 * @note   PY32F032 数据手册表 3-3：PA7 的 AF8 是 USART1_TX，
 *         PA15 的 AF1 是 USART1_RX（PA15 的 AF0 是 SPI1_NSS，
 *         本工程 P25Q64 的 CS 在 PB6，所以 PA15 没有复用冲突）。
 *         RX 加上拉，避免串口助手未连接时引脚悬空误触发起始位。
 */
static void BSP_USART_GPIO_Config(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};

  BSP_USART_GPIO_CLK_ENABLE();

  /* TX：PA7 复用推挽输出，AF8 = USART1_TX */
  GPIO_InitStruct.Pin       = BSP_USART_TX_PIN;
  GPIO_InitStruct.Mode      = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull      = GPIO_PULLUP;
  GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_HIGH;
  GPIO_InitStruct.Alternate = BSP_USART_TX_AF;
  HAL_GPIO_Init(BSP_USART_GPIO_PORT, &GPIO_InitStruct);

#if BSP_FLASH_LOADER_ENABLED
  /* RX：PA15 复用功能输入，AF1 = USART1_RX（仅在资源包烧录开关打开时启用） */
  GPIO_InitStruct.Pin       = BSP_USART_RX_PIN;
  GPIO_InitStruct.Mode      = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull      = GPIO_PULLUP;
  GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_HIGH;
  GPIO_InitStruct.Alternate = BSP_USART_RX_AF;
  HAL_GPIO_Init(BSP_USART_GPIO_PORT, &GPIO_InitStruct);
#else
  /* 烧录开关关闭：PA15 只作普通上拉输入，不接 USART1_RX、不复用 AF1，
   * 即使 TX→RX 回环线仍插着，硬件上也不会进入串口接收通路。 */
  GPIO_InitStruct.Pin       = BSP_USART_RX_PIN;
  GPIO_InitStruct.Mode      = GPIO_MODE_INPUT;
  GPIO_InitStruct.Pull      = GPIO_PULLUP;
  GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(BSP_USART_GPIO_PORT, &GPIO_InitStruct);
#endif /* BSP_FLASH_LOADER_ENABLED */
}

#if BSP_FLASH_LOADER_ENABLED
/**
 * @brief  启动一次 DMA 接收，把 USART1->DR 连续搬到指定双缓冲之一。
 * @param  buf_idx 缓冲区编号 0 或 1。
 * @retval HAL_OK 启动成功；其他值表示 DMA 句柄忙或参数异常。
 * @note   调用前必须保证 hdma_usart1_rx.State == HAL_DMA_STATE_READY；
 *         DMA TC 中断由 HAL_DMA_IRQHandler 置 READY，IDLE 路径由 HAL_DMA_Abort 置 READY。
 */
static HAL_StatusTypeDef BSP_USART_RxStart(uint8_t buf_idx)
{
  HAL_StatusTypeDef status;

  /* 源地址是 USART1 数据寄存器（固定），目的地址是 SRAM 缓冲（递增），按字节搬运 */
  status = HAL_DMA_Start_IT(&hdma_usart1_rx,
                            (uint32_t)&husart1.Instance->DR,
                            (uint32_t)&s_rx_buf[buf_idx][0],
                            BSP_USART_RX_CHUNK_SIZE);
  if (status == HAL_OK)
  {
    s_rx_dma_stopped = 0U; /* 已重新挂上 DMA，清除暂停标记 */
  }
  return status;
}

/**
 * @brief  把刚收满/刚被 IDLE 截断的一块缓冲提交给满缓冲队列，并重启 DMA。
 * @param  len      本次实际收到的字节数。
 * @param  from_idle 1=来自空闲中断（需先停止 DMA），0=来自 DMA 传输完成中断。
 * @retval 无。
 * @note   中断上下文执行：只做队列操作和 DMA 启停，禁止 printf、禁止写 Flash。
 *         如果主循环迟迟没有消费，队列满时直接停止 DMA 并累计 overrun，
 *         宁可显式报错也不覆盖尚未写入 Flash 的数据。
 */
static void BSP_USART_RxCommit(uint16_t len, uint8_t from_idle)
{
  uint8_t done_idx;
  uint8_t tail;

  /* IDLE 可能在 DMA 刚重启后误触发（此时一个字节都没收到），忽略空块 */
  if ((len == 0U) || (len > BSP_USART_RX_CHUNK_SIZE))
  {
    return;
  }

  /* 两个缓冲都还没被主循环取走：没有第三块可用，只能暂停 DMA 等主循环追上 */
  if (s_rx_queue_count >= BSP_USART_RX_BUF_COUNT)
  {
    s_rx_overrun_cnt++;
    (void)HAL_DMA_Abort(&hdma_usart1_rx);
    s_rx_dma_stopped = 1U;
    return;
  }

  done_idx = s_rx_active_idx; /* 本次完成的是当前 DMA 指向的缓冲 */
  tail     = s_rx_queue_tail;

  /* IDLE 时 DMA 仍在搬运，必须先 Abort 冻结 CNDTR，再切换到另一块缓冲 */
  if (from_idle != 0U)
  {
    (void)HAL_DMA_Abort(&hdma_usart1_rx);
  }

  /* 入队：只交指针和长度，不复制 512 字节 */
  s_rx_queue_idx[tail]  = done_idx;
  s_rx_queue_len[tail]  = len;
  s_rx_queue_tail       = (uint8_t)((tail + 1U) & (BSP_USART_RX_BUF_COUNT - 1U));
  s_rx_queue_count++;

  /* 切换到另一块缓冲并立刻重新启动 DMA，保证不漏收后续字节 */
  s_rx_active_idx = (uint8_t)(done_idx ^ 1U);
  (void)BSP_USART_RxStart(s_rx_active_idx);
}

/**
 * @brief  DMA 传输完成回调：一块 512 字节已收满。
 * @param  hdma DMA 句柄（本驱动只连接 USART1_RX 通道）。
 * @retval 无。
 * @note   由 HAL_DMA_IRQHandler 在 DMA1_Channel2_IRQHandler 中调用；
 *         此时 HAL 已把 hdma->State 置为 READY，可以直接启动下一块 DMA。
 */
static void BSP_USART_RxDmaCpltCallback(DMA_HandleTypeDef *hdma)
{
  (void)hdma; /* 单通道使用，不需要通过句柄区分来源 */
  BSP_USART_RxCommit(BSP_USART_RX_CHUNK_SIZE, 0U);
}

/**
 * @brief  DMA 传输错误回调。
 * @param  hdma DMA 句柄。
 * @retval 无。
 * @note   仅累计错误计数，不在此处打印日志或复位外设。
 */
static void BSP_USART_RxDmaErrorCallback(DMA_HandleTypeDef *hdma)
{
  (void)hdma;
  s_rx_error_cnt++;
}

/**
 * @brief  配置 USART1_RX 的 DMA 通道、通道映射与中断优先级，并启动首次接收。
 * @param  无。
 * @retval 无。
 * @note   DMA1_Channel1 已被 LCD SPI2_TX 占用，所以这里选 DMA1_Channel2；
 *         PY32F032 通过 SYSCFG->CFGR3 做请求映射，Channel2 映射为 USART1_RX(7)。
 *         只开 DMA TC/TE 中断和 USART IDLE 中断，不开 RXNE 中断。
 */
static void BSP_USART_RxDmaConfig(void)
{
  __HAL_RCC_DMA1_CLK_ENABLE();
  __HAL_RCC_SYSCFG_CLK_ENABLE();

  hdma_usart1_rx.Instance                 = BSP_USART_RX_DMA_CHANNEL;
  hdma_usart1_rx.Init.Direction           = DMA_PERIPH_TO_MEMORY;
  hdma_usart1_rx.Init.PeriphInc           = DMA_PADDR_FIX;     /* 始终读 USART1->DR */
  hdma_usart1_rx.Init.MemInc              = DMA_MADDR_INC;     /* SRAM 缓冲地址递增 */
  hdma_usart1_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
  hdma_usart1_rx.Init.MemDataAlignment    = DMA_MDATAALIGN_BYTE;
  hdma_usart1_rx.Init.Mode                = DMA_NORMAL;        /* 普通模式，块满由 TC 通知 */
  hdma_usart1_rx.Init.Priority            = DMA_PRIORITY_1;
  hdma_usart1_rx.Init.PeriphReload        = DMA_PRELOAD_DISABLE;
  hdma_usart1_rx.Init.MemReload           = DMA_MRELOAD_DISABLE;
  hdma_usart1_rx.Init.BlockLen            = 1U;
  hdma_usart1_rx.Init.TransMode           = DMA_TRANSFER_SINGLE;
  hdma_usart1_rx.Init.ArbMode             = DMA_ARB_FAST;
  hdma_usart1_rx.Init.BTCSuspend          = DMA_BTC_SUSPEND_DISABLE;

  if (HAL_DMA_Init(&hdma_usart1_rx) != HAL_OK)
  {
    APP_ErrorHandler();
  }

  /* 把 DMA1_Channel2 映射到 USART1_RX 请求，函数内部自动开启 SYSCFG 时钟 */
  HAL_DMA_ChannelMap(&hdma_usart1_rx, BSP_USART_RX_DMA_MAP);

  /* 注册完成/错误回调（不注册 Half/Block 回调，避免中断里做多余判断） */
  hdma_usart1_rx.XferCpltCallback   = BSP_USART_RxDmaCpltCallback;
  hdma_usart1_rx.XferErrorCallback  = BSP_USART_RxDmaErrorCallback;

  /* NVIC：USART1 与 DMA1_Channel2 同级，且与 SysTick(3) 同级、低于 MP 插拔中断(2)。
   * 这样即使 RX 线出现回环或异常连续数据，串口中断也不能抢占 1ms SysTick，
   * HAL_GetTick() 始终推进，按键 15ms 消抖、350ms 双击窗口和主循环 HAL_Delay() 不会停摆。 */
  HAL_NVIC_SetPriority(BSP_USART_RX_DMA_IRQn, BSP_USART_RX_DMA_PRIO, 0U);
  HAL_NVIC_EnableIRQ(BSP_USART_RX_DMA_IRQn);
  HAL_NVIC_SetPriority(USART1_IRQn, BSP_USART_IRQ_PREEMPT_PRIO, 0U);
  HAL_NVIC_EnableIRQ(USART1_IRQn);

  /* 仅配置 DMA 与 NVIC，暂不打开 DMAR/IDLEIE、不挂接缓冲；
   * 等外挂 Flash 初始化完成后由 BSP_USART_StartRx() 正式启动接收，
   * 避免系统初始化期间 PC 提前发文件导致双缓冲溢出。 */
  CLEAR_BIT(husart1.Instance->CR3, USART_CR3_DMAR);
  CLEAR_BIT(husart1.Instance->CR1, USART_CR1_RXNEIE);
}
#endif /* BSP_FLASH_LOADER_ENABLED */

/**
 * @brief  初始化 USART1、TX/RX 引脚以及 RX DMA 资源（尚未启动接收）。
 * @param  baudrate 波特率，工程使用 BSP_USART_BAUDRATE(115200)。
 * @retval 无。
 * @note   通信格式：8N1，16 倍过采样；TX 立即可用于 printf；
 *         RX 仅在 BSP_FLASH_LOADER_ENABLED=1 时由 FlashLoader_Init() 调用
 *         BSP_USART_StartRx() 打开；开关为 0 时只初始化 TX，PA15 为普通上拉输入。
 */
void BSP_USART_Init(uint32_t baudrate)
{
  BSP_USART_CLK_ENABLE();
  BSP_USART_GPIO_Config();

  husart1.Instance          = BSP_USART_INSTANCE;
  husart1.Init.BaudRate     = baudrate;
  husart1.Init.WordLength   = USART_WORDLENGTH_8B;
  husart1.Init.StopBits     = USART_STOPBITS_1;
  husart1.Init.Parity       = USART_PARITY_NONE;
#if BSP_FLASH_LOADER_ENABLED
  husart1.Init.Mode         = USART_MODE_TX_RX;
#else
  husart1.Init.Mode         = USART_MODE_TX; /* 烧录关闭：仅发送，不接收任何回环数据 */
#endif
  husart1.Init.OverSampling = USART_OVERSAMPLING_16;

  if (HAL_USART_Init(&husart1) != HAL_OK)
  {
    APP_ErrorHandler();
  }

#if BSP_FLASH_LOADER_ENABLED
  /* 外设初始化完成后再配置 DMA 并启动接收 */
  BSP_USART_RxDmaConfig();
#endif
}

/**
 * @brief  反初始化 USART1、RX DMA 和 TX/RX 引脚。
 * @param  无。
 * @retval 无。
 */
void BSP_USART_DeInit(void)
{
#if BSP_FLASH_LOADER_ENABLED
  HAL_NVIC_DisableIRQ(USART1_IRQn);
  HAL_NVIC_DisableIRQ(BSP_USART_RX_DMA_IRQn);
  (void)HAL_DMA_DeInit(&hdma_usart1_rx);
#endif
  HAL_USART_DeInit(&husart1);
  HAL_GPIO_DeInit(BSP_USART_GPIO_PORT, BSP_USART_TX_PIN | BSP_USART_RX_PIN);
}

#if BSP_FLASH_LOADER_ENABLED
/**
 * @brief  正式启动 USART1_RX 的 DMA 接收（在 FlashLoader_Init() 中调用）。
 * @param  无。
 * @retval 无。
 * @note   调用时机必须晚于 P25Q64_Init()，保证首块数据到来时已有 Flash 可写；
 *         打开 DMAR 与 IDLE 中断，明确保持 RXNEIE 关闭，并挂接第一块缓冲。
 */
void BSP_USART_StartRx(void)
{
  __disable_irq(); /* 关中断完成参数清零与启动，避免中途数据交错 */
  s_rx_active_idx  = 0U;
  s_rx_queue_head  = 0U;
  s_rx_queue_tail  = 0U;
  s_rx_queue_count = 0U;
  s_rx_dma_stopped = 0U;
  s_rx_overrun_cnt = 0U;
  s_rx_error_cnt   = 0U;

  /* 清可能残留的 IDLE/错误标志，再打开 RX DMA 请求与 IDLE 中断 */
  __HAL_USART_CLEAR_IDLEFLAG(&husart1);
  __HAL_USART_ENABLE_IT(&husart1, USART_IT_IDLE);
  CLEAR_BIT(husart1.Instance->CR1, USART_CR1_RXNEIE);
  SET_BIT(husart1.Instance->CR3, USART_CR3_DMAR);
  __enable_irq();

  if (BSP_USART_RxStart(s_rx_active_idx) != HAL_OK)
  {
    APP_ErrorHandler();
  }
}
#else
/* 烧录开关关闭：保持接口符号，空实现，绝不打开 RX DMA / IDLE 中断 */
void BSP_USART_StartRx(void) {}
#endif /* BSP_FLASH_LOADER_ENABLED */

/**
 * @brief  通过 USART1 阻塞发送一段二进制数据。
 * @param  data 待发送数据缓冲区地址。
 * @param  len  待发送字节数。
 * @retval 无。
 * @note   data 为 NULL 或 len 为 0 时直接返回；底层使用 HAL_USART_Transmit()。
 */
void BSP_USART_SendBytes(const uint8_t *data, uint32_t len)
{
  if ((data == NULL) || (len == 0U))
  {
    return;
  }
  HAL_USART_Transmit(&husart1, (uint8_t *)data, len, BSP_USART_TX_TIMEOUT);
}

/**
 * @brief  通过 USART1 阻塞发送一个字节。
 * @param  byte 待发送的 8 位数据。
 * @retval 无。
 * @note   该函数同时是 Keil MicroLIB 下 fputc() 和 printf() 的最终输出接口。
 */
void BSP_USART_SendByte(uint8_t byte)
{
  HAL_USART_Transmit(&husart1, &byte, 1U, BSP_USART_TX_TIMEOUT);
}

/**
 * @brief  通过 USART1 逐字节发送以 '\0' 结尾的字符串。
 * @param  str 字符串首地址，传入 NULL 时直接返回。
 * @retval 无。
 */
void BSP_USART_SendString(const char *str)
{
  if (str == NULL)
  {
    return;
  }
  while (*str != '\0')
  {
    BSP_USART_SendByte((uint8_t)(*str));
    str++;
  }
}

#if BSP_FLASH_LOADER_ENABLED
/**
 * @brief  主循环从满缓冲队列取走一块已收满的数据。
 * @param  buf 输出参数：返回缓冲区首地址。
 * @param  len 输出参数：返回本块有效字节数。
 * @retval true  取到一块有效数据；false 当前没有待处理数据。
 * @note   短临界区只保护 head/tail/count 的读改写，绝不在关中断期间写 Flash；
 *         若之前因队列满暂停了 DMA，取走一块后会立即重启 DMA。
 */
bool BSP_USART_TakeRxChunk(const uint8_t **buf, uint16_t *len)
{
  uint8_t  idx;
  uint16_t chunk_len;

  if ((buf == NULL) || (len == NULL) || (s_rx_queue_count == 0U))
  {
    return false; /* 无待处理块或输出参数非法 */
  }

  /* 短临界区：防止中断在读取 head 与递减 count 之间再次入队 */
  __disable_irq();
  idx       = s_rx_queue_idx[s_rx_queue_head];
  chunk_len = s_rx_queue_len[s_rx_queue_head];
  s_rx_queue_head = (uint8_t)((s_rx_queue_head + 1U) & (BSP_USART_RX_BUF_COUNT - 1U));
  s_rx_queue_count--;
  __enable_irq();

  /* 节点已出队，DMA 不会在出队后的这轮处理里覆盖该缓冲，可安全交给主循环写 Flash */
  *buf = (const uint8_t *)&s_rx_buf[idx][0];
  *len = chunk_len;

  /* 队列满导致 DMA 暂停时，消费掉一块后立刻恢复接收 */
  if (s_rx_dma_stopped != 0U)
  {
    (void)BSP_USART_RxStart(s_rx_active_idx);
  }
  return true;
}

/**
 * @brief  获取主循环来不及消费导致的缓冲溢出次数。
 * @param  无。
 * @retval 溢出计数值；正常传输应为 0。
 */
uint32_t BSP_USART_GetRxOverrunCount(void)
{
  return s_rx_overrun_cnt;
}

/**
 * @brief  获取 USART/DMA 通信错误累计次数。
 * @param  无。
 * @retval 错误计数值。
 */
uint32_t BSP_USART_GetRxErrorCount(void)
{
  return s_rx_error_cnt;
}

/**
 * @brief  重置接收错误与溢出统计（开始新资源包前调用）。
 * @param  无。
 * @retval 无。
 */
void BSP_USART_ResetRxStats(void)
{
  __disable_irq();
  s_rx_overrun_cnt = 0U;
  s_rx_error_cnt   = 0U;
  __enable_irq();
}

/**
 * @brief  USART1 全局中断入口（由 py32f032_it.c 转发）。
 * @param  无。
 * @retval 无。
 * @note   中断内只做 IDLE 标志清除、CNDTR 计算和缓冲交接，禁止 printf / 写 Flash。
 *         空闲中断是“一帧数据结束”的信号：
 *         - 连续发送 bin 文件时不会频繁触发，只会在文件或批次间隙出现；
 *         - 它负责把 DMA 缓冲里不足 512 字节的尾部数据及时交给主循环。
 */
void BSP_USART_IRQHandler(void)
{
  uint16_t remain;
  uint16_t recv_len;

  /* 1. 空闲中断：说明 RX 线上超过 1 个字符时间没有新数据 */
  if ((__HAL_USART_GET_FLAG(&husart1, USART_FLAG_IDLE) != RESET) &&
      (__HAL_USART_GET_IT_SOURCE(&husart1, USART_IT_IDLE) != RESET))
  {
    /* 清 IDLE 标志：先读 SR 再读 DR（PY32F032 HAL 规定的清标志序列） */
    __HAL_USART_CLEAR_IDLEFLAG(&husart1);

    /* CNDTR 是 DMA 还剩多少字节没搬，已接收字节数 = 块大小 - 剩余 */
    remain    = (uint16_t)__HAL_DMA_GET_COUNTER(&hdma_usart1_rx);
    recv_len  = (uint16_t)(BSP_USART_RX_CHUNK_SIZE - remain);

    /* 有效字节才提交；len=0 说明 DMA 刚好收满触发了 TC，IDLE 是多余的 */
    BSP_USART_RxCommit(recv_len, 1U);
  }

  /* 2. 接收错误标志（ORE/NE/FE/PE）：只清标志并计数，交给上层判断是否需要重传 */
  if ((__HAL_USART_GET_FLAG(&husart1, USART_FLAG_ORE) != RESET) ||
      (__HAL_USART_GET_FLAG(&husart1, USART_FLAG_NE)  != RESET) ||
      (__HAL_USART_GET_FLAG(&husart1, USART_FLAG_FE)  != RESET) ||
      (__HAL_USART_GET_FLAG(&husart1, USART_FLAG_PE)  != RESET))
  {
    __HAL_USART_CLEAR_OREFLAG(&husart1);
    s_rx_error_cnt++;
  }
}

/**
 * @brief  DMA1_Channel2 全局中断入口（由 py32f032_it.c 转发）。
 * @param  无。
 * @retval 无。
 * @note   交由 HAL 处理 TC/TE 标志，TC 时回调 BSP_USART_RxDmaCpltCallback 交接缓冲。
 */
void BSP_USART_DMA_IRQHandler(void)
{
  HAL_DMA_IRQHandler(&hdma_usart1_rx);
}
#else /* BSP_FLASH_LOADER_ENABLED == 0 */

/* 烧录开关关闭：RX 队列相关接口保持符号存在，恒返回“无数据/无错误”。 */
bool BSP_USART_TakeRxChunk(const uint8_t **buf, uint16_t *len)
{
  (void)buf;
  (void)len;
  return false;
}
uint32_t BSP_USART_GetRxOverrunCount(void) { return 0U; }
uint32_t BSP_USART_GetRxErrorCount(void)   { return 0U; }
void BSP_USART_ResetRxStats(void) {}
void BSP_USART_IRQHandler(void) {}
void BSP_USART_DMA_IRQHandler(void) {}
#endif /* BSP_FLASH_LOADER_ENABLED */

#ifdef __GNUC__
int _write(int fd, char *ptr, int len)
{
  (void)fd;
  BSP_USART_SendBytes((const uint8_t *)ptr, (uint32_t)len);
  return len;
}
#else
int fputc(int ch, FILE *f)
{
  (void)f;
  BSP_USART_SendByte((uint8_t)ch);
  return ch;
}
#endif
