#include <driver_SCD40.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


static const char *TAG = "SCD40";
static i2c_master_dev_handle_t s_scd40_handle = NULL; // SCD40 专用设备句柄

//CRC8校验函数
static uint8_t scd40_crc8(const uint8_t *data, int len) {
    uint8_t crc = 0xFF;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 8; bit > 0; --bit) {
            if (crc & 0x80) {
                crc = (crc << 1) ^ 0x31;
            } else {
                crc = (crc << 1);
            }
        }
    }
    return crc;
}

esp_err_t scd40_start_measurement(void)
{
    if (s_scd40_handle == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t cmd[2] = {0x21, 0xb1};
    return i2c_master_transmit(s_scd40_handle, cmd, 2, 100);
}

//1.CD40初始化函数
esp_err_t SCD40_init(i2c_master_bus_handle_t bus_handle){
    if (bus_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // 配置 SCD40 的 I2C 参数
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SCD40_I2C_ADDR,
        .scl_speed_hz = 100000, // 100kHz，与总线一致（调试期统一降速）
    };

    // 挂载到 OLED 所在的同一条总线上
    esp_err_t err = i2c_master_bus_add_device(bus_handle, &dev_cfg, &s_scd40_handle);
    esp_err_t e = i2c_master_probe(bus_handle, SCD40_I2C_ADDR, 100);
    ESP_LOGI(TAG, "SCD40 probe(0x62): %s", esp_err_to_name(e));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SCD40 挂载总线失败: %d", err);
        return err;
    }

    //上电需要一秒
    vTaskDelay(pdMS_TO_TICKS(1000)); //等待1000ms

    // 1. 先发停止命令 (0x3f86)，确保传感器处于可配置的 idle 状态
    uint8_t stop_cmd[2] = {0x3f, 0x86};
    i2c_master_transmit(s_scd40_handle, stop_cmd, 2, 100);
    vTaskDelay(pdMS_TO_TICKS(500));

    // 2. 启动周期性测量 (0x21b1)，传感器开始每 5 秒自动测量一次 CO2
    uint8_t start_cmd[2] = {0x21, 0xb1};
    err = i2c_master_transmit(s_scd40_handle, start_cmd, 2, 100);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "启动 CO2 测量失败");
        return err;
    }

    ESP_LOGI(TAG, "SCD40 初始化并启动测量成功！");
    return ESP_OK;
}

//数据状态确认函数，不确认的话读取会把为测量完成的数据清空
/**
 * @brief 获取数据准备状态
 * @param[out] is_ready 用于接收是否准备好的布尔指针
 * @return esp_err_t 通信是否正常 (ESP_OK 代表线连着且正常)
 */
esp_err_t scd40_get_data_ready_status(bool *is_ready) {
    if (s_scd40_handle == NULL || is_ready == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t cmd[2] = {0xe4, 0xb8};
    uint8_t status_buf[3] = {0};
    
    // 1. 发送命令
    esp_err_t err = i2c_master_transmit(s_scd40_handle, cmd, 2, 100);
    if (err != ESP_OK) return err; // 线断了，直接把错误码向上报！

    vTaskDelay(pdMS_TO_TICKS(1));

    // 2. 接收状态
    err = i2c_master_receive(s_scd40_handle, status_buf, 3, 100);
    if (err != ESP_OK) return err;

    // 3. 校验 CRC
    if (scd40_crc8(&status_buf[0], 2) != status_buf[2]) {
        return ESP_ERR_INVALID_CRC;
    }

    // 4. 解析结果填入指针
    uint16_t status = (status_buf[0] << 8) | status_buf[1];
    *is_ready = ((status & 0x07FF) != 0);

    return ESP_OK; // 通信完全成功！
}

//数据等待时间判断
esp_err_t scd40_wait_data_ready(uint32_t timeout_ms) {
    TickType_t start_tick = xTaskGetTickCount();
    TickType_t max_wait = pdMS_TO_TICKS(timeout_ms);

    while ((xTaskGetTickCount() - start_tick) < max_wait) {
        bool is_ready = false;
        
        // 1. 发起一次状态问询：
        // err 接收通信成败，is_ready 接收硬件就绪状态
        esp_err_t err = scd40_get_data_ready_status(&is_ready);

        // 分支 A：通信断了（拔线或总线死锁），绝不傻等，立刻快速熔断报错！
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SCD40 通信故障 (错误码: %d)，终止等待", err);
            return err;
        }

        // 分支 B：线通畅，且传感器硬件明确表示“测好了”！
        if (is_ready) {
            return ESP_OK; // 任务达成，立刻胜利返回！
        }

        // 分支 C：线通畅，但 5 秒未满还在测量中
        // 必须放在这里休眠 100ms！绝不霸占 CPU，等 100ms 醒来后再进 while 问下一轮
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // 走到这里说明：线虽然连着，但硬生生等满了 timeout_ms 依然没好（传感器内部假死）
    ESP_LOGE(TAG, "SCD40 等待数据超时 (超过了 %d ms)", timeout_ms);
    return ESP_ERR_TIMEOUT;
}

//2.读取CO2
esp_err_t scd40_read_data(uint16_t *co2,float *temperature, float *humidity) {
    if (s_scd40_handle == NULL || co2 == NULL ) {
        return ESP_ERR_INVALID_ARG;
    }

    // 发送读取测量结果命令 (0xec05)
    uint8_t read_cmd[2] = {0xec, 0x05};
    esp_err_t err = i2c_master_transmit(s_scd40_handle, read_cmd, 2, 100);
    if (err != ESP_OK) return err;

    // 2. 等待 1 ms 物理采集
     vTaskDelay(pdMS_TO_TICKS(1));

    // SCD40 每次返回 9 个字节：
    // [CO2高, CO2低, CRC], [温度高, 温度低, CRC], [湿度高, 湿度低, CRC]
    uint8_t rx_buf[9] = {0};
    err = i2c_master_receive(s_scd40_handle, rx_buf, 9, 100);
    if (err != ESP_OK) return err;

    // 校验每个字后面的 CRC (共 3 组)
    if (scd40_crc8(&rx_buf[0], 2) != rx_buf[2]) return ESP_ERR_INVALID_CRC;
    if (scd40_crc8(&rx_buf[3], 2) != rx_buf[5]) return ESP_ERR_INVALID_CRC;
    if (scd40_crc8(&rx_buf[6], 2) != rx_buf[8]) return ESP_ERR_INVALID_CRC;

    // 拼接数据
    *co2         = (rx_buf[0] << 8) | rx_buf[1];
    uint16_t t_raw = (rx_buf[3] << 8) | rx_buf[4];
    uint16_t h_raw = (rx_buf[6] << 8) | rx_buf[7];

    // 如果主函数需要顺便拿温湿度，可以顺手转换（不需要就不用传）
    if (temperature) *temperature = -45.0f + 175.0f * (float)t_raw / 65535.0f;
    if (humidity)    *humidity    = 100.0f * (float)h_raw / 65535.0f;

    return ESP_OK;
}
