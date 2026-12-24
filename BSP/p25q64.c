#include "main.h"

#if BSP_P25Q64_ENABLED

/********************************************************************************
 * 私有变量：SPI句柄，驱动内部管理，外部不直接操作
 *******************************************************************************/
static SPI_HandleTypeDef h_spi1;

/********************************************************************************
 * 芯片描述表：按JEDEC ID自动识别P25Q64H(8MB)或SST25VF016B(2MB)
 * 两款芯片的容量、状态寄存器BP掩码、整片擦除指令不同，其余指令兼容
 *******************************************************************************/
typedef struct
{
    uint32_t    jedec_id;       /* 读到的3字节JEDEC ID。 */
    uint32_t    total_size;     /* 芯片实际容量，单位字节。 */
    uint8_t     bp_mask;        /* 状态寄存器中块保护BP位掩码。 */
    uint8_t     chip_erase_cmd; /* 该芯片支持的整片擦除指令。 */
    uint8_t     need_ewsr;      /* 写状态寄存器前是否需要EWSR(0x50)，SST需要。 */
    uint8_t     use_aai_prog;   /* 是否使用AAI字编程写数据：SST25VF016B的0x02仅支持单字节。 */
    const char *name;           /* 芯片型号字符串，用于日志。 */
} P25Q64_ChipInfo;

static const P25Q64_ChipInfo s_chip_table[] =
{
    {P25Q64_JEDEC_ID,      P25Q64_TOTAL_SIZE,      P25Q64_SR_BP_MASK,      P25Q64_CMD_CHIP_ERASE,      0U, 0U, "P25Q64H"},
    {SST25VF016B_JEDEC_ID, SST25VF016B_TOTAL_SIZE, SST25VF016B_SR_BP_MASK, SST25VF016B_CMD_CHIP_ERASE, 1U, 1U, "SST25VF016B"},
};

/* 当前识别到的芯片描述指针；未识别成功时为NULL，所有读写擦除都会被拒绝。 */
static const P25Q64_ChipInfo *s_chip = NULL;

/********************************************************************************
 * 底层辅助函数：片选控制
 * SPI Flash的CS#低电平有效，每次通信必须拉低，结束拉高
 * 软件控制CS时序更可控，避免硬件NSS的时序问题
 *******************************************************************************/
static void P25Q64_CS_Low(void)
{
    HAL_GPIO_WritePin(P25Q64_CS_GPIO_PORT, P25Q64_CS_GPIO_PIN, GPIO_PIN_RESET);
}

static void P25Q64_CS_High(void)
{
    HAL_GPIO_WritePin(P25Q64_CS_GPIO_PORT, P25Q64_CS_GPIO_PIN, GPIO_PIN_SET);
}

/********************************************************************************
 * 底层辅助函数：SPI单字节全双工收发
 * SPI是同步串行总线，发一个字节的同时收一个字节
 * 读数据时发送0xFF（空数据），写数据时忽略返回值
 * 出错时返回0xFF，避免上层拿到未初始化数据
 *******************************************************************************/
static uint8_t SPI_SwapByte(uint8_t tx_data)
{
    uint8_t rx_data = 0xFFU;
    if (HAL_SPI_TransmitReceive(&h_spi1, &tx_data, &rx_data, 1U, 100U) != HAL_OK)
    {
        return 0xFFU; /* SPI 发送接收失败时返回全 1，供上层识别异常。 */
    }
    return rx_data;
}

/********************************************************************************
 * 地址范围检查：确认 addr + len 不越过当前已识别芯片的实际容量上界
 * 返回值：1=合法；0=越界或芯片尚未识别成功
 *******************************************************************************/
