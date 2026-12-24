#ifndef __BSP_P25Q64_H
#define __BSP_P25Q64_H

/* External flash (P25Q64) compile switch:
 *   1 = build the module and call P25Q64_Init() in System_Init();
 *   0 = module compiles to nothing and P25Q64_Init() is skipped.
 * 外挂 Flash 已确定用于存放 25 帧动画资源，这里默认开启。 */
#ifndef BSP_P25Q64_ENABLED
#define BSP_P25Q64_ENABLED        1U
#endif

/********************************************************************************
 * 硬件引脚定义（严格对应原理图）
 * P25Q64H  <----->  PY32F032
 * SLCK(6脚)  <----->  PB3  (SPI1_SCK，复用AF0)
 * SO(2脚)    <----->  PB4  (SPI1_MISO，复用AF0)
 * SI(5脚)    <----->  PB5  (SPI1_MOSI，复用AF0)
 * CS#(1脚)   <----->  PB6  (普通GPIO，软件控制片选)
 * WP#、HOLD# 硬件已上拉3.3V，软件无需处理
 *******************************************************************************/
#define P25Q64_SPI_PORT           SPI1
#define P25Q64_CS_GPIO_PORT       GPIOB
#define P25Q64_CS_GPIO_PIN        GPIO_PIN_6

/********************************************************************************
 * Flash指令码（P25Q64H 与 SST25VF016B 通用，差异项按芯片动态选择）
 *******************************************************************************/
#define P25Q64_CMD_WREN           0x06    // 写使能：所有写/擦除操作前必须发送
#define P25Q64_CMD_WRDI           0x04    // 写禁止
#define P25Q64_CMD_RDSR           0x05    // 读状态寄存器：查询WIP/WEL/BP位
#define P25Q64_CMD_WRSR           0x01    // 写状态寄存器：用于清除BP块保护位
#define P25Q64_CMD_EWSR           0x50    // SST25VF016B写状态寄存器前必须发送的使能指令
#define P25Q64_CMD_RDID           0x9F    // 读JEDEC ID：验证芯片身份
#define P25Q64_CMD_READ           0x03    // 普通读数据：低速，无需dummy字节
#define P25Q64_CMD_FAST_READ      0x0B    // 快速读数据：1个dummy字节，支持36MHz读取
#define P25Q64_CMD_PAGE_PROG      0x02    // P25Q64H页编程；SST25VF016B为单字节编程
#define SST25VF016B_CMD_AAI_PROG  0xAD    // SST25VF016B AAI字编程：每次写2字节并自动递增地址
#define P25Q64_CMD_SECTOR_ERASE   0x20    // 扇区擦除：最小擦除单位4KB
#define P25Q64_CMD_BLOCK_ERASE    0xD8    // 块擦除：64KB
#define P25Q64_CMD_CHIP_ERASE     0xC7    // P25Q64H整片擦除指令
#define SST25VF016B_CMD_CHIP_ERASE 0x60   // SST25VF016B整片擦除指令

/********************************************************************************
 * 状态寄存器位定义（两款芯片的BP位范围不同，按检测到的芯片选择掩码）
 * P25Q64H：S0=WIP，S1=WEL，S2~S6=BP0~BP4，S7=SRP0
 * SST25VF016B：S0=BUSY，S1=WEL，S2~S5=BP0~BP3，S6=AAI，S7=BPL
 *******************************************************************************/
#define P25Q64_SR_WIP             0x01U   // bit0：写/擦除忙标志，1=忙
#define P25Q64_SR_WEL             0x02U   // bit1：写使能锁存位，1=已使能
#define P25Q64_SR_BP_MASK         0x7CU   // P25Q64H：bit6~bit2 为 BP4~BP0 块保护位
#define SST25VF016B_SR_BP_MASK    0x3CU   // SST25VF016B：bit5~bit2 为 BP3~BP0 块保护位

/********************************************************************************
 * Flash容量参数
 *******************************************************************************/
#define P25Q64_PAGE_SIZE          256U    // 单页大小：256字节
#define P25Q64_SECTOR_SIZE        4096U   // 单扇区大小：4KB
#define P25Q64_BLOCK_SIZE         65536U  // 单块大小：64KB
#define P25Q64_TOTAL_SIZE         (8UL * 1024UL * 1024UL) // P25Q64H总容量：8MB = 64Mbit
#define SST25VF016B_TOTAL_SIZE    (2UL * 1024UL * 1024UL) // SST25VF016B总容量：2MB = 16Mbit

#define P25Q64_JEDEC_ID           0x856017U // P25Q64H：厂商0x85 + 类型0x60 + 容量0x17
#define SST25VF016B_JEDEC_ID      0xBF2541U // SST25VF016B：厂商0xBF + 类型0x25 + 容量0x41

/********************************************************************************
 * 超时参数：防止 Flash 异常时 WIP 轮询死循环
 *******************************************************************************/
#define P25Q64_WAIT_TIMEOUT_MS    5000U   // 页编程/扇区/块擦除等待上限（规格书最大20ms）
#define P25Q64_CHIP_ERASE_TIMEOUT_MS 60000U // 整片擦除等待上限，给足余量

/********************************************************************************
 * 对外函数声明
 *******************************************************************************/
void    P25Q64_Init(void);               // 初始化：SPI控制器 + GPIO + 芯片识别 + 清除写保护
uint8_t P25Q64_ReadID(uint32_t *p_id);   // 读芯片ID，返回1=P25Q64H或SST25VF016B均匹配
uint32_t P25Q64_GetTotalSize(void);      // 获取当前已识别芯片的实际容量（字节）
void    P25Q64_Read(uint32_t addr, uint8_t *p_buf, uint32_t len);  // 任意地址读数据
void    P25Q64_Write(uint32_t addr, uint8_t *p_buf, uint32_t len); // 任意地址写数据（自动跨页）
void    P25Q64_SectorErase(uint32_t addr); // 扇区擦除（4KB）
void    P25Q64_BlockErase(uint32_t addr);  // 块擦除（64KB）
void    P25Q64_ChipErase(void);           // 整片擦除（慎用）

#endif
