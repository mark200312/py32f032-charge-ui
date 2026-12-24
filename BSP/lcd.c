#include "lcd.h"
#include "spi.h"
#include "debug_log.h" /* 引入统一日志总开关，不在逐行像素发送路径打印。 */

/*
 * 文件职责：实现 ST7789 显示屏的初始化、显存窗口设置和矩形区域像素写入。
 *
 * 硬件关系：本文件只组织 LCD 命令和像素数据，具体 SPI 片选、D/C 电平、
 *           复位和背光操作由 spi.c 中的 BSP_LCD_xxx() 接口完成。
 * 坐标关系：上层使用 320x170 横屏逻辑坐标，本文件根据 LCD_X/Y_OFFSET 转换为
 *           ST7789 内部 GRAM 坐标，上层无需关心显存偏移。
 * 内存原则：上层提供 RGB565 单行缓冲，本文件用 640 字节静态缓冲做字节序整理后直接发送。
 */

/* ST7789 区域绘图和初始化使用的命令码。 */
#define ST7789_CMD_SLEEP_OUT  0x11U  /* 退出休眠，之后需要等待控制器完成唤醒。 */
#define ST7789_CMD_COLMOD     0x3AU  /* 设置像素格式；当前选用 16bit RGB565 以提升整页刷新速度。 */
#define ST7789_CMD_CASET      0x2AU  /* 设置显存列地址范围，即 X 方向窗口。 */
#define ST7789_CMD_RASET      0x2BU  /* 设置显存行地址范围，即 Y 方向窗口。 */
#define ST7789_CMD_RAMWR      0x2CU  /* 开始按设定窗口连续写入像素数据。 */
#define ST7789_CMD_DISPLAY_ON 0x29U  /* 开启显示输出；放在 GRAM 清黑之后发送，避免上电花屏。 */

/* RGB565 单行发送缓冲：16bit 模式每个像素 2 字节，320 像素共 640 字节（高字节在前）。 */
static uint8_t s_lcd_rgb565_line[LCD_LINE_BUFFER_PIXELS * 2U];

/** 一条 ST7789 初始化命令及其参数，所有条目组成只读初始化表。 */
typedef struct
{
  uint8_t command;      /* 需要发送的 8 位命令码。 */
  uint8_t data_length;  /* data 中有效参数字节数，0 表示无参数命令。 */
  uint8_t data[14];     /* 参数存储区，长度由初始化表中最长 Gamma 命令决定。 */
} LCD_InitCommand;

/*
 * ST7789P3 + BOE 1.9IPS(GV019FBS-N40-1QP0) 厂家初始化序列，日期 2023-02-15。
 * 与厂家文件保持相同命令顺序和参数：0x3A=0x05（16bit RGB565，全工程统一使用 565，
 * 每像素 2 字节，无需任何 565→666 转换）、0xBB=0x16、0xC3=0x13。
 * 在厂家竖屏基础上把 MADCTL 改为 0x60（MV=1），实现 320x170 横屏显示；
 * 横屏窗口为 CASET=0~319、RASET=35~204。
 * 0x35 开启 TE 输出；CASET/RASET/RAMWR 由区域绘图接口按实际窗口动态发送。
 */
