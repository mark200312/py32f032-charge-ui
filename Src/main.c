#include "main.h"          /* 提供 HAL、System_Init()、APP_ErrorHandler() 等公共声明。 */
#include "app_ui.h"        /* 提供三个物理端口的数据快照更新和 LCD 页面状态机接口。 */
#include "hy5534.h"        /* 提供两颗 HY5334 的 MP 事件、Reg73、完整采样和状态定义。 */
#include "adc.h"           /* 提供 PA9/PA10 分流器采样及芯片 2 的 C2/A1 数据拆分接口。 */
#include "ntc.h"           /* 提供 NTC 温度采样、换算、阈值判断和状态查询接口。 */
#include "power_allocator.h" /* 提供三口功率表、充电模式以及 PDO 功率应用接口。 */
#include "touch_key.h"     /* 提供单触摸按键的短按、双击和长按手势扫描接口。 */
#include "flash_loader.h"  /* 提供串口 bin 资源包 -> 外挂 Flash 的接收与写入状态机。 */

/* 外挂 Flash 一次性自检开关：验证完成后改为 0，避免每次上电反复擦写同一扇区。 */
#define APP_FLASH_SELFTEST_ENABLE   0

#if BSP_P25Q64_ENABLED && APP_FLASH_SELFTEST_ENABLE
#define APP_FLASH_TEST_LEN   300U                                              /* 跨页写入长度，覆盖页边界。 */
static uint8_t s_flash_test_wr[APP_FLASH_TEST_LEN];  /* 待写入的测试图案。 */
static uint8_t s_flash_test_rd[APP_FLASH_TEST_LEN];  /* 回读缓冲。 */
static void APP_P25Q64SelfTest(void);                /* 擦除→写入→回读→比对自检。 */
#endif

/* 以下静态函数只在本文件内部使用，前置声明让 main() 可以放在函数实现之前。 */
static void APP_SystemClockConfig(void); /* 配置 HSI、PLL、AHB 和 APB，产生 72MHz 系统时钟。 */
static void APP_HY5334Process(void);     /* 处理真实 MP 插拔事件和 500ms 周期采样。 */
static void APP_TouchKeyProcess(void);   /* 把触摸手势转换成 UI 页面事件。 */
static void APP_UpdatePortUI(HY5334_Chip chip, const HY5334_Data *data,
                             HY5334_Status status); /* 把芯片数据映射为 C1/C2/A1 显示数据。 */

/**
 * @brief  程序入口，完成统一初始化后循环调度充电芯片采样和界面刷新。
 * @param  无，MCU 复位后由启动文件调用。
 * @retval int 嵌入式程序正常运行时不会返回。
 */
int main(void)
{
  /* 先统一初始化时钟、串口、HY5334、功率策略、按键、ADC、LCD 和 UI。 */
  System_Init();

  /* 上一次 NTC 温度采样的系统 tick，用于形成 500ms 采样周期。 */
  uint32_t ntc_last_tick = 0U;

  /* 固件的主循环永久运行，所有周期业务都在这里协作式调度。 */
  while (1)
  {
#if BSP_FLASH_LOADER_ENABLED
    /* 第零步：优先消费 USART1 DMA 收满的资源包数据块并写入外挂 Flash。
     * 放在主循环最前面，避免后续 LCD 阻塞绘制拖慢消费导致 DMA 双缓冲溢出。
     * 仅在 Inc/main.h 打开烧录开关时编译，日常调试时完全不参与主循环。 */
    FlashLoader_Process();
#endif

    /* 第一步：处理 HY5334 插拔事件、PDO 功率配置、完整采样和串口日志。 */
    APP_HY5334Process();

    /* 按键采样已在 SysTick 中断中严格按 10ms 执行，主循环只取事件并打印日志，
     * 不再受空闲动画页阻塞 SPI 发送的影响。 */
    APP_TouchKeyProcess();

    /* 第二步：一次 每 500ms 采集NTC 温度，更新滤波值和过温等级。 */
    {
      uint32_t now_tick = HAL_GetTick(); /* 本轮统一时间戳，避免多次读取造成周期抖动。 */
      if ((now_tick - ntc_last_tick) >= 500U)
      {
        ntc_last_tick = now_tick; /* 记录本次采样时刻。 */
        NTC_Update();             /* 单次约 2ms，只更新状态和日志，不修改充电配置。 */
      }
    }

    /* 第三步：同步完成页面区域的阻塞 SPI 绘制，并提交下一批页面命令。 */
    AppUI_Process();

    /* 无页面绘制时形成约 1ms 的协作式主循环节拍。 */
    HAL_Delay(1U);
  }
}