static uint8_t P25Q64_IsRangeValid(uint32_t addr, uint32_t len)
{
    if (s_chip == NULL)
    {
        return 0U; /* 芯片未识别时拒绝所有访问，避免越界写坏未知器件。 */
    }
    if (addr >= s_chip->total_size)
    {
        return 0U; /* 起始地址已经超出芯片容量。 */
    }
    if (len > (s_chip->total_size - addr))
    {
        return 0U; /* 起始地址合法，但长度越过芯片末尾。 */
    }
    return 1U;
}

/********************************************************************************
 * 硬件初始化：SPI1控制器 + 对应GPIO引脚
 * 包含：时钟开启、GPIO复用配置、SPI参数配置
 *******************************************************************************/
static void P25Q64_SPI_HardwareInit(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    // ========== 1. 开启外设时钟 ==========
    __HAL_RCC_SPI1_CLK_ENABLE();   // 开启SPI1时钟
    __HAL_RCC_GPIOB_CLK_ENABLE();  // 开启GPIOB时钟（所有引脚都在B口）

    // ========== 2. 配置SPI功能引脚：PB3/SCK、PB4/MISO、PB5/MOSI ==========
    // 复用推挽输出：引脚内部由SPI外设驱动，输出数字信号
    GPIO_InitStruct.Pin       = GPIO_PIN_3 | GPIO_PIN_4 | GPIO_PIN_5;
    GPIO_InitStruct.Mode      = GPIO_MODE_AF_PP;     // 复用推挽模式
    GPIO_InitStruct.Pull      = GPIO_NOPULL;         // 不上拉不下拉
    GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_HIGH;// 高速模式
    GPIO_InitStruct.Alternate = GPIO_AF0_SPI1;       // 复用功能0 = SPI1
    HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

    // ========== 3. 配置片选CS引脚：PB6 普通推挽输出 ==========
    GPIO_InitStruct.Pin   = P25Q64_CS_GPIO_PIN;
    GPIO_InitStruct.Mode  = GPIO_MODE_OUTPUT_PP;     // 普通推挽输出
    GPIO_InitStruct.Pull  = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(P25Q64_CS_GPIO_PORT, &GPIO_InitStruct);

    // 默认拉高CS，不选中Flash
    P25Q64_CS_High();

    // ========== 4. 配置SPI1控制器参数 ==========
    h_spi1.Instance               = P25Q64_SPI_PORT;
    h_spi1.Init.Mode              = SPI_MODE_MASTER;      // 主机模式：PY32控制时钟和通信
    h_spi1.Init.Direction         = SPI_DIRECTION_2LINES; // 双线全双工：同时收发
    h_spi1.Init.DataSize          = SPI_DATASIZE_8BIT;    // 8位数据宽度
    h_spi1.Init.CLKPolarity       = SPI_POLARITY_LOW;     // CPOL=0：空闲时时钟为低电平
    h_spi1.Init.CLKPhase          = SPI_PHASE_1EDGE;      // CPHA=0：第1个时钟沿采样数据
                                                          // CPOL=0 + CPHA=0 → SPI模式0，P25Q64H原生支持
    h_spi1.Init.NSS               = SPI_NSS_SOFT;         // 软件管理片选，硬件不自动控制CS
    h_spi1.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_2; // 时钟2分频，36MHZ
    h_spi1.Init.FirstBit          = SPI_FIRSTBIT_MSB;     // 高位在前，Flash标准时序
    h_spi1.Init.CRCCalculation    = SPI_CRCCALCULATION_DISABLE; // 关闭CRC校验
    h_spi1.Init.CRCPolynomial     = 7;

    // 初始化SPI外设并记录结果，原接口保持void，不改变既有初始化流程
    {
        HAL_StatusTypeDef spi_status = HAL_SPI_Init(&h_spi1); // 保存HAL状态用于启动诊断
        if (spi_status != HAL_OK)                             // 检查SPI1控制器是否初始化成功
        {
            APP_LOG_ERROR("[FLASH] SPI1 init failed, hal=%u\r\n",
                          (unsigned int)spi_status);          // 输出具体HAL错误状态
        }
        else
        {
            APP_LOG_INFO("[FLASH] SPI1 init ok, mode0 SCK=36MHz\r\n"); // 记录正常通信参数
        }
    }
}