static const LCD_InitCommand  lcd_init_sequence[] =
{
  {0xB2U, 5U,  {0x0CU, 0x0CU, 0x00U, 0x33U, 0x33U}},
  {0x35U, 1U,  {0x00U}}, /* 开启 TE 输出，PB2 仅作为输入读取。 */
  {0x36U, 1U,  {0x60U}}, /* 横屏扫描方向：MV=1，MY=1，MX=0。 */
  {0x3AU, 1U,  {0x05U}}, /* 16bit RGB565 像素格式，每像素 2 字节，与上层 UI 色深一致。 */
  {0xB7U, 1U,  {0x55U}}, /* 厂家推荐 VGH=14V、VGL=-10V。 */
  {0xBBU, 1U,  {0x16U}}, /* 厂家 VCOM 参数。 */
  {0xC0U, 1U,  {0x2CU}},
  {0xC2U, 1U,  {0x01U}},
  {0xC3U, 1U,  {0x13U}},
  {0xC6U, 1U,  {0x0FU}}, /* 厂家设置 1 dot。 */
  {0xD0U, 1U,  {0xA7U}},
  {0xD0U, 2U,  {0xA4U, 0xA1U}},
  {0xD6U, 1U,  {0xA1U}}, /* Sleep In 后 Gate 输出为 GND。 */
  {0xE0U, 14U, {0xF0U, 0x06U, 0x0EU, 0x08U, 0x08U, 0x04U, 0x37U,
                0x43U, 0x4CU, 0x36U, 0x12U, 0x12U, 0x2CU, 0x34U}},
  {0xE1U, 14U, {0xF0U, 0x0DU, 0x12U, 0x0CU, 0x0AU, 0x16U, 0x37U,
                0x43U, 0x4CU, 0x39U, 0x14U, 0x15U, 0x2EU, 0x36U}},
  {0x21U, 0U,  {0U}}     /* 开启显示颜色反转，与厂家序列一致；0x29 延后到清黑之后发送。 */
};

/**
 * @brief  设置 ST7789 的列、行地址窗口，并切换到连续写显存状态。
 * @param  x1：窗口左上角的逻辑 X 坐标。
 * @param  y1：窗口左上角的逻辑 Y 坐标。 
 * @param  x2：窗口右下角的逻辑 X 坐标，该坐标包含在窗口内。
 * @param  y2：窗口右下角的逻辑 Y 坐标，该坐标包含在窗口内。
 * @retval HAL_OK 表示窗口设置成功；其他值表示某一步 SPI 通信失败。
 * @note   执行顺序为 CASET 设置 X 范围、RASET 设置 Y 范围、RAMWR 准备写像素。
 * @note   ST7789 的地址参数均为 16 位，并按高字节在前、低字节在后的顺序发送。
 * @note   本函数只负责协议组包，坐标合法性由上层 lcd_draw_area() 统一检查。
 */
static HAL_StatusTypeDef LCD_SetAddressWindow(uint16_t x1, uint16_t y1,
                                              uint16_t x2, uint16_t y2)
{
  HAL_StatusTypeDef status;  /* 保存每条命令或参数发送后的 HAL 执行结果。 */
  uint8_t data[4];           /* 暂存起止地址的 4 个字节，先用于 X，再复用于 Y。 */
  uint16_t ram_x1 = x1 + LCD_X_OFFSET; /* 将窗口起始 X 转换为 ST7789 GRAM 列地址。 */
  uint16_t ram_x2 = x2 + LCD_X_OFFSET; /* 将窗口结束 X 转换为 ST7789 GRAM 列地址。 */
  uint16_t ram_y1 = y1 + LCD_Y_OFFSET; /* 将窗口起始 Y 转换为 ST7789 GRAM 行地址。 */
  uint16_t ram_y2 = y2 + LCD_Y_OFFSET; /* 将窗口结束 Y 转换为 ST7789 GRAM 行地址。 */

  /* 第一步：发送 CASET 命令，通知控制器后面 4 个字节是列地址范围。 */
  status = BSP_LCD_WriteCommand(ST7789_CMD_CASET);
  if (status != HAL_OK) return status; /* 命令发送失败时立即退出，避免继续发送无效参数。 */

  /* 按“起始列高字节、起始列低字节、结束列高字节、结束列低字节”组包。 */
  data[0] = (uint8_t)(ram_x1 >> 8);   /* 取窗口起始列地址的高 8 位。 */
  data[1] = (uint8_t)ram_x1;          /* 取窗口起始列地址的低 8 位。 */
  data[2] = (uint8_t)(ram_x2 >> 8);   /* 取窗口结束列地址的高 8 位。 */
  data[3] = (uint8_t)ram_x2;          /* 取窗口结束列地址的低 8 位。 */
  status = BSP_LCD_WriteDataBuffer(data, 4U); /* 一次发送完整的 X 地址范围。 */
  if (status != HAL_OK) return status; /* X 范围未设置完整时不能继续设置 Y 范围。 */

  /* 第二步：发送 RASET 命令，通知控制器后面 4 个字节是行地址范围。 */
  status = BSP_LCD_WriteCommand(ST7789_CMD_RASET);
  if (status != HAL_OK) return status; /* 行地址命令失败时直接返回原始 HAL 状态。 */

  /* 复用 data 数组，按与列地址相同的大端顺序填写起止行地址。 */
  data[0] = (uint8_t)(ram_y1 >> 8);   /* 取窗口起始行地址的高 8 位。 */
  data[1] = (uint8_t)ram_y1;          /* 取窗口起始行地址的低 8 位。 */
  data[2] = (uint8_t)(ram_y2 >> 8);   /* 取窗口结束行地址的高 8 位。 */
  data[3] = (uint8_t)ram_y2;          /* 取窗口结束行地址的低 8 位。 */
  status = BSP_LCD_WriteDataBuffer(data, 4U); /* 一次发送完整的 Y 地址范围。 */
  if (status != HAL_OK) return status; /* 地址窗口不完整时禁止进入像素写入阶段。 */

  /* 第三步：发送 RAMWR；后续 SPI 数据会按设定窗口从左到右、从上到下写入 GRAM。 */
  return BSP_LCD_WriteCommand(ST7789_CMD_RAMWR);
}