/**
 * @brief  按依赖顺序完成系统全部初始化。
 * @param  无。
 * @retval 无。
 * @note   初始化顺序：HAL/SysTick -> 系统时钟 -> printf 串口 ->
 *         双路 HY5334 -> LCD 与直接绘图 UI。
 *         后续新增外设初始化也应统一放在本函数中，不要散放到 main()。
 */
void System_Init(void)
{
  /* 复位 HAL 外设状态并启动 1ms SysTick，HAL_GetTick()/HAL_Delay() 都依赖它。 */
  HAL_Init();

  /* 在配置任何高速外设前建立 72MHz 时钟，保证后续波特率和 SPI 时序正确。 */
  APP_SystemClockConfig();

  /* 按 BSP_USART_BAUDRATE 初始化调试串口，日志最终经 fputc() 从 PA7 输出。 */
  BSP_USART_Init(BSP_USART_BAUDRATE);
  /* 串口可用后立即打印启动标记，用于区分 MCU 复位和串口重新连接。 */
  APP_LOG_INFO("[SYS] boot start\r\n");

  /* 初始化两路软件 I2C、MP1/MP2 引脚和 EXTI2_3 插拔中断。 */
  if (HY5334_Init() != HY5334_STATUS_OK)
  {
    /* 任一路底层 I2C 初始化失败都会进入这里；保留日志但不静默忽略。 */
    APP_LOG_ERROR("[SYS] HY5334 dual I2C init failed\r\n");
  }
  else
  {
    /* 两路总线及 MP 中断均初始化成功后打印一次完成信息。 */
    APP_LOG_INFO("[SYS] HY5334 dual I2C init ok\r\n");
  }

  /* 默认选择全速模式并清空在位状态，不在这里访问 HY5334 寄存器。 */
  PowerAllocator_Init();

  /* 初始化单键消抖/手势状态；当前默认禁用 GPIO，避免占用尚未确认的引脚。 */
  BSP_TouchKey_Init();

  /* 配置 PA9=CSPX、PA10=CSNX，为芯片 2 的 A1 分流器差分采样做准备。 */
  if (BSP_ADC_Init() != BSP_ADC_STATUS_OK)
  {
    /* ADC 初始化失败时只报告错误，后续拆分流程会避免伪造 C2/A1 数据。 */
    APP_LOG_ERROR("[SYS] ADC PA9/PA10 init failed\r\n");
  }
  else
  {
    /* ADC 和对应模拟引脚均已配置完成。 */
    APP_LOG_INFO("[SYS] ADC PA9/PA10 init ok\r\n");
    /* NTC 软件状态只清缓存，必须等 ADC 初始化成功后再调用。 */
    NTC_Init();
    APP_LOG_INFO("[SYS] NTC init ok\r\n");
  }

  /* 外部 SPI Flash 仅在 BSP_P25Q64_ENABLED=1 时初始化；当前工程已置 1 并启用上电自检。 */
#if BSP_P25Q64_ENABLED
  P25Q64_Init();
#if APP_FLASH_SELFTEST_ENABLE
  APP_P25Q64SelfTest();  /* 上电验证外挂 Flash 的擦除、写入与回读。 */
#endif
#if BSP_FLASH_LOADER_ENABLED
  /* 初始化串口 bin 资源包加载器（依赖 P25Q64_Init() 已完成芯片识别），
   * 内部会调用 BSP_USART_StartRx() 打开 RX DMA；日常调试必须保持开关为 0。 */
  FlashLoader_Init();
#endif
#endif

  /* 最后初始化 LCD 和页面状态机，并从上电 Logo 开始执行首次全屏绘制。 */
  AppUI_Init();
  /* 所有初始化步骤已调度完成，后续周期数据由主循环持续输出。 */
  APP_LOG_INFO("[SYS] init done\r\n");
}

#if BSP_P25Q64_ENABLED && APP_FLASH_SELFTEST_ENABLE
/**
 * @brief  外挂 Flash 读写自检：擦除最后扇区 → 写入跨页数据 → 回读比对。
 * @param  无。
 * @retval 无。
 * @note   仅上电执行一次，结果通过串口日志输出；验证完成后把
 *         APP_FLASH_SELFTEST_ENABLE 改为 0，避免反复擦写同一扇区。
 */