/********************************************************************************
 * Flash基础操作：读状态寄存器
 * 两款芯片bit0均为WIP/BUSY忙标志，bit1均为WEL写使能位；
 * 块保护BP位范围不同（P25Q64H为bit6~bit2，SST25VF016B为bit5~bit2），
 * 由s_chip->bp_mask按实际芯片区分。
 *******************************************************************************/
static uint8_t P25Q64_ReadStatus(void)
{
    uint8_t status;

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_RDSR);  // 发送读状态指令
    status = SPI_SwapByte(0xFF);    // 发送空字节，读取状态值
    P25Q64_CS_High();

    return status;
}

/********************************************************************************
 * Flash基础操作：等待操作完成（阻塞等待WIP位清零，带超时保护）
 * 输入：timeout_ms 最长等待毫秒数
 * 返回值：1=空闲；0=超时或状态异常
 *******************************************************************************/
static uint8_t P25Q64_WaitIdle(uint32_t timeout_ms)
{
    uint32_t start_tick = HAL_GetTick(); /* 记录开始等待的节拍时间。 */
    uint8_t  status;                     /* 保存最近一次读到的状态寄存器值。 */

    while (1)
    {
        status = P25Q64_ReadStatus(); /* 读取状态寄存器，检查 WIP 位。 */
        if ((status & P25Q64_SR_WIP) == 0U)
        {
            return 1U; /* WIP=0，擦写操作已完成。 */
        }
        if ((HAL_GetTick() - start_tick) >= timeout_ms)
        {
            APP_LOG_ERROR("[FLASH] wait idle timeout, status=0x%02X\r\n",
                          (unsigned int)status); /* 超时打印状态便于定位硬件/SPI 问题。 */
            return 0U;
        }
    }
}

/********************************************************************************
 * Flash基础操作：写使能
 * NOR Flash安全机制：所有修改数据的操作（写、擦除）
 * 必须先发送WREN指令置位WEL写使能锁存位，否则指令无效
 * 发送后回读状态寄存器确认 WEL=1，防止后续写/擦除被静默忽略
 * 返回值：1=WEL 已置位；0=写使能失败
 *******************************************************************************/
static uint8_t P25Q64_WriteEnable(void)
{
    uint8_t status; /* 用于回读确认 WEL 位。 */

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_WREN); // 发送写使能指令
    P25Q64_CS_High();

    status = P25Q64_ReadStatus(); /* 回读状态寄存器，确认 WREN 生效。 */
    if ((status & P25Q64_SR_WEL) == 0U)
    {
        APP_LOG_ERROR("[FLASH] WREN failed, status=0x%02X\r\n",
                      (unsigned int)status); /* WEL 未置位说明写保护或通信异常。 */
        return 0U;
    }
    return 1U;
}

/********************************************************************************
 * Flash基础操作：清除状态寄存器中的块保护BP位
 * P25Q64H：WREN -> WRSR(0x01, 0x00)
 * SST25VF016B：WREN -> EWSR(0x50) -> WRSR(0x01, 0x00)
 * 返回值：1=清除后BP位全为0；0=写使能失败/超时/仍处于保护状态
 *******************************************************************************/
static uint8_t P25Q64_ClearBlockProtect(void)
{
    uint8_t status; /* 保存清除后的状态寄存器值。 */

    if (P25Q64_WriteEnable() == 0U)
    {
        return 0U; /* 写使能失败时无法写状态寄存器。 */
    }

    /* SST25VF016B 必须先发 EWSR 才允许写状态寄存器。 */
    if ((s_chip != NULL) && (s_chip->need_ewsr != 0U))
    {
        P25Q64_CS_Low();
        SPI_SwapByte(P25Q64_CMD_EWSR);
        P25Q64_CS_High();
    }

    /* 发送写状态寄存器指令并把状态值写为0，清除全部BP保护位。 */
    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_WRSR);
    SPI_SwapByte(0x00U);
    P25Q64_CS_High();

    /* 等待内部状态寄存器写入完成，再回读确认BP位已清零。 */
    if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
    {
        return 0U;
    }
    status = P25Q64_ReadStatus();
    if ((status & s_chip->bp_mask) != 0U)
    {
        return 0U; /* BPL/SRP 锁定时BP位可能无法清除。 */
    }
    return 1U;
}

