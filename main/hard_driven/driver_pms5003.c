#include "driver_pms5003.h"
#include "esp_log.h"
#include <stddef.h>

static const char *TAG = "PMS5003_DRIVER";

// 初始化串口
void pms5003_uart_init(void)
{
    // 配置串口参数
    uart_config_t uart_config = {
        .baud_rate = PMS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    
    // 安装驱动并配置引脚
    ESP_ERROR_CHECK(uart_param_config(PMS_UART_PORT, &uart_config));        // 1. 将配置写入寄存器
    //2. 把内部串口引擎和外部物理引脚（比如 GPIO 17 和 18）连起来
    ESP_ERROR_CHECK(uart_set_pin(PMS_UART_PORT, PMS_TX_PIN, PMS_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));       
    ESP_ERROR_CHECK(uart_driver_install(PMS_UART_PORT, 256, 0, 0, NULL, 0));        //在内存里开辟一个256字节的缓冲区
    
    ESP_LOGI(TAG, "PMS5003 UART 初始化成功 (TX: GPIO%d, RX: GPIO%d)", PMS_TX_PIN, PMS_RX_PIN);
}

// 解析 PMS5003 的 32 字节数据
bool pms5003_parse_data(uint8_t *buf, pms_data_t *out_data)
{
    if (buf == NULL || out_data == NULL) {
        return false;
    }

    // 1. 检查帧头是否为 0x42 和 0x4D
    if (buf[0] != 0x42 || buf[1] != 0x4D) {
        return false;
    }

    // 2. 累加前 30 个字节计算校验和
    uint16_t check_sum = 0;
    for (int i = 0; i < 30; i++) {
        check_sum += buf[i];
    }

    // 3. 计算传感器给出的校验码 (第 30 字节高位，第 31 字节低位)
    uint16_t sensor_check = (buf[30] << 8) | buf[31];
    if (check_sum != sensor_check) {
        return false; // 校验和不匹配，数据已损坏
    }

    // 4. 提取大气环境下 PM1.0、PM2.5、PM10 的数值 (单位 ug/m3)
    out_data->pm1_0 = (buf[10] << 8) | buf[11];
    out_data->pm2_5 = (buf[12] << 8) | buf[13];
    out_data->pm10  = (buf[14] << 8) | buf[15];

    return true;
}

// 读取数据+状态机
bool pms5003_read_frame(pms_data_t *out_data, uint32_t timeout_ms) {
    uint8_t byte = 0;
    TickType_t start_tick = xTaskGetTickCount();
    TickType_t max_wait = pdMS_TO_TICKS(timeout_ms);

    while ((xTaskGetTickCount() - start_tick) < max_wait) {
        // 1. 等待第一个特征字节 0x42
        if (uart_read_bytes(PMS_UART_PORT, &byte, 1, pdMS_TO_TICKS(50)) <= 0) continue;
        if (byte != 0x42) continue;

        // 2. 紧接着等待第二个特征字节 0x4D
        if (uart_read_bytes(PMS_UART_PORT, &byte, 1, pdMS_TO_TICKS(50)) <= 0) continue;
        if (byte != 0x4D) continue;

        // 已确认帧头，填入帧头确保数据完整性
        uint8_t frame[32];
        frame[0] = 0x42;
        frame[1] = 0x4D;

        // 3. （9600波特率下只需30毫秒）
        int rx_len = uart_read_bytes(PMS_UART_PORT, &frame[2], 30, pdMS_TO_TICKS(100));
        if (rx_len == 30) {
            // 4. 校验并解析
            return pms5003_parse_data(frame, out_data);
        }
    }
    return false; // 超时未等到完整帧
}