static void APP_P25Q64SelfTest(void)
{
  uint32_t id = 0U;          /* JEDEC ID。 */
  uint32_t test_addr;        /* 按实际识别到的芯片容量计算最后扇区内的非对齐起点。 */
  uint32_t i;                /* 循环下标。 */
  uint32_t mismatch = 0U;    /* 比对不一致的字节数。 */
  uint32_t first_bad = 0U;   /* 第一个不一致的位置。 */
  uint8_t  erased_ok = 1U;   /* 擦除后目标区域是否全为 0xFF。 */

  /* 1. 先读 JEDEC ID，确认 SPI 链路与芯片型号。 */
  if (P25Q64_ReadID(&id) == 0U)
  {
    APP_LOG_ERROR("[FLASH] selftest aborted: unsupported JEDEC ID, id=0x%06lX\r\n",
                  (unsigned long)id);
    return;
  }

  /* 1.1 按实际芯片容量（8MB 或 2MB）选择最后扇区内的非对齐测试地址（0x7F为奇数偏移）。 */
  test_addr = P25Q64_GetTotalSize() - P25Q64_SECTOR_SIZE + 0x7FU;

  /* 2. 生成固定图案；首两字节设为 0x00/0xFF，覆盖全 0 与全 1 边界。 */
  for (i = 0U; i < APP_FLASH_TEST_LEN; i++)
  {
    s_flash_test_wr[i] = (uint8_t)((i * 13U) + 0x3CU);
  }
  s_flash_test_wr[0] = 0x00U;
  s_flash_test_wr[1] = 0xFFU;

  /* 3. 擦除目标扇区（NOR Flash 写前必须先擦除）。 */
  P25Q64_SectorErase(test_addr);

  /* 4. 回读擦除结果，确认目标区域全为 0xFF。 */
  P25Q64_Read(test_addr, s_flash_test_rd, APP_FLASH_TEST_LEN);
  for (i = 0U; i < APP_FLASH_TEST_LEN; i++)
  {
    if (s_flash_test_rd[i] != 0xFFU)
    {
      erased_ok = 0U;
      break;
    }
  }
  if (erased_ok == 0U)
  {
    APP_LOG_ERROR("[FLASH] erase check failed, offset=%lu value=0x%02X\r\n",
                  (unsigned long)i, (unsigned int)s_flash_test_rd[i]);
  }
  else
  {
    APP_LOG_INFO("[FLASH] sector erase ok, addr=0x%06lX len=%u\r\n",
                 (unsigned long)test_addr, (unsigned int)APP_FLASH_TEST_LEN);
  }

  /* 5. 写入测试图案（非对齐、跨页，验证分页写入逻辑）。 */
  P25Q64_Write(test_addr, s_flash_test_wr, APP_FLASH_TEST_LEN);

  /* 6. 回读并逐字节比对。 */
  P25Q64_Read(test_addr, s_flash_test_rd, APP_FLASH_TEST_LEN);
  for (i = 0U; i < APP_FLASH_TEST_LEN; i++)
  {
    if (s_flash_test_rd[i] != s_flash_test_wr[i])
    {
      if (mismatch == 0U) first_bad = i;
      mismatch++;
    }
  }

  /* 7. 打印前 8 字节写/读对照，便于肉眼核对。 */
  APP_LOG_INFO("[FLASH] wr[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\r\n",
               (unsigned int)s_flash_test_wr[0], (unsigned int)s_flash_test_wr[1],
               (unsigned int)s_flash_test_wr[2], (unsigned int)s_flash_test_wr[3],
               (unsigned int)s_flash_test_wr[4], (unsigned int)s_flash_test_wr[5],
               (unsigned int)s_flash_test_wr[6], (unsigned int)s_flash_test_wr[7]);
  APP_LOG_INFO("[FLASH] rd[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\r\n",
               (unsigned int)s_flash_test_rd[0], (unsigned int)s_flash_test_rd[1],
               (unsigned int)s_flash_test_rd[2], (unsigned int)s_flash_test_rd[3],
               (unsigned int)s_flash_test_rd[4], (unsigned int)s_flash_test_rd[5],
               (unsigned int)s_flash_test_rd[6], (unsigned int)s_flash_test_rd[7]);

  /* 8. 汇总结果。 */
  if ((mismatch == 0U) && (erased_ok != 0U))
  {
    APP_LOG_INFO("[FLASH] selftest PASS, addr=0x%06lX len=%u\r\n",
                 (unsigned long)test_addr, (unsigned int)APP_FLASH_TEST_LEN);
  }
  else
  {
    APP_LOG_ERROR("[FLASH] selftest FAIL, mismatch=%lu first_bad=%lu (wr=0x%02X rd=0x%02X)\r\n",
                  (unsigned long)mismatch,
                  (unsigned long)first_bad,
                  (unsigned int)s_flash_test_wr[first_bad],
                  (unsigned int)s_flash_test_rd[first_bad]);
  }
}
#endif

/**
 * @brief  将触摸按键手势转换为 UI 页面事件。
 * @param  无。
 * @retval 无。
 * @note   单击=NEXT，双击=SELECT，长按=SETTINGS；具体含义由 UI 按当前页面解释。
 *         无事件时不调用 UI。
 */