/********************************************************************************
 * 对外接口：整体初始化
 * 功能：初始化SPI硬件 + 等待Flash上电稳定 + 自动识别芯片 + 清除块保护位
 *******************************************************************************/
void P25Q64_Init(void)
{
    uint32_t id = 0U;      /* 保存读到的 JEDEC ID。 */
    uint8_t  status = 0U;  /* 保存状态寄存器值。 */

    P25Q64_SPI_HardwareInit();  // 初始化SPI控制器和GPIO
    HAL_Delay(10U);             // 等待Flash内部上电复位完成（规格书 tPUW 要求）

    /* 识别芯片型号：只有命中已知芯片表后才允许后续读写擦除。 */
    s_chip = NULL;
    if (P25Q64_ReadID(&id) == 0U)
    {
        APP_LOG_ERROR("[FLASH] init ID check failed, id=0x%06lX\r\n",
                      (unsigned long)id); /* ID 不匹配时提示排查焊接/SPI。 */
        return;
    }

    /* 读取状态寄存器，若BP块保护位非0则主动清除，否则写/擦除会被忽略。 */
    status = P25Q64_ReadStatus();
    if ((status & s_chip->bp_mask) != 0U)
    {
        APP_LOG_ERROR("[FLASH] block protect enabled, status=0x%02X, clearing\r\n",
                      (unsigned int)status);
        if (P25Q64_ClearBlockProtect() == 0U)
        {
            APP_LOG_ERROR("[FLASH] clear block protect failed, status=0x%02X\r\n",
                          (unsigned int)P25Q64_ReadStatus());
            s_chip = NULL; /* 保护未解除时清空识别结果，避免后续写擦除静默失败。 */
            return;
        }
        status = P25Q64_ReadStatus();
        APP_LOG_INFO("[FLASH] block protect cleared, status=0x%02X\r\n",
                     (unsigned int)status);
    }

    APP_LOG_INFO("[FLASH] init ok, chip=%s size=%luKB, status=0x%02X\r\n",
                 s_chip->name, (unsigned long)(s_chip->total_size / 1024UL),
                 (unsigned int)status);
}

/********************************************************************************
 * 对外接口：读取JEDEC ID并识别芯片型号
 * 用途：验证SPI通信是否正常、自动区分P25Q64H(8MB)与SST25VF016B(2MB)
 * 返回值：1 = 命中已知芯片；0 = 通信失败或芯片不在支持列表
 *******************************************************************************/
uint8_t P25Q64_ReadID(uint32_t *p_id)
{
    uint8_t id_buf[3];
    uint8_t i;

    if (p_id == NULL)
    {
        return 0U; /* 输出指针为空时直接返回失败。 */
    }

    s_chip = NULL; /* 重新识别前先清空旧结果，防止读到未知ID时沿用旧芯片参数。 */

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_RDID);       // 发送读ID指令
    id_buf[0] = SPI_SwapByte(0xFF);      // 厂商ID：P25Q64H为0x85，SST25VF016B为0xBF
    id_buf[1] = SPI_SwapByte(0xFF);      // 存储类型：P25Q64H为0x60，SST25VF016B为0x25
    id_buf[2] = SPI_SwapByte(0xFF);      // 容量：P25Q64H为0x17，SST25VF016B为0x41
    P25Q64_CS_High();

    // 拼接成32位ID
    *p_id = ((uint32_t)id_buf[0] << 16) | ((uint32_t)id_buf[1] << 8) | id_buf[2];

    // 在支持列表中查找芯片并记录描述，后续容量和保护位都按该芯片处理
    for (i = 0U; i < (uint8_t)(sizeof(s_chip_table) / sizeof(s_chip_table[0])); i++)
    {
        if (*p_id == s_chip_table[i].jedec_id)
        {
            s_chip = &s_chip_table[i];
            APP_LOG_INFO("[FLASH] JEDEC ID=0x%06lX match, chip=%s size=%luKB\r\n",
                         (unsigned long)*p_id, s_chip->name,
                         (unsigned long)(s_chip->total_size / 1024UL));
            return 1U;
        }
    }
    APP_LOG_ERROR("[FLASH] JEDEC ID=0x%06lX unsupported\r\n", (unsigned long)*p_id);
    return 0U; // 通信异常或实际芯片型号不在支持列表
}

