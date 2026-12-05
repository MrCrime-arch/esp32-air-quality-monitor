#ifndef __DRIVER_SHT40_H
#define __DRIVER_SHT40_H
#include <stdint.h>
#include <stdbool.h>
#include <esp_err.h>
#include <driver/i2c_master.h>

#define SHT40_I2C_ADDR 0X44      //SHT40通信地址
#define SHT40_CMD_MEASURE_HIGH  0XFD    //高精度测量命令
#define SHT40_MEASURE_WAIT_MS  10       //测量等待时间

//1.初始化函数声明
esp_err_t sht40_init(i2c_master_bus_handle_t bus_handle);

//2.读取温湿度的函数声明给(传入两个浮点数指针用于接收结果)
esp_err_t sht40_read_data(float *temperature,float *humidity);


#endif