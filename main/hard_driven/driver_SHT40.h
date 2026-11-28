#ifndef DRIVER_SHT40_H
#define DRIVER_SHT40_H

#include <stdbool.h>
#include <esp_err.h>
#include "driver/i2c_master.h" // 引用最新的官方 I2C 驱动头文件

#define SHT40_I2C_ADDR          0x44
#define SHT40_CMD_MEASURE_HIGH  0xFD
#define SHT40_MEASURE_WAIT_MS   10

/**
 * @brief 初始化 SHT40 并挂载到现有 I2C 总线
 * @param bus_handle 已经初始化的 I2C 总线句柄
 */
esp_err_t sht40_init(i2c_master_bus_handle_t bus_handle);

/**
 * @brief 读取温湿度数据
 */
esp_err_t sht40_read_data(float *temperature, float *humidity);

#endif // DRIVER_SHT40_H