/********************************************************************************
 * 对外接口：获取当前已识别芯片的实际容量
 * 返回值：容量字节数；未识别成功时返回0
 *******************************************************************************/
uint32_t P25Q64_GetTotalSize(void)
{
    if (s_chip == NULL)
    {
        return 0U; /* 芯片未识别时返回0，调用方应避免基于容量计算地址。 */
    }
    return s_chip->total_size;
}

/********************************************************************************
 * 对外接口：任意地址读数据
 * 特点：无长度限制、无地址对齐要求、无页边界限制
 * 原理：发送FAST_READ(0x0B) + 24位地址 + 1个dummy字节，之后连续读取即可
 *       0x0B快速读在36MHz下两款芯片均满足时序，避免0x03普通读在SST上超频
 * 注意：先做当前芯片容量越界检查，非法请求直接拒绝
 *******************************************************************************/
void P25Q64_Read(uint32_t addr, uint8_t *p_buf, uint32_t len)
{
    uint32_t i; /* 读取循环下标。 */

    if ((p_buf == NULL) || (len == 0U))
    {
        return; /* 空缓冲或零长度无需操作。 */
    }
    if (P25Q64_IsRangeValid(addr, len) == 0U)
    {
        APP_LOG_ERROR("[FLASH] read out of range, addr=0x%06lX len=%lu\r\n",
                      (unsigned long)addr, (unsigned long)len); /* 越界访问直接拒绝。 */
        return;
    }

    P25Q64_CS_Low();

    // 1. 发送快速读指令
    SPI_SwapByte(P25Q64_CMD_FAST_READ);

    // 2. 发送24位地址（高位在前，大端模式）
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);

    // 3. 发送1个dummy字节，给芯片内部地址译码留出时间
    SPI_SwapByte(0xFF);

    // 4. 连续读取指定长度数据
    for (i = 0U; i < len; i++)
    {
        p_buf[i] = SPI_SwapByte(0xFF);
    }

    P25Q64_CS_High();
}

/********************************************************************************
 * SST25VF016B专用：单字节编程（0x02）
 * SST25VF016B的0x02只接受1个数据字节，发送数据后必须立即拉高CS，
 * 否则芯片不执行编程；因此多字节写入改用AAI字编程，奇数字节用本函数补齐。
 * 返回值：1=成功；0=写使能失败或等待超时
 *******************************************************************************/
static uint8_t SST25VF016B_ByteProgram(uint32_t addr, uint8_t data)
{
    if (P25Q64_WriteEnable() == 0U)
    {
        return 0U; /* 写使能失败时无法编程。 */
    }

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_PAGE_PROG); /* 0x02：SST单字节编程指令。 */
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);
    SPI_SwapByte(data);
    P25Q64_CS_High(); /* 必须在第1个数据字节后立即拉高，芯片才会启动编程。 */

    return P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS);
}