/* 前置声明：该函数定义在 LCD_Init() 之后，需要提前声明供初始化流程调用。 */
static HAL_StatusTypeDef LCD_ClearGramBlack(void);

/**
 * @brief  初始化 SPI2 和屏幕电源，复位 ST7789P3 并发送厂家初始化表。
 * @param  无。
 * @retval HAL_OK 表示所有初始化和配置命令均发送成功；其他值表示 SPI 通信失败。
 * @note   初始化顺序为 SPI 接口、开启 VDD/背光、硬件复位、退出休眠、厂家寄存器表。
 * @note   退出休眠后的 120ms 延时是 ST7789P3 唤醒所需时间，不能随意删除。
 * @note   本函数包含阻塞延时，只应在系统启动阶段调用，不应放入主循环反复执行。
 */
HAL_StatusTypeDef LCD_Init(void)
{
  HAL_StatusTypeDef status; /* 保存 SPI 初始化及每条 LCD 命令的执行结果。 */
  uint32_t i;               /* 厂家初始化表索引，依次处理表中的每一条命令。 */

  /* 先初始化 SPI2 和 LCD 控制引脚，通信接口未就绪时不发送任何控制器命令。 */
  APP_LOG_INFO("[LCD] ST7789P3 init start\r\n"); /* 标记新屏幕初始化入口，便于划分启动日志阶段。 */
  status = BSP_LCD_SPI2_Init();
  if (status != HAL_OK)
  {
    /* SPI2 失败时保留 HAL 状态并停止后续 ST7789 命令。 */
    APP_LOG_ERROR("[LCD] SPI init failed, hal=%u\r\n", (unsigned int)status);
    return status;
  }

  /* Q10 同时给 J1 的 VCC 和 LEDA 供电，必须在发送控制器命令前开启并等待稳定。 */
  BSP_LCD_SetBacklight(1U); /* 低有效：PA8 输出低电平，使 Q10 导通。 */
  HAL_Delay(20U);           /* 给屏幕 VDD 和背光公共电源预留 20ms 稳定时间。 */

  /* 通过 RST 引脚产生完整硬件复位，使 ST7789P3 内部寄存器回到确定的默认状态。 */
  BSP_LCD_HardwareReset();

  /* 发送 Sleep Out 退出低功耗休眠，随后等待内部电荷泵和显示时钟稳定。 */
  status = BSP_LCD_WriteCommand(ST7789_CMD_SLEEP_OUT);
  if (status != HAL_OK)
  {
    /* Sleep Out 是第一条控制器命令，失败通常指向接线或 SPI 通信。 */
    APP_LOG_ERROR("[LCD] sleep-out failed, hal=%u\r\n", (unsigned int)status);
    return status;
  }
  HAL_Delay(120U);                    /* 满足控制器退出休眠后的最短等待要求。 */

  /* 遍历只读初始化表，依次配置像素格式、扫描方向、电源、帧率和 Gamma 等参数。 */
  for (i = 0U; i < (sizeof(lcd_init_sequence) / sizeof(lcd_init_sequence[0])); i++)
  {
    /* 每条表项都先发送命令码，再根据 data_length 决定是否发送参数。 */
    status = BSP_LCD_WriteCommand(lcd_init_sequence[i].command);
    if (status != HAL_OK)
    {
      /* 打印初始化表索引、命令码和 HAL 状态，便于定位具体失败命令。 */
      APP_LOG_ERROR("[LCD] cmd failed, index=%lu cmd=0x%02X hal=%u\r\n",
                    (unsigned long)i, (unsigned int)lcd_init_sequence[i].command,
                    (unsigned int)status);
      return status;
    }

    if (lcd_init_sequence[i].data_length > 0U) /* 长度为 0 表示这是无参数命令。 */
    {
      /* 有参数时连续发送 data 中的前 data_length 个字节。 */
      status = BSP_LCD_WriteDataBuffer(lcd_init_sequence[i].data,
                                       lcd_init_sequence[i].data_length);
      if (status != HAL_OK)
      {
        /* 参数发送失败与命令发送失败分开记录，减少示波器排查范围。 */
        APP_LOG_ERROR("[LCD] data failed, index=%lu cmd=0x%02X hal=%u\r\n",
                      (unsigned long)i, (unsigned int)lcd_init_sequence[i].command,
                      (unsigned int)status);
        return status;
      }
    }
  }

  /* 先把整屏 GRAM 清成纯黑，避免 Display ON 后暴露上电随机显存导致花屏。 */
  status = LCD_ClearGramBlack();
  if (status != HAL_OK)
  {
    APP_LOG_ERROR("[LCD] clear gram failed, hal=%u\r\n", (unsigned int)status);
    return status;
  }

  /* 显存清黑完成后再发送 Display ON，随后等待 20ms 让显示输出稳定。 */
  status = BSP_LCD_WriteCommand(ST7789_CMD_DISPLAY_ON);
  if (status != HAL_OK)
  {
    APP_LOG_ERROR("[LCD] display-on failed, hal=%u\r\n", (unsigned int)status);
    return status;
  }
  HAL_Delay(20U);
  /* VDD/背光已在复位前开启，后续绘图阶段不再重复操作电源和初始化寄存器。 */
  APP_LOG_INFO("[LCD] ST7789P3 init ok, 320x170 RGB565 BOE landscape\r\n");
  return HAL_OK;
}

