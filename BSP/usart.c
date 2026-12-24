#include "main.h"

static USART_HandleTypeDef husart1;
static HAL_StatusTypeDef huart_status ;
/**
 * @brief  配置 USART1 TX 对应的 GPIO 复用功能。
 * @param  无。
 * @retval 无。
 * @note   当前 TX 引脚为 PA7，使用 BSP_USART_AF 指定的复用功能；
 *         本函数只配置发送引脚，串口当前主要用于输出 printf 调试日志。
 */
static void BSP_USART_GPIO_Config(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};

  BSP_USART_GPIO_CLK_ENABLE();

  GPIO_InitStruct.Pin       = BSP_USART_TX_PIN;
  GPIO_InitStruct.Mode      = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull      = GPIO_PULLUP;
  GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_HIGH;
  GPIO_InitStruct.Alternate = BSP_USART_AF;
  HAL_GPIO_Init(BSP_USART_GPIO_PORT, &GPIO_InitStruct);
}

/**
 * @brief  初始化 USART1 外设、TX 引脚及串口通信格式。
 * @param  baudrate 波特率，当前工程使用 BSP_USART_BAUDRATE（115200）。
 * @retval 无。
 * @note   通信格式为 8 位数据位、1 位停止位、无校验、16 倍过采样；
 *         HAL 初始化失败时进入 APP_ErrorHandler()，不会继续正常运行。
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
  husart1.Init.Mode         = USART_MODE_TX_RX;
  husart1.Init.OverSampling = USART_OVERSAMPLING_16;
  huart_status = HAL_USART_Init(&husart1);

  if (huart_status != HAL_OK)
  {
    APP_ErrorHandler();
  }
}

/**
 * @brief  反初始化 USART1 外设并释放 TX 引脚配置。
 * @param  无。
 * @retval 无。
 * @note   调用后如需继续发送日志，必须重新执行 BSP_USART_Init()。
 */
void BSP_USART_DeInit(void)
{
  HAL_USART_DeInit(&husart1);
  HAL_GPIO_DeInit(BSP_USART_GPIO_PORT, BSP_USART_TX_PIN);
}

/**
 * @brief  通过 USART1 阻塞发送一段二进制数据。
 * @param  data 待发送数据缓冲区地址。
 * @param  len  待发送字节数。
 * @retval 无。
 * @note   data 为 NULL 或 len 为 0 时直接返回；底层使用 HAL_USART_Transmit()，
 *         单次传输的最长等待时间由 BSP_USART_TX_TIMEOUT 决定。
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
 * @note   结束符 '\0' 不会发送到串口；字符串中的换行格式由调用者自行提供。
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

#ifdef __GNUC__
/**
 * @brief  GCC 工具链的底层写接口，将 printf 等标准输出重定向到 USART1。
 * @param  fd  文件描述符，本驱动忽略该参数。
 * @param  ptr 待输出字符缓冲区地址。
 * @param  len 待输出字符数。
 * @retval 返回已提交给串口发送函数的字节数 len。
 */
int _write(int fd, char *ptr, int len)
{
  (void)fd;
  BSP_USART_SendBytes((const uint8_t *)ptr, (uint32_t)len);
  return len;
}
#else
/**
 * @brief  Keil/ARMCC 的字符输出接口，将 printf 输出重定向到 USART1。
 * @param  ch 待输出的字符，函数内部转换为 8 位数据发送。
 * @param  f  标准输出流指针，本驱动忽略该参数。
 * @retval 返回已输出的字符 ch。
 * @note   调用链为 printf() -> fputc() -> BSP_USART_SendByte() -> USART1 TX。
 */
int fputc(int ch, FILE *f)
{
  (void)f;
  BSP_USART_SendByte((uint8_t)ch);
  return ch;
}
#endif