/********************************************************************************
 * SST25VF016B专用：AAI字编程（0xAD），每次写2字节并自动递增地址
 * 调用条件：addr为偶数、len为偶数且>=2、整段位于同一页内。
 * 第一拍发送0xAD+24位地址+2字节数据；后续每拍只发0xAD+2字节数据；
 * 最后发送WRDI(0x04)退出AAI模式，否则后续普通指令可能不被响应。
 * 返回值：1=成功；0=写使能失败或等待超时
 *******************************************************************************/
static uint8_t SST25VF016B_AAIWordProgram(uint32_t addr, const uint8_t *p_buf, uint16_t len)
{
    uint16_t i; /* 字编程循环下标，每次前进2字节。 */

    if (P25Q64_WriteEnable() == 0U)
    {
        return 0U; /* 写使能失败时无法进入AAI编程。 */
    }

    /* 第一拍：发送AAI指令、24位起始地址和第一个字的2字节数据。 */
    P25Q64_CS_Low();
    SPI_SwapByte(SST25VF016B_CMD_AAI_PROG);
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);
    SPI_SwapByte(p_buf[0]);
    SPI_SwapByte(p_buf[1]);
    P25Q64_CS_High();
    if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
    {
        P25Q64_CS_Low();                  /* 超时也要发送WRDI退出AAI模式。 */
        SPI_SwapByte(P25Q64_CMD_WRDI);
        P25Q64_CS_High();
        return 0U;
    }

    /* 后续各拍：只发AAI指令和2字节数据，地址由芯片内部自动加2。 */
    for (i = 2U; i < len; i += 2U)
    {
        P25Q64_CS_Low();
        SPI_SwapByte(SST25VF016B_CMD_AAI_PROG);
        SPI_SwapByte(p_buf[i]);
        SPI_SwapByte(p_buf[i + 1U]);
        P25Q64_CS_High();
        if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
        {
            P25Q64_CS_Low();              /* 出错时同样退出AAI模式，保证后续可读。 */
            SPI_SwapByte(P25Q64_CMD_WRDI);
            P25Q64_CS_High();
            return 0U;
        }
    }

    /* 全部字写完，发送WRDI结束AAI模式并复位WEL位。 */
    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_WRDI);
    P25Q64_CS_High();
    return 1U;
}

/********************************************************************************
 * 内部函数：单页写入（最多256字节，不能跨页）
 * 注意：
 * 1. 写操作只能把bit从1改成0，无法从0改成1，写前必须先擦除
 * 2. 单次写入不能超过256字节，且不能跨页边界，否则数据会回卷覆盖页首
 * 3. P25Q64H使用标准页编程0x02；SST25VF016B的0x02只支持单字节，
 *    偶数对齐部分改用AAI字编程0xAD，起始/结尾的奇数字节用0x02补齐
 * 返回值：1=成功；0=参数非法/写使能失败/等待超时
 *******************************************************************************/
