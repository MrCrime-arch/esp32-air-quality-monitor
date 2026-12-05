#ifndef __DRIVER_SHT40_H
#define __DRIVER_SHT40_H
#include <stdint.h>
#include <stdbool.h>
#include <esp_err.h>
#include <driver/i2c_master.h>

#define SHT40_I2C_ADDR 0X44      //SHT40通信地址
#define SHT40_CMD_MEASURE_HIGH  0XFD    //高精度测量命令

//如果想更稳，可以在 sht40_read_data 里加一次重试：读失败 → 等 5ms → 再读一次。但 1Hz 采样下 20ms 已经够用，v1 可以不加
#define SHT40_MEASURE_WAIT_MS  20       //测量等待时间
// 注意：FreeRTOS tick=100Hz 时 pdMS_TO_TICKS(10)=1 tick，
// 实际延迟可能只有 1-2ms，不足以覆盖 SHT40 的 8.3ms 测量时间。
// 这里用 20ms（2 ticks），最短约 10ms。

//1.初始化函数声明
esp_err_t sht40_init(i2c_master_bus_handle_t bus_handle);

//2.读取温湿度的函数声明给(传入两个浮点数指针用于接收结果)
esp_err_t sht40_read_data(float *temperature,float *humidity);


#endif