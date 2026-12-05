#ifndef __DRIVER_SCD40_H
#define __DRIVER_SCD40_H
#include <stdio.h>
#include <esp_log.h>
#include <stdbool.h>
#include <esp_err.h>
#include <stdint.h>
#include <driver/i2c_master.h>

#define SCD40_I2C_ADDR  0X62                   //SCD40_I2C通信地址
#define SCD40_read_cmd  0xec05                 //SCD40_周期性测量命令
#define SCD40_transit_cmd  0x21b1              //SCD40_发送命令
#define SCD40_stop_measurement 0x3f86          //SCD40_停止周期性测量命令
#define SCD40_MEASURE_WAIT_MS          5000       //SCD40_测量等待时间
#define SCD40_set_temperature_offset  0x241d   //SCD40_设置温度偏移
#define SCD40_get_temperature_offset  0x2318   //SCD40_获取温度偏移
#define SCD40_set_sensor_altitude     0x2427   //SCD40_ 设置传感器海拔
#define SCD40_get_sensor_altitude     0x2322   //SCD40_获取传感器海拔
#define SCD40_set_ambient_pressure    0xe000   //SCD40_设置环境压力
#define SCD40_low_power 0X21AC                 //SCD40_低功耗命令
#define SCD40_get_serial_number 0x3682         //SCD_获取序列号
#define SCD40_get_data_ready_status 0xe4b8     //SCD40_获取数据准备状态
#define SCD40_perform_self_test   0x3639       //SCD40_自检


//1.SCD40初始化函数
esp_err_t SCD40_init(i2c_master_bus_handle_t bus_handle);

//2.读取Co2
esp_err_t scd40_read_data(uint16_t *co2,float *temperature, float *humidity);

esp_err_t scd40_get_data_ready_status(bool *is_ready);

esp_err_t scd40_wait_data_ready(uint32_t timeout_ms);

esp_err_t scd40_start_measurement(void);


#endif