static void APP_TouchKeyProcess(void)
{
  /* 先把中断期间缓存的边沿/手势日志打印出来，再取一个完成的手势分发。 */
  BSP_TouchKeyEvent event;

  BSP_TouchKey_FlushLogs();
  event = BSP_TouchKey_PopEvent();

  /* 在这里统一完成“硬件手势 -> UI 语义”的转换，避免按键驱动依赖页面实现。 */
  switch (event)
  {
    case BSP_TOUCH_KEY_EVENT_SHORT:
      /* 单击：空闲进齿轮页、模式页切换选项、充电体系逐级进入子页面。 */
      AppUI_HandleEvent(APP_UI_EVENT_NEXT);
      break; /* 当前手势已处理，禁止继续落入其他分支。 */

    case BSP_TOUCH_KEY_EVENT_DOUBLE:
      /* 双击只在模式页确认当前临时模式，其他页面由 UI 屏蔽。 */
      AppUI_HandleEvent(APP_UI_EVENT_SELECT);
      break;

    case BSP_TOUCH_KEY_EVENT_LONG:
      /* 长按只在齿轮页进入模式页，其他页面由 UI 屏蔽。 */
      AppUI_HandleEvent(APP_UI_EVENT_SETTINGS);
      break;

    case BSP_TOUCH_KEY_EVENT_NONE:
    default:
      /* 没有手势或出现未知枚举时保持当前页面，不执行任何动作。 */
      break;
  }
}


/**
 * @brief  将芯片采样结果拆分并同步到 C1、C2、A1 三个 UI 物理端口。
 * @param  chip   当前完成读取的 HY5334 芯片编号。
 * @param  data   芯片总线快照；芯片 2 在 A 口插入时包含 A+C 总电流和总功率。
 * @param  status 芯片读取状态，用于同步显示未插入或读取错误。
 * @retval 无。
 * @note   芯片 1 只有一个 C 口，直接更新 C1；芯片 2 根据 RegC1 判断：
 *         仅 C 口时直接更新 C2，A 口插入时先执行 ADC 采样，再拆分 C2/A1。
 *         ADC 失败时 A1 显示错误；若 C2 同时插入，C2 也显示错误，避免把
 *         未减去 A 口的总线数据误当作 C 口独立数据。
 */
