#ifndef DRIVER_PMS5003_H
#define DRIVER_PMS5003_H

#include <stdint.h>
#include <stdbool.h>
#include "driver/uart.h"
#include "driver/gpio.h"

// 硬件串口引脚及参数
#define PMS_UART_PORT       UART_NUM_1      // 使用硬件串口1
#define PMS_TX_PIN          GPIO_NUM_17     // ESP32发送 (接传感器RX)
#define PMS_RX_PIN          GPIO_NUM_18     // ESP32接收 (接传感器TX)
#define PMS_BAUD_RATE       9600            // PMS5003 固定 9600 波特率

// 采集数据存储结构体
typedef struct {
    uint16_t pm1_0;  // PM1.0 浓度 (ug/m3)
    uint16_t pm2_5;  // PM2.5 浓度 (ug/m3)
    uint16_t pm10;   // PM10  浓度 (ug/m3)
} pms_data_t;

// 1. 初始化串口
void pms5003_uart_init(void);

// 2. 原版解析函数（原汁原味，名字和参数完全不变！）
bool pms5003_parse_data(uint8_t *buf, pms_data_t *out_data);

// 3. 新增：工业级同步读帧函数（内部包含自动锁头和调用 parse 校验）
bool pms5003_read_frame(pms_data_t *out_data, uint32_t timeout_ms);

#endif // DRIVER_PMS5003_H