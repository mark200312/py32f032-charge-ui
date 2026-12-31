#include "main.h"
#include "flash_loader.h"

#if (BSP_P25Q64_ENABLED && BSP_FLASH_LOADER_ENABLED)

/* ============================================================================
 * 资源包写入状态
 * 说明：
 *   - 本模块只被主循环调用，不直接在中断里写 Flash（页编程/扇区擦除是毫秒级阻塞操作）；
 *   - 数据来自 BSP_USART_TakeRxChunk() 返回的 512 字节双缓冲块；
 *   - P25Q64_Write() 已自动处理 256 字节页边界，本模块只额外负责 4KB 扇区按需擦除。
 * ============================================================================ */
static FlashLoaderState s_state          = FLASH_LOADER_STATE_IDLE;
static uint32_t         s_write_addr     = FLASH_LOADER_BASE_ADDR;  /* 当前 Flash 写入光标 */
static uint32_t         s_written_bytes  = 0U;                      /* 本包已写入字节数 */
static uint32_t         s_last_data_tick = 0U;                      /* 最近一次写入的 HAL tick */
static uint32_t         s_checksum       = 0U;                      /* 本包字节累加校验和 */
static uint32_t         s_next_log_bytes = FLASH_LOADER_LOG_STEP_BYTES; /* 下次打印进度的阈值 */
static uint32_t         s_erased_sector  = 0xFFFFFFFFUL;            /* 最近已擦除扇区起始地址，0xFFFFFFFF=无效 */

/* 前向声明 */
static void     FlashLoader_ResetCursor(void);
static uint32_t FlashLoader_GetLimitAddr(void);
static void     FlashLoader_EnsureSectorErased(uint32_t addr);
static void     FlashLoader_WriteChunk(const uint8_t *buf, uint16_t len);
static void     FlashLoader_FinishSession(void);
#if FLASH_LOADER_VERIFY_ENABLE
static uint8_t  FlashLoader_Verify(uint32_t addr, uint32_t len, uint32_t expected_sum);
#endif

/**
 * @brief  重置一包数据的写光标与统计信息（不改动 DMA 接收状态）。
 * @param  无。
 * @retval 无。
 * @note   每次检测到新包首块时调用，保证bin文件总是从 FLASH_LOADER_BASE_ADDR 覆盖写入。
 */
static void FlashLoader_ResetCursor(void)
{
  s_write_addr     = FLASH_LOADER_BASE_ADDR; /* 写指针回到资源基地址 */
  s_written_bytes  = 0U;                     /* 清零本包字节数 */
  s_checksum       = 0U;                     /* 清零累加校验 */
  s_next_log_bytes = FLASH_LOADER_LOG_STEP_BYTES; /* 重置进度打印阈值 */
  s_erased_sector  = 0xFFFFFFFFUL;           /* 强制下一块数据先擦除对应扇区 */
  s_last_data_tick = HAL_GetTick();          /* 记录本包起始时间 */
  BSP_USART_ResetRxStats();                  /* 清除上一包遗留的串口错误/溢出计数 */
}

/**
 * @brief  计算本包允许写入的上界地址。
 * @param  无。
 * @retval 允许写入的结束地址（不含）。
 * @note   同时受 FLASH_LOADER_MAX_SIZE 和当前已识别 Flash 芯片实际容量约束，
 *         取两者较小值，避免把数据写到不存在的地址空间。
 */
static uint32_t FlashLoader_GetLimitAddr(void)
{
  uint32_t total = P25Q64_GetTotalSize(); /* 未识别芯片时返回 0 */
  uint32_t limit = FLASH_LOADER_BASE_ADDR + FLASH_LOADER_MAX_SIZE;

  /* 防止 FLASH_LOADER_BASE_ADDR + MAX_SIZE 溢出 32 位加法 */
  if (FLASH_LOADER_MAX_SIZE > (0xFFFFFFFFUL - FLASH_LOADER_BASE_ADDR))
  {
    limit = 0xFFFFFFFFUL;
  }
  /* 实际芯片容量更小时以容量为准 */
  if ((total != 0U) && (limit > total))
  {
    limit = total;
  }
  return limit;
}