/**
 * @brief  将整屏 GRAM 清成纯黑，供 LCD_Init() 在 Display ON 之前调用。
 * @param  无。
 * @retval HAL_OK 表示窗口设置和全部黑色像素发送成功。
 * @note   上电后 GRAM 内容是随机的，如果先发 0x29 再画 UI，中间会短暂显示随机花屏。
 *         这里用 320×170 的 RGB565 全 0 数据覆盖整个显存，再开启显示输出。
 */
static HAL_StatusTypeDef LCD_ClearGramBlack(void)
{
  HAL_StatusTypeDef status; /* 保存窗口设置或行发送结果。 */
  uint16_t y;               /* 当前清零扫描行号。 */
  uint32_t i;               /* RGB565 行缓冲清零下标。 */

  /* 设置整屏窗口并进入连续写显存状态。 */
  status = LCD_SetAddressWindow(0U, 0U, LCD_WIDTH - 1U, LCD_HEIGHT - 1U);
  if (status != HAL_OK)
  {
    return status;
  }

  /* RGB565 两字节全 0 即纯黑，整行复用同一个静态缓冲。 */
  for (i = 0U; i < ((uint32_t)LCD_WIDTH * 2U); i++)
  {
    s_lcd_rgb565_line[i] = 0U;
  }

  /* 开始像素数据会话后逐行发送黑色像素。 */
  BSP_LCD_DataSessionBegin();
  for (y = 0U; y < LCD_HEIGHT; y++)
  {
    status = BSP_LCD_DataSessionWrite(s_lcd_rgb565_line, (uint32_t)LCD_WIDTH * 2U);
    if (status != HAL_OK)
    {
      BSP_LCD_DataSessionEnd();
      return status;
    }
  }
  BSP_LCD_DataSessionEnd();
  return HAL_OK;
}