static void APP_UpdatePortUI(HY5334_Chip chip, const HY5334_Data *data,
                             HY5334_Status status)
{
  /* 芯片 1 只对应独立 C1，chip 枚举值可直接映射到 UI 的 C1 索引。 */
  if (chip != HY5334_CHIP_2)
  {
    /* 原样转交电压、电流、功率和读取状态，不需要 ADC 或数据减法。 */
    AppUI_UpdatePort(chip, data, status);
    return; /* 芯片 1 已处理完成，不能继续进入芯片 2 的混合口流程。 */
  }

  /* 执行到这里说明是共享测量总线的芯片 2，需要同时维护 C2 和 A1。 */
  if ((status != HY5334_STATUS_OK) || (data == NULL) || (data->valid == 0U))
  {
    /* 读取失败、空指针或快照无效时，两个逻辑端口使用同一个错误/拔出状态。 */
    AppUI_UpdatePort(chip, data, status); /* 更新 C2。 */
    AppUI_UpdateAPort(data, status);      /* 更新 A1，避免残留上一次有效数据。 */
    return;
  }

  /* Reg73 没有 A 口在位时，芯片 2 的总线测量值可直接视为 C2 数据。 */
  if (!HY5334_PORT_HAS_A(data->port_attach))
  {
    AppUI_UpdatePort(chip, data, status); /* C2 使用芯片 2 原始快照。 */
    /* A1 明确未插入，因此不保留旧电压、电流、功率或充电状态。 */
    AppUI_UpdateAPort(NULL, HY5334_STATUS_NOT_ATTACHED);
    return;
  }

  /* A1 在位时建立局部拆分上下文，避免增加文件级 RAM 和跨函数数据耦合。 */
  {
    BSP_ADC_Sample adc_sample; /* 保存 PA9/PA10 原始 ADC、差分电压和 A1 电流。 */
    HY5334_Data a_data;        /* 输出拆分后的 A1 独立显示数据。 */
    HY5334_Data c_data;        /* 输出扣除 A1 后的 C2 独立显示数据。 */
    BSP_ADC_Status adc_status; /* 串联保存 ADC 采样及后续拆分的状态码。 */

    /* 先读取 A1 分流器电流；只有采样成功才有依据拆分芯片 2 的总电流。 */
    adc_status = BSP_ADC_ReadA(&adc_sample);
    if (adc_status == BSP_ADC_STATUS_OK)
    {
      /* A1=ADC 电流×芯片电压；C2=芯片总量-A1，函数内部处理饱和和有效性。 */
      adc_status = BSP_ADC_SplitMixedPort(data, adc_sample.current_ma,
                                          data->voltage_mv,
                                          &a_data, &c_data);
    }

    if (adc_status != BSP_ADC_STATUS_OK)
    {
      /* 无法得到 A1 电流时，芯片总量不能冒充 C2 独立量，因此标记量程/数据错误。 */
      c_data = *data; /* 先复制原始快照，保留寄存器和协议信息供错误页诊断。 */
      /* C2 是否物理在位仍由 RegC1 解码的 C 位决定，不能通过电流大小猜测。 */
      c_data.port_attach = HY5334_PORT_HAS_C(data->port_attach) ?
                           HY5334_PORT_C : HY5334_PORT_NONE;
      /* C2 在位时用 RANGE 提示拆分失败；C2 不在位时只保留其正常未插入状态。 */
      AppUI_UpdatePort(chip, &c_data,
                       HY5334_PORT_HAS_C(data->port_attach) ?
                       HY5334_STATUS_RANGE : HY5334_STATUS_OK);
      /* A1 已知插入但无法测得可靠数据，因此明确显示 RANGE 而不是 STANDBY。 */
      AppUI_UpdateAPort(NULL, HY5334_STATUS_RANGE);
      /* 输出具体 ADC/拆分状态码，便于上板区分采样失败和计算范围错误。 */
      APP_LOG_ERROR("[ADC] A1 sample/split failed, status=%u\r\n",
                    (unsigned int)adc_status);
      return;
    }

    /* 拆分函数只计算数值，不推断插拔；这里根据已确认的 Reg73 补齐物理状态。 */
    a_data.attached = 1U;               /* 能进入本流程说明 A1 已由 Reg73 确认在位。 */
    a_data.port_attach = HY5334_PORT_A; /* A1 快照只标记 A 口。 */
    /* C2 可能为 A+C 双口，也可能仅 A 口，因此分别设置 C 或 NONE。 */
    c_data.port_attach = HY5334_PORT_HAS_C(data->port_attach) ?
                         HY5334_PORT_C : HY5334_PORT_NONE;

    /* 拆分成功后才把两份独立数据同时提交给 UI，避免显示未扣除的总线总量。 */
    AppUI_UpdatePort(chip, &c_data, HY5334_STATUS_OK); /* 更新 C2。 */
    AppUI_UpdateAPort(&a_data, HY5334_STATUS_OK);      /* 更新 A1。 */
  }
}

/**
 * @brief  统一处理全部 HY5334 芯片的事件采样、周期采样和结果输出。
 * @param  无。
 * @retval 无。
 * @note   MP 插拔事件触发立即采样，同时每 500 ms 主动刷新全部芯片；
 *         每颗芯片均通过统一的 HY5334_ReadData() 接口读取，读取结果同步
 *         更新到 UI，并根据状态输出测量数据、拔出事件或错误日志。
 */
