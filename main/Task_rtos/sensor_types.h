#ifndef SENSOR_TYPES_H
#define SENSOR_TYPES_H

#include <stdint.h>
#include <stdbool.h>

#define RING_BUF_LEN    1440  // 24h × 60min，1 分钟 1 个点
#define AGG_WINDOW_MS   60000 //1 分钟聚合窗口

//数据状态区分枚举
typedef enum {
    SENSOR_STATE_OK = 0,         // 状态1：本拍全新有效数据
    SENSOR_STATE_WAITING,        // 状态2：通信正常，测量周期未满等待中 (<15s)
    SENSOR_STATE_TIMEOUT,        // 状态2超时：通信正常，但超长周期未就绪 (>15s)
    SENSOR_STATE_CRC_ERR,        // 状态3：CRC 校验失败（总线干扰/毛刺）
    SENSOR_STATE_COMM_ERR,       // 状态4：I2C NACK / 断线 / 总线挂死
} sensor_health_t;

// PMS5003结构体
typedef struct {
    uint32_t seq;            // 帧序号 (0, 1, 2...)，用来抓包和监控丢包
    uint32_t timestamp_ms;   // 采样时间戳 (毫秒)，供 1分钟 聚合计算使用

    // 物理测量数据
    uint16_t pm1_0;          // PM1.0 (ug/m3)
    uint16_t pm2_5;          // PM2.5 (ug/m3)
    uint16_t pm10;           // PM10  (ug/m3)
    float    temperature;    // 温度 (°C)
    float    humidity;       // 湿度 (%RH)
    uint16_t co2;            // CO2  (ppm)

    // 传感器健康标志位 (解决拔线和数据有效性歧义)
    bool pms_valid;          // PMS5003 是否在线且数据有效
    bool sht_valid;          // SHT40   是否在线且数据有效
    bool scd_valid;          // SCD40   是否在线且数据有效
    sensor_health_t scd_health;     //SCD数据状态位
} sensor_data_t;

// 1 分钟聚合结果（日志/调试用）
typedef struct {
    uint32_t window_start_ms;
    uint32_t sample_count;
    uint32_t pms_ok_count;
    uint32_t sht_ok_count;
    uint32_t scd_ok_count;
    float    avg_pm2_5;
    float    avg_pm10;
    float    avg_temp;
    float    avg_hum;
    float    avg_co2;
} min_agg_t;

// 环形缓冲区里存的“1 分钟点”，16 字节
typedef struct {
    uint32_t uptime_s;      // 设备运行秒数（win_start / 1000）
    uint16_t co2_ppm;       // 0xFFFF = 无效
    uint16_t pm2_5;         // 0xFFFF = 无效
    uint16_t pm10;          // 0xFFFF = 无效
    int16_t  temp_c_x100;   // 20.85°C -> 2085；INT16_MIN = 无效
    uint16_t rh_x100;       // 68.10% -> 6810；0xFFFF = 无效
    uint8_t  sample_count;  // 本分钟样本数（0-60，最大 255）
    uint8_t  quality;       // bit0 PM, bit1 CO2, bit2 TH
} aqm_point_t;

// 环形缓冲区：存 1 分钟点，1440 点 = 24h
typedef struct {
    aqm_point_t buf[RING_BUF_LEN];
    size_t head;        // 下一个写入位置
    size_t tail;        // 最旧数据位置
    size_t count;       // 当前有效元素个数
} sensor_ring_buf_t;



#endif // SENSOR_TYPES_H