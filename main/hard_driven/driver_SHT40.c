#include "driver_SHT40.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "SHT40";
static i2c_master_dev_handle_t s_sht40_handle = NULL; // SHT40 专用设备句柄

// CRC-8 校验函数
static uint8_t sht40_crc8(const uint8_t *data, int len) {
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

// 初始化：向总线添加 SHT40 设备
esp_err_t sht40_init(i2c_master_bus_handle_t bus_handle) {
    if (bus_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // 配置 SHT40 的 I2C 参数
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT40_I2C_ADDR,
        .scl_speed_hz = 100000 , // 100kHz，与总线一致（调试期统一降速）
    };

    // 挂载到 OLED 所在的同一条总线上
    esp_err_t err = i2c_master_bus_add_device(bus_handle, &dev_cfg, &s_sht40_handle);
    esp_err_t e = i2c_master_probe(bus_handle, SHT40_I2C_ADDR, 100);
    ESP_LOGI(TAG, "SHT40 probe(0x44): %s", esp_err_to_name(e));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SHT40 挂载总线失败: %d", err);
        return err;
    }


    ESP_LOGI(TAG, "SHT40 (新版I2C驱动) 挂载成功!");
    return ESP_OK;
}

// 读取并计算温湿度
esp_err_t sht40_read_data(float *temperature, float *humidity) {
    if (s_sht40_handle == NULL || temperature == NULL || humidity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t cmd = SHT40_CMD_MEASURE_HIGH;
    uint8_t rx_buf[6] = {0};

    // 1. 发送测量命令 (新版 API: i2c_master_transmit)
    esp_err_t err = i2c_master_transmit(s_sht40_handle, &cmd, 1, 100);
    if (err != ESP_OK) {
        return err;
    }

    // 2. 等待 SHT40的物理采集 注：这里未必是一个固定的时间而是距离下一个tick
    vTaskDelay(pdMS_TO_TICKS(SHT40_MEASURE_WAIT_MS));

    // 3. 读取 6 字节数据 (新版 API: i2c_master_receive)
    err = i2c_master_receive(s_sht40_handle, rx_buf, sizeof(rx_buf), 100);
    if (err != ESP_OK) {
        return err;
    }

    // 4. CRC 校验
    if (sht40_crc8(&rx_buf[0], 2) != rx_buf[2]) return ESP_ERR_INVALID_CRC;
    if (sht40_crc8(&rx_buf[3], 2) != rx_buf[5]) return ESP_ERR_INVALID_CRC;

    // 5. 公式计算
    uint16_t s_t  = (rx_buf[0] << 8) | rx_buf[1];
    uint16_t s_rh = (rx_buf[3] << 8) | rx_buf[4];

    *temperature = -45.0f + 175.0f * (float)s_t / 65535.0f;
    *humidity    =  -6.0f + 125.0f * (float)s_rh / 65535.0f;

    // 6. 截断保护
    if (*humidity < 0.0f)   *humidity = 0.0f;
    if (*humidity > 100.0f) *humidity = 100.0f;

    return ESP_OK;
}