static void APP_HY5334Process(void)
{
  /* 上一次周期采样的时间戳；static 保证退出本函数后数值仍然保留。 */
  static uint32_t last_sample_tick = 0U;
  /* 原子取出并清除 EXTI 累积的 MP 事件，避免同一边沿被重复处理。 */
  uint8_t pending_events = HY5334_GetAndClearMPEvents();
  /* 单独保存真实 MP 边沿；pending_events 后续还会加入周期采样标志。 */
  uint8_t mp_events = pending_events;
  /* 读取当前 1ms 系统时基，用于无符号回绕安全的 500ms 周期判断。 */
  uint32_t now = HAL_GetTick();

  /* 到达 500ms 周期时，让两颗芯片都进入本次处理，但不伪装成真实 MP 事件。 */
  if ((now - last_sample_tick) >= 500U)
  {
    last_sample_tick = now; /* 固定本次周期起点，防止每轮主循环重复触发。 */
    pending_events |= HY5334_MP_EVENT_1 | HY5334_MP_EVENT_2;
  }

  /* 依次处理芯片 1 和芯片 2；COUNT 作为结束哨兵，本身不是有效芯片。 */
  for (HY5334_Chip chip = HY5334_CHIP_1; chip < HY5334_CHIP_COUNT;
       chip = (HY5334_Chip)(chip + 1))
  {
    /* 把当前芯片编号映射到各自的 MP 事件位，避免读写另一颗芯片的事件。 */
    uint8_t chip_event = (chip == HY5334_CHIP_1) ?
                         HY5334_MP_EVENT_1 : HY5334_MP_EVENT_2;
    HY5334_Data data;       /* 接收当前芯片完整测量、协议和物理端口快照。 */
    HY5334_Status status;   /* 保存完整采样结果，供功率模块、UI 和日志共同使用。 */

    /* 当前芯片既没有真实 MP 事件，也不在 500ms 周期任务中，本轮直接跳过。 */
    if ((pending_events & chip_event) == 0U)
    {
      continue;
    }

    /* 只有真实 MP 边沿才执行这里的轻量 Reg73/RegC1 和 PDO 配置流程。 */
    if ((mp_events & chip_event) != 0U)
    {
      HY5334_PortState port_state;       /* 保存 MP 高低、Reg73 原值和 A/C 解码结果。 */
      HY5334_Status port_status;         /* 保存轻量端口状态读取结果。 */
      HY5334_Status allocator_status;    /* 保存新插口组合及 PDO 功率写入结果。 */

      /* 先读Reg73/RegC1并更新功率计划，尽量缩短MP拉高后的PDO配置延迟。 */
      port_status = HY5334_ReadPortState(chip, &port_state);
      /* NOT_ATTACHED 也会进入功率模块，用于清除旧端口并重新分配其他端口。 */
      allocator_status = PowerAllocator_UpdatePortState(chip, &port_state,
                                                        port_status);
      /* 端口读取本身成功但 PDO 应用失败时打印芯片编号和具体错误。 */
      if ((port_status == HY5334_STATUS_OK) &&
          (allocator_status != HY5334_STATUS_OK))
      {
        APP_LOG_ERROR("[PWR] event apply failed, chip=%u status=%u\r\n",
                      (unsigned int)(chip + 1), (unsigned int)allocator_status);
      }
      /* Reg73/RegC1和PDO流程结束后才输出详情，避免占用150ms配置窗口。 */
      APP_LOG_INFO("[HY%u] MP event REG73=0x%02X REGC1=0x%02X PORT=%u port_status=%u pdo_status=%u\r\n",
                   (unsigned int)(chip + 1), (unsigned int)port_state.device_status_reg,
                   (unsigned int)port_state.port_status_reg,
                   (unsigned int)port_state.port_attach, (unsigned int)port_status,
                   (unsigned int)allocator_status);
    }

    /* 无论事件采样还是周期采样，都读取同一份完整快照供后续 UI 和日志使用。 */
    status = HY5334_ReadData(chip, &data);

    /* 周期采样才在这里同步功率状态，并在上次写失败时按原策略重试。 */
    if ((mp_events & chip_event) == 0U)
    {
      /* 此接口只维护 active 模式，不会因用户刚选择新模式就越过 MP 配置窗口。 */
      HY5334_Status allocator_status = PowerAllocator_UpdateChip(chip, &data,
                                                                  status);
      /* 完整采样成功但功率重试失败时记录日志；采样失败由原状态码另行报告。 */
      if ((status == HY5334_STATUS_OK) &&
          (allocator_status != HY5334_STATUS_OK))
      {
        APP_LOG_ERROR("[PWR] sample apply failed, chip=%u status=%u\r\n",
                      (unsigned int)(chip + 1), (unsigned int)allocator_status);
      }
    }

    /* 把芯片数据映射成物理 C1/C2/A1，再由 UI 自己判断是否需要局部刷新。 */
    APP_UpdatePortUI(chip, &data, status);

    /* 根据完整采样结果输出不同日志，成功时同时打印测量值和协议状态。 */
    if (status == HY5334_STATUS_OK)
    {
      /* 查询该 PDO 位置的"充电器广播上限（CAP）"，与手机请求（REQ）并列打印：
         CAP 是我们写入芯片的宣告能力，REQ 是手机实际请求，协议约束 REQ ≤ CAP，
         两者对照可快速判断电流异常来自宣告侧还是来自手机侧；无效时打印 0。 */
      uint32_t cap_voltage_mv = 0U;
      uint32_t cap_current_ma = 0U;
      (void)PowerAllocator_GetAdvertisedCap(chip, data.requested_position,
                                            &cap_voltage_mv, &cap_current_ma);
      /* 协议显示：默认用 RegC3/RegC6 解码；若手机选了 PPS（请求位置 6/7），
         RegC3 的 pd_lock 同样会置位导致 ProtocolText 输出 "PD"，无法区分普通 PD
         与 PPS，因此这里按请求位置强制显示 "PPS"，便于一眼看出是否走了 PPS。 */
      const char *proto_text = HY5334_ProtocolText(&data);
      if ((data.requested_position == 6U) || (data.requested_position == 7U))
      {
        proto_text = "PPS";
      }
      /* 日志字段依次为电压、电流、功率、协议、广播上限 CAP、手机请求 REQ 等。 */
      APP_LOG_INFO("[HY%u] V=%lu.%03luV I=%lu.%03luA P=%lu.%03luW PROTO=%s "
                   "CAP=%lu.%03luV/%lu.%03luA "
                   "REQ=%lu.%03luV/%lu.%03luA PDO=%u PORT=%u REG73=0x%02X "
                   "REGC1=0x%02X REGC3=0x%02X QC=%u FCP=%u\r\n",
             (unsigned int)(chip + 1),                    /* 日志芯片编号从 1 开始。 */
             (unsigned long)(data.voltage_mv / 1000U),    /* 电压整数部分，单位 V。 */
             (unsigned long)(data.voltage_mv % 1000U),    /* 电压三位小数，保留 mV 分辨率。 */
             (unsigned long)(data.current_ma / 1000U),    /* 电流整数部分，单位 A。 */
             (unsigned long)(data.current_ma % 1000U),    /* 电流三位小数，保留 mA 分辨率。 */
             (unsigned long)(data.power_mw / 1000U),      /* 功率整数部分，单位 W。 */
             (unsigned long)(data.power_mw % 1000U),      /* 功率三位小数，保留 mW 分辨率。 */
             proto_text,                                  /* 协议名称：PPS 时显示 "PPS"。 */
             (unsigned long)(cap_voltage_mv / 1000U),     /* 广播电压上限整数部分，单位 V。 */
             (unsigned long)(cap_voltage_mv % 1000U),     /* 广播电压上限三位小数，mV 分辨率。 */
             (unsigned long)(cap_current_ma / 1000U),     /* 广播电流上限整数部分，单位 A。 */
             (unsigned long)(cap_current_ma % 1000U),     /* 广播电流上限三位小数，mA 分辨率。 */
             (unsigned long)(data.requested_voltage_mv / 1000U), /* PD 请求电压整数部分。 */
             (unsigned long)(data.requested_voltage_mv % 1000U), /* PD 请求电压三位小数。 */
             (unsigned long)(data.requested_current_ma / 1000U), /* PD 请求电流整数部分。 */
             (unsigned long)(data.requested_current_ma % 1000U), /* PD 请求电流三位小数。 */
             (unsigned int)data.requested_position,       /* 已请求 PDO 的位置编号。 */
             (unsigned int)data.port_attach,              /* RegC1解码后的A/C在线组合。 */
             (unsigned int)data.device_status_reg,        /* Reg73 原始值，便于核对位定义。 */
             (unsigned int)data.port_status_reg,          /* RegC1 端口状态原始值。 */
             (unsigned int)data.protocol_status_reg,      /* RegC3 协议状态原始值。 */
             (unsigned int)HY5334_QC_MODE(data.protocol_detail_reg), /* QC 模式解码。 */
             (unsigned int)HY5334_FCP_MODE(data.protocol_detail_reg));/* FCP 模式解码。 */
    }
    else if (status == HY5334_STATUS_NOT_ATTACHED)
    {
      /* MP 低表示没有允许访问芯片的插入事件，驱动按约定跳过 I2C。 */
      APP_LOG_INFO("[HY%u] MP low, no attach, I2C skipped\r\n",
                   (unsigned int)(chip + 1));
    }
    else
    {
      /* 其他状态均为初始化、参数、I2C 或数据范围错误，直接输出状态码定位。 */
      APP_LOG_ERROR("[HY%u] read failed, status=%u\r\n",
                    (unsigned int)(chip + 1), (unsigned int)status);
    }
  }
}