/**
 * @brief  确保 addr 所在的 4KB 扇区已经擦除（NOR Flash 只能把 1 写成 0）。
 * @param  addr 待写入的 Flash 地址。
 * @retval 无。
 * @note   同一扇区连续写入时只擦一次，通过 s_erased_sector 缓存避免重复擦除；
 *         扇区擦除最大约 20ms，只在主循环执行，绝不发生在中断上下文。
 */
static void FlashLoader_EnsureSectorErased(uint32_t addr)
{
  uint32_t sector_base = addr & ~(P25Q64_SECTOR_SIZE - 1UL); /* 向下对齐到 4KB 扇区起点 */

  if (sector_base != s_erased_sector)
  {
    P25Q64_SectorErase(sector_base); /* 擦除整个 4KB 扇区，擦除后该扇区全为 0xFF */
    s_erased_sector = sector_base;   /* 记录已擦除扇区，后续同扇区写入直接复用 */
  }
}

/**
 * @brief  把一个 DMA 接收块写入外挂 Flash，自动处理扇区擦除与页边界。
 * @param  buf 待写入数据首地址（指向 usart.c 的双缓冲）。
 * @param  len 本次有效字节数（1~512）。
 * @retval 无。
 * @note   写入超出允许范围或出现接收错误时，进入 ERROR 状态并打印定位信息。
 *         P25Q64_Write() 内部会把跨 256 字节页的数据拆成多次页编程。
 */
static void FlashLoader_WriteChunk(const uint8_t *buf, uint16_t len)
{
  uint32_t limit = FlashLoader_GetLimitAddr(); /* 本包允许的最末尾地址 */
  uint32_t cur   = s_write_addr;               /* 当前写入地址 */
  uint32_t off   = 0U;                         /* 块内偏移 */
  uint32_t i;

  if ((buf == NULL) || (len == 0U))
  {
    return; /* 空块直接忽略 */
  }

  /* 越界检查：使用 limit - cur 避免 addr + len 溢出 */
  if ((limit <= FLASH_LOADER_BASE_ADDR) || (cur >= limit) || ((uint32_t)len > (limit - cur)))
  {
    APP_LOG_ERROR("[FLASH_LOADER] out of range, addr=0x%06lX len=%u limit=0x%06lX\r\n",
                  (unsigned long)cur, (unsigned int)len, (unsigned long)limit);
    s_state = FLASH_LOADER_STATE_ERROR;
    return;
  }

  /* 按 4KB 扇区边界拆分：确保每一段写入前其所在扇区均已擦除 */
  while (off < (uint32_t)len)
  {
    uint32_t sector_end; /* 当前扇区结束地址（不含） */
    uint32_t step;       /* 本轮连续写入字节数 */

    FlashLoader_EnsureSectorErased(cur); /* 首次进入该扇区时先擦除 */

    sector_end = (cur & ~(P25Q64_SECTOR_SIZE - 1UL)) + P25Q64_SECTOR_SIZE;
    step       = (uint32_t)len - off;    /* 先取剩余全部字节 */
    if ((cur + step) > sector_end)
    {
      step = sector_end - cur;           /* 截断到扇区边界，下一轮再擦下一个扇区 */
    }

    /* P25Q64_Write 原型为 uint8_t*，此处只读 buf，不做修改 */
    P25Q64_Write(cur, (uint8_t *)&buf[off], step);

    cur += step; /* 推进 Flash 地址 */
    off += step; /* 推进块内偏移 */
  }

  /* 累加校验和：用于最终日志粗略核对 bin 内容，不占用额外 RAM */
  for (i = 0U; i < (uint32_t)len; i++)
  {
    s_checksum += buf[i];
  }

  /* 更新本包进度与活跃时间戳（空闲超时判定依赖它） */
  s_write_addr     = cur;
  s_written_bytes += (uint32_t)len;
  s_last_data_tick = HAL_GetTick();

  /* 每累计 4KB 打印一次进度，避免高频 printf 抢占 MCU 时间 */
  if (s_written_bytes >= s_next_log_bytes)
  {
    APP_LOG_INFO("[FLASH_LOADER] writing addr=0x%06lX total=%lu bytes\r\n",
                 (unsigned long)cur, (unsigned long)s_written_bytes);
    s_next_log_bytes += FLASH_LOADER_LOG_STEP_BYTES;
  }
}