/**
 * @brief  设置完整区域窗口并开始连续阻塞像素会话。
 * @param  x1,y1 区域左上角坐标，从 0 开始。
 * @param  x2,y2 区域右下角坐标，包含该坐标。
 * @retval HAL_OK 表示窗口和 RAMWR 已发送成功，其他值表示参数或 SPI 错误。
 */
HAL_StatusTypeDef lcd_draw_area_begin(uint16_t x1, uint16_t y1,
                                      uint16_t x2, uint16_t y2)
{
  HAL_StatusTypeDef status; /* 保存短命令发送结果，失败时不开始像素会话。 */

  /* 只接受屏幕范围内的正向闭区间窗口。 */
  if ((x1 > x2) || (y1 > y2) ||
      (x2 >= LCD_WIDTH) || (y2 >= LCD_HEIGHT))
  {
    /* 坐标错误只在上层参数异常时输出，正常逐行像素路径不打印。 */
    APP_LOG_ERROR("[LCD] invalid area %u,%u-%u,%u\r\n",
                  (unsigned int)x1, (unsigned int)y1,
                  (unsigned int)x2, (unsigned int)y2);
    return HAL_ERROR;
  }

  /* CASET、RASET 和 RAMWR 使用短阻塞发送，保证命令顺序和局部参数生命周期。 */
  status = LCD_SetAddressWindow(x1, y1, x2, y2);
  if (status != HAL_OK) return status;

  /* 整个区域只开始一次数据会话，后续扫描行之间不重复设置地址窗口。 */
  BSP_LCD_DataSessionBegin();
  return HAL_OK;
}

/**
 * @brief  阻塞发送当前区域中的一批 RGB565 像素（按面板要求高字节在前）。
 * @param  color_buf 单行 RGB565 像素缓冲区，函数只读取不会修改内容。
 * @param  pixel_count 本次像素数量，不能超过 LCD_LINE_BUFFER_PIXELS。
 * @retval HAL_OK 表示全部发送完成，其他值表示参数或 SPI 错误。
 * @note   面板 0x3A 设为 0x05（16bit RGB565），与上层 UI 颜色格式完全一致，
 *         只需把 uint16_t 像素按高字节在前拆成 2 字节发送，没有颜色位宽转换。
 *         返回后 SPI 已不再读取缓冲区，可立即生成下一行并覆盖原内容。
 */
HAL_StatusTypeDef lcd_write_pixels_blocking(uint16_t *color_buf, uint32_t pixel_count)
{
  uint32_t i; /* 遍历当前行像素，按高字节在前拆分 RGB565 两字节。 */

  /* 非空发送需要有效缓冲区，并受单行容量限制。 */
  if ((color_buf == NULL) || (pixel_count == 0U) ||
      (pixel_count > LCD_LINE_BUFFER_PIXELS))
  {
    return HAL_ERROR;
  }

  /* SPI 按字节先发高字节再发低字节，与 ST7789 RGB565 的大端像素格式一致。 */
  for (i = 0U; i < pixel_count; i++)
  {
    uint16_t color = color_buf[i];               /* 读取上层传入的 RGB565 像素。 */
    s_lcd_rgb565_line[i * 2U] = (uint8_t)(color >> 8);       /* 先发高字节 R5G3。 */
    s_lcd_rgb565_line[i * 2U + 1U] = (uint8_t)(color & 0xFFU); /* 后发低字节 G3B5。 */
  }

  /* 阻塞函数返回时本行已全部发完，CS 仍保持低电平以继续下一行。 */
  return BSP_LCD_DataSessionWrite(s_lcd_rgb565_line, pixel_count * 2U);
}

/**
 * @brief  结束当前区域的连续像素会话。
 * @param  无。
 * @retval 无。
 */
void lcd_draw_area_end(void)
{
  /* 整个区域发送成功或失败后都统一释放 CS。 */
  BSP_LCD_DataSessionEnd();
}