static uint8_t P25Q64_PageWrite(uint32_t addr, const uint8_t *p_buf, uint16_t len)
{
    uint16_t i;        /* 页内写入循环下标。 */
    uint32_t cur_addr; /* SST写入时的当前地址。 */
    uint16_t pos;      /* SST写入时的缓冲区偏移。 */
    uint16_t rem;      /* SST写入时剩余字节数。 */
    uint16_t even_len; /* 剩余数据中可成对写入的偶数字节数。 */

    // 参数与页边界检查，防止数据回卷覆盖页首
    if ((p_buf == NULL) || (len == 0U) || (len > P25Q64_PAGE_SIZE))
    {
        return 0U; /* 空指针、零长度或超过一页均拒绝。 */
    }
    if (((addr % P25Q64_PAGE_SIZE) + len) > P25Q64_PAGE_SIZE)
    {
        APP_LOG_ERROR("[FLASH] page write cross page, addr=0x%06lX len=%u\r\n",
                      (unsigned long)addr, (unsigned int)len); /* 跨页写入会回卷，必须拒绝。 */
        return 0U;
    }
    if (P25Q64_IsRangeValid(addr, len) == 0U)
    {
        APP_LOG_ERROR("[FLASH] page write out of range, addr=0x%06lX len=%u\r\n",
                      (unsigned long)addr, (unsigned int)len); /* 越界写入直接拒绝。 */
        return 0U;
    }

    /* SST25VF016B不支持多字节0x02页编程，使用单字节+AAI字编程组合。 */
    if (s_chip->use_aai_prog != 0U)
    {
        cur_addr = addr;
        pos = 0U;
        rem = len;

        /* 起始地址为奇数时，先单字节编程，使后续地址按偶数对齐。 */
        if ((cur_addr & 1UL) != 0UL)
        {
            if (SST25VF016B_ByteProgram(cur_addr, p_buf[pos]) == 0U)
            {
                return 0U;
            }
            cur_addr++;
            pos++;
            rem--;
        }

        /* 剩余数据中能组成完整字的偶数字节部分，用AAI字编程批量写入。 */
        if (rem >= 2U)
        {
            even_len = (uint16_t)(rem & 0xFFFEU);
            if (SST25VF016B_AAIWordProgram(cur_addr, &p_buf[pos], even_len) == 0U)
            {
                return 0U;
            }
            cur_addr += even_len;
            pos += even_len;
            rem -= even_len;
        }

        /* 剩余最后1个奇数字节，用单字节编程补齐。 */
        if (rem > 0U)
        {
            if (SST25VF016B_ByteProgram(cur_addr, p_buf[pos]) == 0U)
            {
                return 0U;
            }
        }
        return 1U;
    }

    // 1. 先打开写使能，并确认 WEL 已置位
    if (P25Q64_WriteEnable() == 0U)
    {
        return 0U;
    }

    // 2. 发送页编程指令 + 地址 + 数据
    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_PAGE_PROG);
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);

    for (i = 0U; i < len; i++)
    {
        SPI_SwapByte(p_buf[i]);
    }
    P25Q64_CS_High();

    // 3. 等待内部写入完成（规格书 tPP 最大 3ms，超时 5s 兜底）
    if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
    {
        return 0U;
    }
    return 1U;
}

/********************************************************************************
 * 对外接口：任意地址写数据（自动处理跨页）
 * 自动拆分长数据，按页依次写入，上层无需关心页边界
 * 注意：写入前请确保对应区域已擦除（全0xFF）
 *******************************************************************************/
void P25Q64_Write(uint32_t addr, uint8_t *p_buf, uint32_t len)
{
    uint32_t offset = 0U; /* 当前写入偏移。 */
    uint32_t current_addr; /* 当前轮次的真实写入地址。 */
    uint16_t page_remain; /* 当前地址到本页末尾的剩余空间。 */

    if ((p_buf == NULL) || (len == 0U))
    {
        return; /* 空缓冲或零长度无需操作。 */
    }
    if (P25Q64_IsRangeValid(addr, len) == 0U)
    {
        APP_LOG_ERROR("[FLASH] write out of range, addr=0x%06lX len=%lu\r\n",
                      (unsigned long)addr, (unsigned long)len); /* 越界写入直接拒绝。 */
        return;
    }

    while (len > 0U)
    {
        current_addr = addr + offset; /* 按当前真实地址计算页边界。 */

        // 计算当前真实地址到本页末尾的剩余空间，修复原先用起始 addr 导致切分过碎的问题
        page_remain = (uint16_t)(P25Q64_PAGE_SIZE - (current_addr % P25Q64_PAGE_SIZE));

        // 剩余空间大于待写长度时，只写剩余长度
        if ((uint32_t)page_remain > len)
        {
            page_remain = (uint16_t)len;
        }

        // 写一页，失败立即停止并输出位置
        if (P25Q64_PageWrite(current_addr, &p_buf[offset], page_remain) == 0U)
        {
            APP_LOG_ERROR("[FLASH] write failed, addr=0x%06lX len=%u\r\n",
                          (unsigned long)current_addr, (unsigned int)page_remain);
            return;
        }

        // 偏移和长度更新
        offset += page_remain;
        len    -= page_remain;
    }
}

