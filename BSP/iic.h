#ifndef __BSP_IIC_H
#define __BSP_IIC_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

typedef enum
{
  IIC_BUS_1 = 0,
  IIC_BUS_2
} IIC_Bus;

typedef enum
{
  IIC_STATUS_OK = 0,
  IIC_STATUS_NACK,
  IIC_STATUS_TIMEOUT,
  IIC_STATUS_INVALID_PARAM
} IIC_Status;

/* Call after HAL_Init(). Addresses passed to transfers are unshifted 7-bit values. */
/* Use external pull-up resistors on both bus lines for reliable 100 kHz operation. */
/* Bus 1: SCL=PF1, SDA=PF0. Bus 2: SCL=PB7, SDA=PB8. */
IIC_Status IIC_Init(IIC_Bus bus);
IIC_Status IIC_Write(IIC_Bus bus, uint8_t address,
                     const uint8_t *data, uint16_t length);
IIC_Status IIC_Read(IIC_Bus bus, uint8_t address,
                    uint8_t *data, uint16_t length);
IIC_Status IIC_WriteRead(IIC_Bus bus, uint8_t address,
                         const uint8_t *write_data, uint16_t write_length,
                         uint8_t *read_data, uint16_t read_length);

#ifdef __cplusplus
}
#endif

#endif