/**
 * @brief  结束一包接收：输出统计并做可选回读校验。
 * @param  无。
 * @retval 无。
 * @note   由 500ms 空闲超时触发，只打印结果，不复位写光标；
 *         下一块新数据到来时会开启新的一包并覆盖同一基地址。
 */
static void FlashLoader_FinishSession(void)
{
  uint32_t overrun = BSP_USART_GetRxOverrunCount(); /* DMA 缓冲溢出次数 */
  uint32_t rx_err  = BSP_USART_GetRxErrorCount();   /* USART 帧/溢出错误次数 */
  uint8_t  verify_ok = 1U;

#if FLASH_LOADER_VERIFY_ENABLE
  /* 回读校验：从 Flash 起点重新读回整包并计算累加和，与写入时一致则通过 */
  if ((s_written_bytes > 0U) &&
      (FlashLoader_Verify(FLASH_LOADER_BASE_ADDR, s_written_bytes, s_checksum) == 0U))
  {
    verify_ok = 0U;
  }
#endif

  if ((overrun == 0U) && (rx_err == 0U) && (verify_ok != 0U))
  {
    APP_LOG_INFO("[FLASH_LOADER] DONE bytes=%lu end=0x%06lX sum=0x%08lX\r\n",
                 (unsigned long)s_written_bytes,
                 (unsigned long)s_write_addr,
                 (unsigned long)s_checksum);
    s_state = FLASH_LOADER_STATE_DONE;
  }
  else
  {
    APP_LOG_ERROR("[FLASH_LOADER] FAILED bytes=%lu overrun=%lu rx_err=%lu verify=%u\r\n",
                  (unsigned long)s_written_bytes,
                  (unsigned long)overrun,
                  (unsigned long)rx_err,
                  (unsigned int)verify_ok);
    s_state = FLASH_LOADER_STATE_ERROR;
  }
}

#if FLASH_LOADER_VERIFY_ENABLE
/**
 * @brief  回读已写入的 Flash 区域，比较累加校验和。
 * @param  addr         起始地址。
 * @param  len          字节数。
 * @param  expected_sum 写入阶段累计的预期校验和。
 * @retval 1=校验通过；0=不一致。
 * @note   使用 64 字节栈上临时缓冲，不额外增加静态 RAM；仅调试校验时启用。
 */
static uint8_t FlashLoader_Verify(uint32_t addr, uint32_t len, uint32_t expected_sum)
{
  uint8_t  tmp[64]; /* 栈上小块读缓冲 */
  uint32_t off = 0U;
  uint32_t sum = 0U;
  uint32_t step;
  uint32_t i;

  while (off < len)
  {
    step = (len - off) > sizeof(tmp) ? sizeof(tmp) : (len - off);
    P25Q64_Read(addr + off, tmp, step); /* 从 Flash 回读一段 */
    for (i = 0U; i < step; i++)
    {
      sum += tmp[i];
    }
    off += step;
  }
  return (sum == expected_sum) ? 1U : 0U;
}
#endif

/**
 * @brief  初始化资源包加载器（在 P25Q64_Init() 之后调用）。
 * @param  无。
 * @retval 无。
 * @note   仅复位状态机，不改变 DMA 接收方向；若 Flash 未识别成功，
 *         GetLimitAddr() 会返回 0，后续写入将直接报越界错误。
 */
void FlashLoader_Init(void)
{
  s_state = FLASH_LOADER_STATE_IDLE;
  FlashLoader_ResetCursor();
  /* 外挂 Flash 已初始化完成，此时才打开 USART1_RX DMA，避免开机阶段丢包 */
  BSP_USART_StartRx();
  APP_LOG_INFO("[FLASH_LOADER] ready, base=0x%06lX max=%luKB timeout=%lums\r\n",
               (unsigned long)FLASH_LOADER_BASE_ADDR,
               (unsigned long)(FLASH_LOADER_MAX_SIZE / 1024UL),
               (unsigned long)FLASH_LOADER_END_TIMEOUT_MS);
}

/**
 * @brief  主循环周期调用：取走 DMA 收满的数据块并写入外挂 Flash。
 * @param  无。
 * @retval 无。
 * @note   调用位置应在主循环靠前处，避免 UI 阻塞绘制拖慢消费导致 DMA 溢出；
 *         空闲超时后自动结束本包并打印结果，无需 MCU 复位即可继续发送下一包。
 */