/********************************************************************************
 * 对外接口：扇区擦除（4KB）
 * 最小擦除单位，修改数据前必须先擦除对应扇区
 * 输入地址：扇区内任意地址均可（芯片内部忽略低 12 位）
 *******************************************************************************/
void P25Q64_SectorErase(uint32_t addr)
{
    if ((s_chip == NULL) || (addr >= s_chip->total_size))
    {
        APP_LOG_ERROR("[FLASH] sector erase out of range, addr=0x%06lX\r\n",
                      (unsigned long)addr); /* 越界或芯片未识别时直接拒绝。 */
        return;
    }
    if (P25Q64_WriteEnable() == 0U)
    {
        return; /* 写使能失败时不能发起擦除。 */
    }

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_SECTOR_ERASE);
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);
    P25Q64_CS_High();

    // 等待擦除完成，规格书 tSE 典型10ms、最大20ms，用 WIP 轮询确认
    if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
    {
        APP_LOG_ERROR("[FLASH] sector erase timeout, addr=0x%06lX\r\n",
                      (unsigned long)addr);
    }
}

/********************************************************************************
 * 对外接口：块擦除（64KB）
 * 比 4KB 扇区擦除效率高，适合批量擦除动画资源区域
 * 输入地址：块内任意地址均可（芯片内部忽略低 16 位）
 *******************************************************************************/
void P25Q64_BlockErase(uint32_t addr)
{
    if ((s_chip == NULL) || (addr >= s_chip->total_size))
    {
        APP_LOG_ERROR("[FLASH] block erase out of range, addr=0x%06lX\r\n",
                      (unsigned long)addr); /* 越界或芯片未识别时直接拒绝。 */
        return;
    }
    if (P25Q64_WriteEnable() == 0U)
    {
        return; /* 写使能失败时不能发起擦除。 */
    }

    P25Q64_CS_Low();
    SPI_SwapByte(P25Q64_CMD_BLOCK_ERASE);
    SPI_SwapByte((addr >> 16) & 0xFF);
    SPI_SwapByte((addr >> 8) & 0xFF);
    SPI_SwapByte(addr & 0xFF);
    P25Q64_CS_High();

    // 等待擦除完成，规格书 tBE2 典型10ms、最大20ms，用 WIP 轮询确认
    if (P25Q64_WaitIdle(P25Q64_WAIT_TIMEOUT_MS) == 0U)
    {
        APP_LOG_ERROR("[FLASH] block erase timeout, addr=0x%06lX\r\n",
                      (unsigned long)addr);
    }
}

/********************************************************************************
 * 对外接口：整片擦除
 * 慎用！擦除当前芯片全部数据；整片擦除指令按芯片型号选择：
 * P25Q64H使用0xC7，SST25VF016B使用0x60；实际完成时间以WIP轮询为准
 *******************************************************************************/
void P25Q64_ChipErase(void)
{
    if (s_chip == NULL)
    {
        APP_LOG_ERROR("[FLASH] chip erase aborted: chip not identified\r\n");
        return; /* 芯片未识别时不能盲目发送整片擦除指令。 */
    }
    if (P25Q64_WriteEnable() == 0U)
    {
        return; /* 写使能失败时不能发起擦除。 */
    }

    P25Q64_CS_Low();
    SPI_SwapByte(s_chip->chip_erase_cmd);
    P25Q64_CS_High();

    // 等待整片擦除完成，使用更长的超时上限兜底
    if (P25Q64_WaitIdle(P25Q64_CHIP_ERASE_TIMEOUT_MS) == 0U)
    {
        APP_LOG_ERROR("[FLASH] chip erase timeout\r\n");
    }
}

#endif /* BSP_P25Q64_ENABLED */