/**
 * @brief  配置系统振荡器、PLL 以及 AHB/APB 总线时钟。
 * @param  无。
 * @retval 无。
 */
static void APP_SystemClockConfig(void)
{
  /* 振荡器配置结构体先整体清零，保证未被本函数赋值的字段保持 HAL 默认值。 */
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  /* 系统/AHB/APB 时钟配置结构体同样清零，避免栈上随机值影响时钟切换。 */
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /* 第一部分：指定本次允许配置的振荡器，并设置各振荡器的启停状态。 */
  /* HSI 是内部高速时钟，将作为 PLL 输入；LSI 字段一并纳入本次 HAL 配置。 */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI |
                                     RCC_OSCILLATORTYPE_LSI;
#if defined(RCC_HSE_SUPPORT)
  /* 器件支持 HSE 时把外部高速晶振纳入配置，但下面仍明确保持 HSE 关闭。 */
  RCC_OscInitStruct.OscillatorType |= RCC_OSCILLATORTYPE_HSE;
#endif /* RCC_HSE_SUPPORT */
#if defined(RCC_LSE_SUPPORT)
  /* 器件支持 LSE 时纳入外部低速晶振配置，本方案不使用 RTC 外部晶振。 */
  RCC_OscInitStruct.OscillatorType |= RCC_OSCILLATORTYPE_LSE;
#endif /* RCC_LSE_SUPPORT */

  RCC_OscInitStruct.HSIState = RCC_HSI_ON; /* 打开内部高速振荡器，作为系统唯一主时钟来源。 */
  RCC_OscInitStruct.HSIDiv = RCC_HSI_DIV1; /* HSI 进入后续 PLL 前不分频，保持原始 8MHz。 */
  /* 选择 HSI 的 8MHz 校准配置，后续 PLL 按 8MHz×9 得到 72MHz。 */
  RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_8MHz;

#if defined(RCC_HSE_SUPPORT)
  RCC_OscInitStruct.HSEState = RCC_HSE_OFF; /* 当前板级时钟方案不使用外部高速晶振。 */
  /* 若以后启用 HSE，还需按实际晶振频率配置 HSEFreq，不能只把 HSE 改为 ON。 */
  /*RCC_OscInitStruct.HSEFreq = RCC_HSE_24_32MHz;*/
#endif /* RCC_HSE_SUPPORT */

  RCC_OscInitStruct.LSIState = RCC_LSI_OFF; /* 当前没有独立看门狗等 LSI 需求，因此关闭低速内部时钟。 */
#if defined(RCC_LSE_SUPPORT)
  RCC_OscInitStruct.LSEState = RCC_LSE_OFF; /* 当前不启用 32.768kHz 外部低速晶振。 */
  /* 启用 LSE 时可按晶振负载能力设置驱动强度，当前保留默认关闭配置。 */
  /*RCC_OscInitStruct.LSEDriver = RCC_LSEDRIVE_MEDIUM;*/
#endif /* RCC_LSE_SUPPORT */

#if defined(RCC_PLL_SUPPORT)
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;      /* 打开 PLL，用倍频产生高速系统时钟。 */
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI; /* PLL 输入选择已经打开的 8MHz HSI。 */
  RCC_OscInitStruct.PLL.PLLMUL = RCC_PLL_MUL9;      /* 9 倍频：8MHz×9=72MHz。 */
  RCC_OscInitStruct.PLL.PLLDiv = RCC_PLL_DIV1;      /* PLL 输出不再分频，SYSCLK 保持 72MHz。 */
#endif /* RCC_PLL_SUPPORT */

  /* 把上述振荡器和 PLL 配置提交给 HAL；失败说明主时钟无法可靠建立。 */
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    /* 时钟失败属于不可恢复错误，进入死循环等待调试器检查。 */
    APP_ErrorHandler();
  }

  /* 第二部分：选择系统时钟来源，并配置 AHB/APB 总线分频。 */
  /* 一次调用同时更新 SYSCLK、HCLK 和 PCLK，保证三类时钟配置保持一致。 */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK |
                                RCC_CLOCKTYPE_SYSCLK |
                                RCC_CLOCKTYPE_PCLK;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK; /* 系统主时钟切换到 72MHz PLL 输出。 */
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;        /* HCLK=SYSCLK/1=72MHz，内核和 DMA 全速运行。 */
  RCC_ClkInitStruct.APBCLKDivider = RCC_HCLK_DIV1;          /* PCLK=HCLK/1=72MHz，APB 外设不分频。 */

  /* 72MHz 下配置 2 个 Flash 等待周期，避免取指速度超过 Flash 允许范围。 */
  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    /* 总线时钟切换失败同样不能继续运行，否则外设时序和指令执行均不可信。 */
    APP_ErrorHandler();
  }
}

/**
 * @brief  不可恢复错误处理，停在此处便于连接调试器定位。
 * @param  无。
 * @retval 无。
 */
void APP_ErrorHandler(void)
{
  /* 故意停在原地，既防止错误配置下继续驱动硬件，也便于调试器查看调用栈。 */
  while (1)
  {
    /* 此处不执行喂狗、刷新或充电操作；如需恢复必须由调试或复位流程处理。 */
  }
}

/* 只有工程启用 USE_FULL_ASSERT 时才编译下面的 HAL 参数断言失败函数。 */
#ifdef USE_FULL_ASSERT
/**
 * @brief  HAL 参数断言失败时报告源文件和行号。
 * @param  file 源文件名。
 * @param  line 断言失败行号。
 * @retval 无。
 */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* file 和 line 已包含出错位置，可在调试器中直接查看；当前实现不主动打印。 */
  /* 需要日志时可启用：printf("Wrong parameters value: file %s on line %d\r\n", file, line)。 */
  while (1)
  {
    /* 与 APP_ErrorHandler() 相同，停住现场供调试器定位错误参数来源。 */
  }
}
#endif /* USE_FULL_ASSERT */

/************************ (C) COPYRIGHT Puya *****END OF FILE******************/