void FlashLoader_Process(void)
{
  const uint8_t *buf;
  uint16_t len;

  if (s_state == FLASH_LOADER_STATE_ERROR)
  {
    return; /* 错误状态停止消费，等待外部调用 FlashLoader_Reset() 恢复 */
  }

  /* 尽可能把 DMA 已收满的块全部写入 Flash */
  while (BSP_USART_TakeRxChunk(&buf, &len) == true)
  {
    if ((s_state == FLASH_LOADER_STATE_IDLE) || (s_state == FLASH_LOADER_STATE_DONE))
    {
      /* 新包首块：复位写光标与统计，从 BASE 重新覆盖写入 */
      FlashLoader_ResetCursor();
      s_state = FLASH_LOADER_STATE_RECEIVING;
      APP_LOG_INFO("[FLASH_LOADER] START base=0x%06lX\r\n",
                   (unsigned long)FLASH_LOADER_BASE_ADDR);
    }

    /* 接收期间若出现缓冲溢出或串口错误，说明 bin 已不完整，立即停止写入 */
    if ((BSP_USART_GetRxOverrunCount() != 0U) || (BSP_USART_GetRxErrorCount() != 0U))
    {
      APP_LOG_ERROR("[FLASH_LOADER] ABORT: rx overrun=%lu err=%lu\r\n",
                    (unsigned long)BSP_USART_GetRxOverrunCount(),
                    (unsigned long)BSP_USART_GetRxErrorCount());
      s_state = FLASH_LOADER_STATE_ERROR;
      return;
    }

    FlashLoader_WriteChunk(buf, len);
    if (s_state == FLASH_LOADER_STATE_ERROR)
    {
      return;
    }
  }

  /* 接收中且连续超过空闲超时没有新数据，说明 PC 已发完整个 bin */
  if (s_state == FLASH_LOADER_STATE_RECEIVING)
  {
    uint32_t now = HAL_GetTick();
    if ((now - s_last_data_tick) >= FLASH_LOADER_END_TIMEOUT_MS)
    {
      FlashLoader_FinishSession();
    }
  }
}

/**
 * @brief  手动复位加载器状态机，允许重新烧录资源包。
 * @param  无。
 * @retval 无。
 * @note   错误状态下必须调用本函数才能恢复；正常 DONE 状态下新数据会自动开始新包。
 */
void FlashLoader_Reset(void)
{
  s_state = FLASH_LOADER_STATE_IDLE;
  FlashLoader_ResetCursor();
  APP_LOG_INFO("[FLASH_LOADER] reset\r\n");
}

/**
 * @brief  获取当前加载器状态。
 * @param  无。
 * @retval FlashLoaderState 状态枚举。
 */
FlashLoaderState FlashLoader_GetState(void)
{
  return s_state;
}

/**
 * @brief  获取本包已写入 Flash 的字节数。
 * @param  无。
 * @retval 字节数。
 */
uint32_t FlashLoader_GetWrittenBytes(void)
{
  return s_written_bytes;
}

/**
 * @brief  获取本包写入数据的累加校验和。
 * @param  无。
 * @retval 32 位累加和，可与 PC 端 bin 文件累加和对照。
 */
uint32_t FlashLoader_GetLastChecksum(void)
{
  return s_checksum;
}

#else /* !(BSP_P25Q64_ENABLED && BSP_FLASH_LOADER_ENABLED) */

/* 外挂 Flash 或串口烧录开关被编译时关闭时提供空实现，保证链接不报错；
 * 注意 FlashLoader_Init() 不会调用 BSP_USART_StartRx()，RX DMA 与中断保持关闭。 */
void FlashLoader_Init(void) {}
void FlashLoader_Process(void) {}
void FlashLoader_Reset(void) {}
FlashLoaderState FlashLoader_GetState(void) { return FLASH_LOADER_STATE_ERROR; }
uint32_t FlashLoader_GetWrittenBytes(void) { return 0U; }
uint32_t FlashLoader_GetLastChecksum(void) { return 0U; }

#endif /* BSP_P25Q64_ENABLED && BSP_FLASH_LOADER_ENABLED */
