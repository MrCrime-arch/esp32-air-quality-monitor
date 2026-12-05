#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"          //创建任务头文件
#include "freertos/queue.h"         //队列头文件
#include "freertos/semphr.h"        //互斥头文件
#include "driver/gpio.h"
#include <string.h>
#include "esp_log.h"

//硬件驱动头文件
#include "ssd1306.h" // 引用 OLED 库
#include "driver_pms5003.h"
#include "driver/uart.h"
#include <driver_SHT40.h>
#include <driver_SCD40.h>

//结构体头文件
#include <sensor_types.h>
#include "app_state.h"

#define PMS_UART_PORT      UART_NUM_1        //串口1，发送至屏幕
#define PMS_BAUD_RATE     9600              //PMS_uart波特率
#define I2C_SDA_PIN       GPIO_NUM_8        //OLED_SDA引脚
#define I2C_SCL_PIN       GPIO_NUM_9        //OLED_SCL引脚
#define I2C_FREQ_HZ         100000


static const char *TAG = "MAIN_M2";

//队列与互斥锁
QueueHandle_t g_sensor_queue= NULL;
static QueueHandle_t g_raw_queue = NULL;
static QueueHandle_t g_ui_queue = NULL;
static SemaphoreHandle_t g_i2c_mutex = NULL;

// I2C 总线与 OLED 句柄
static SSD1306_t dev; // OLED 设备句柄

//环形缓冲区
static sensor_ring_buf_t g_ring = {0};
//后续的http接口
static SemaphoreHandle_t g_ring_mutex;

static void ring_buf_push(sensor_ring_buf_t *rb, const aqm_point_t *item){
    rb->buf[rb->head] = *item;
    rb->head = (rb->head + 1) % RING_BUF_LEN;
    if (rb->count < RING_BUF_LEN) {
        rb->count++;
    } else {
        rb->tail = (rb->tail + 1) % RING_BUF_LEN;
    }
}

// 读取快照：按时间从旧到新拷贝，最多 max_points 个，最近 minutes 分钟
size_t ring_buf_snapshot(aqm_point_t *dst, size_t max_points, uint32_t minutes)
{
    if (dst == NULL || max_points == 0) return 0;

    xSemaphoreTake(g_ring_mutex, portMAX_DELAY);

    size_t n = g_ring.count;
    if (minutes > 0 && n > (size_t)minutes) n = (size_t)minutes;
    if (n > max_points) n = max_points;

    size_t oldest = (g_ring.head + RING_BUF_LEN - g_ring.count) % RING_BUF_LEN;
    size_t start  = (oldest + (g_ring.count - n)) % RING_BUF_LEN;

    for (size_t i = 0; i < n; i++) {
        dst[i] = g_ring.buf[(start + i) % RING_BUF_LEN];
    }

    xSemaphoreGive(g_ring_mutex);
    return n;
}


//任务1：统一采集PMS5003、SHT40、SCD40
static void pms_collector_task(void *pvParameters){
    pms_data_t pms_data ={0};               //PMS传感器数据结构体
    uint32_t packet_seq = 0;                //包序列号
    uint16_t last_co2 =0;                   //最近一次co2数据
    uint32_t last_co2_ms = 0;               //最近一次co2数据的时间戳
    bool has_last_co2 = false;              //最近一次co2数据的有效性
    const uint32_t CO2_STALE_MS = 15000;    //15秒内未更新CO2数据判定超时
    static uint32_t scd_comm_fail = 0;
    static uint32_t last_scd_retry_ms = 0;

    while(1){
        sensor_data_t pkt={0};          //2.创建包
        pkt.seq=packet_seq++;           //序号自增
        pkt.timestamp_ms=xTaskGetTickCount()*portTICK_PERIOD_MS;   //获取当前系统运行毫秒数
        
        // ================= 1. 采集 PMS5003 =================
        if(pms5003_read_frame(&pms_data ,1500)){

            pkt.pm1_0=pms_data.pm1_0;
            pkt.pm2_5=pms_data.pm2_5;
            pkt.pm10 =pms_data.pm10;
            pkt.pms_valid = true;   //表示数据有效

        }
        else{
            ESP_LOGW("COLLECT","Seq %lu: PMS5003  读帧失败",pkt.seq);
        }
        
        // ================= 2. 采集 SHT40 与 SCD40 (共用 I2C 总线锁) =================
        if(xSemaphoreTake(g_i2c_mutex,pdMS_TO_TICKS(300)) == pdTRUE){
            // --- SHT40 采样 ---
            float t = 0.0f, h = 0.0f;
            esp_err_t sht_err = sht40_read_data(&t, &h);
            if(sht_err == ESP_OK){
                pkt.temperature = t;
                pkt.humidity = h;
                pkt.sht_valid = true;
            } else {
                pkt.sht_valid = false;
                //ESP_LOGW("COLLECT", "Seq %lu : SHT40 读取失败", pkt.seq);
                ESP_LOGW("COLLECT", "SHT40 读取失败，错误码: %s", esp_err_to_name(sht_err));
            }

             // --- SCD40 状态机与采样 ---
            bool scd_ready = false;
            esp_err_t status_err = scd40_get_data_ready_status(&scd_ready);

            // 触发重初始化：I2C 不通，或曾经有数据但已过期（周期测量配置丢失）
            bool scd_lost = has_last_co2 &&
                            ((pkt.timestamp_ms - last_co2_ms) > CO2_STALE_MS);
            bool scd_fault = (status_err != ESP_OK) || scd_lost;

            if (scd_fault) {
                scd_comm_fail++;
                if (scd_comm_fail >= 3 &&
                    (pkt.timestamp_ms - last_scd_retry_ms) >= 10000) {   // 5s -> 10s
                    last_scd_retry_ms = pkt.timestamp_ms;
                    esp_err_t e = scd40_start_measurement();
                    ESP_LOGW("COLLECT", "SCD40 re-start: %s", esp_err_to_name(e));
                }
            } else {
                scd_comm_fail = 0;
            }
            //确认SCD40数据准备完毕且CRC校验正确，那就采集数据
            if(status_err == ESP_OK && scd_ready ){
                //状态1.数据就绪，发起正是读取
                uint16_t co2_val =0;                //SCD40采集的CO2
                float scd_t = 0.0f,scd_h =0.0f;     //SCD40采集的温湿度数据
                esp_err_t read_err = scd40_read_data(&co2_val, &scd_t, &scd_h);

                //检查读取状态，没有问题则更新数据
                if(read_err == ESP_OK){
                    pkt.co2= co2_val;
                    pkt.scd_valid= true;
                    pkt.scd_health = SENSOR_STATE_OK; // 数据有效性状态写入结构体
                    last_co2 = co2_val;         //更新最近一次co2数据
                    last_co2_ms = pkt.timestamp_ms ;    //记录当前时间戳，用来比对是否未更新
                    has_last_co2 = true;
                }
                //SCD40_CRC校验错误，此次数据不可信
                else if (read_err == ESP_ERR_INVALID_CRC) {
                    pkt.scd_valid = false;
                    pkt.scd_health = SENSOR_STATE_CRC_ERR;
                }
                //其他原因一律更新为不可信
                else{
                    pkt.scd_valid = false;
                    pkt.scd_health = SENSOR_STATE_COMM_ERR;
                }
            }
           
            //状态2.线路正常，处于5秒测量等待周期内
            else if(status_err == ESP_OK && !scd_ready){
                pkt.scd_valid = false;
                //SCD40 约5秒更新一次：未到新周期时保留最近有效CO2值，但最近有效CO2值，但 scd_valid 标为 false 表示非本拍新测
                if(has_last_co2 && ((pkt.timestamp_ms - last_co2_ms) <= CO2_STALE_MS)){
                    pkt.co2 = last_co2;                         //先用旧值，
                    pkt.scd_health=SENSOR_STATE_WAITING;       //说明SCD40通信正常，但是还未到测量时间
                }
                 //2、数据准备好了，但是CRC校验失败！说明受到干扰
                else {
                    pkt.scd_health=SENSOR_STATE_TIMEOUT;       //超过15秒依然没有新数据，芯片假死超时
                    pkt.co2=0;
                }
            }
            //CRC校验出错
            else if(status_err == ESP_ERR_INVALID_CRC){
                pkt.scd_health=SENSOR_STATE_CRC_ERR;
                pkt.scd_valid = false;
            }
            else{
            // I2C NACK、断线、接触不良
                    pkt.scd_valid = false;
                    pkt.scd_health = SENSOR_STATE_COMM_ERR;
            }

            xSemaphoreGive(g_i2c_mutex); // 释放锁
        } 
        else {
            ESP_LOGW("COLLECT", "Seq %lu: 获取 I2C 锁超时", pkt.seq);
        }

        // ================= 3. 全量数据单次投递 (唯一出口) =================
        if(xQueueSend(g_raw_queue, &pkt, pdMS_TO_TICKS(100)) != pdTRUE){
            ESP_LOGW("COLLECT", "g_raw_queue 已满，丢弃 Seq %lu", pkt.seq);
        } else {
            ESP_LOGI("COLLECT", "Seq %lu: 完整数据包投递成功 (PM2.5:%d, T:%.1f, CO2:%d)",
                     pkt.seq, pkt.pm2_5, pkt.temperature, pkt.co2);
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

//任务3：UI显示 
static void ui_display_task(void *pvParameters){
    sensor_data_t pkt = {0};   //本地拆包变量
    char line_buf[32];

    //如果在500ms内
    if(xSemaphoreTake(g_i2c_mutex,pdMS_TO_TICKS(500)) == pdTRUE){
        ssd1306_clear_screen(&dev,false);
        ssd1306_display_text(&dev,0,"Air Monitor M2",14,false);
        xSemaphoreGive(g_i2c_mutex);
    }

    
    while(1){
        //从队列中接收数据包放入 pkt
        //设置超时时间为2000ms。采集周期约1.05s，2s超时避免误报
        if(xQueueReceive(g_ui_queue,&pkt,pdMS_TO_TICKS(2000)) == pdTRUE){
            if(xSemaphoreTake(g_i2c_mutex,pdMS_TO_TICKS(300)) == pdTRUE){
                //判断包数据的有效性，有效则刷新OLED显示
                // --- 渲染 PM 数据 ---
                if (pkt.pms_valid) {
                    //刷新PM2.5
                    snprintf(line_buf, sizeof(line_buf), "PM2.5: %4u ug", pkt.pm2_5);
                    ssd1306_display_text(&dev, 1, line_buf, strlen(line_buf), false);

                    //刷新PM10
                    snprintf(line_buf, sizeof(line_buf), "PM10 : %4u ug", pkt.pm10);
                    ssd1306_display_text(&dev, 2, line_buf, strlen(line_buf), false);
                } else {
                    ssd1306_display_text(&dev, 1, "PM2.5: Err      ", 16, false);
                    ssd1306_display_text(&dev, 2, "PM10 : Err      ", 16, false);
                }

                // --- 渲染温湿度数据 ---
                if (pkt.sht_valid) {
                    snprintf(line_buf, sizeof(line_buf), "T:%4.1fC H:%4.1f%%", pkt.temperature, pkt.humidity);
                    ssd1306_display_text(&dev, 3, line_buf, strlen(line_buf), false);
                } else {
                    ssd1306_display_text(&dev, 3, "T/H  : Err      ", 16, false);
                }

                // --- 渲染 CO2 数据 (基于健康状态机，彻底消除 4 秒闪烁) ---
                if(pkt.scd_valid){
                    //状态A.本拍成功采集数据
                    snprintf(line_buf, sizeof(line_buf), "CO2  : %4u ppm ", pkt.co2);
                    ssd1306_display_text(&dev, 4, line_buf, strlen(line_buf), false);
                }
                //状态B.处于采集周期内，显示历史有效值并用 *标识
                else if(pkt.co2 > 0){
                    //处于5 秒等待周期内：保留上一拍的数据，但需要表明 *
                    snprintf(line_buf,sizeof(line_buf),"CO2  : %4u ppm*",pkt.co2);
                    ssd1306_display_text(&dev,4,line_buf,16,false);
                }
                //状态C.CO2为0（代表从未成功读取到数据，或者长期超市失效）
                else {
                    if (pkt.timestamp_ms < 8000) {
                        // 开机前 8 秒内：合理允许的热机等待期
                        ssd1306_display_text(&dev, 4, "CO2  : WarmUp... ", 16, false);
                    } else {
                        // 超过 8 秒还拿不到数据：说明硬件或通信彻底崩了，拉响警报！
                        ssd1306_display_text(&dev, 4, "CO2  : Line Err  ", 16, false);
                    }
                }

                //============数据的有效性判定==============//
                dev_state_t st = app_state_get();
                uint8_t bad = app_state_bad_mask();
                char badbuf[16];
                app_state_bad_names(bad, badbuf, sizeof(badbuf));

                switch (st) {
                case DEV_RUN:
                    snprintf(line_buf, sizeof(line_buf), "STATE: RUN");
                    break;
                case DEV_INIT:
                    snprintf(line_buf, sizeof(line_buf), "STATE: INIT");
                    break;
                case DEV_DEGRADED:
                    if (bad == 0) {
                        snprintf(line_buf, sizeof(line_buf), "RECOVERING...");
                    } else {
                        snprintf(line_buf, sizeof(line_buf), "DEGRADED:%s", badbuf);
                    }
                    break;
                case DEV_ERROR:
                    snprintf(line_buf, sizeof(line_buf), "STATE: ERROR");
                    break;
                default:
                    snprintf(line_buf, sizeof(line_buf), "STATE: ?");
                    break;
                }
                ssd1306_display_text(&dev, 5, line_buf, strlen(line_buf), false);

                //底部提示信息
                snprintf(line_buf, sizeof(line_buf), "Seq:%-6lu OK   ", pkt.seq);
                ssd1306_display_text(&dev, 6, line_buf, strlen(line_buf), false); 
                xSemaphoreGive(g_i2c_mutex);        //解锁，释放I2C给任务一
            }
            else{
                //没有拿到I2C总线互斥锁的失败处理
                ESP_LOGW("UI_TASK", "I2C 总线繁忙，跳过本帧渲染");
            }
        }
        else{
            //对应判断是否 1秒内难道数据判断失败处理
            ESP_LOGW("UI_TASK", "上游数据源无响应 (超时 2000ms)");
        }
    }
}

//任务2：消费队列：1 Min聚合数据并发送给任务三显示
static void data_agg_task(void *pvParameters){
    (void)pvParameters;
    sensor_data_t pkt ={0};

    uint32_t win_start = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);      //记录当前程序运行时间
    uint32_t n_total = 0, n_pms=0,n_sht =0 ,n_scd =0;                               //有效数据个数
    double sum_pm25=0.0,sum_temp=0.0,sum_hum=0.0,sum_co2=0.0,sum_pm10 = 0.0;                       //数据总和，用于求平均值


    while(1){
        //2s 之内能收到数据，则累加并更新
        if(xQueueReceive(g_raw_queue,&pkt,pdMS_TO_TICKS(2000)) == pdTRUE){
            app_state_update(&pkt);       // 新增：每个包更新一次设备状态
            //计算平均数据，
            n_total++;

            if(pkt.pms_valid){
                sum_pm25 += pkt.pm2_5;
                sum_pm10 += pkt.pm10;
                n_pms++;
            }
            if(pkt.sht_valid){
                sum_temp += pkt.temperature;
                sum_hum += pkt.humidity;
                n_sht++;
            }
            if(pkt.scd_valid){
                sum_co2 += pkt.co2;
                n_scd++;
            }

            //推送最新一包数据给UI任务显示
            xQueueOverwrite(g_ui_queue,&pkt);
        }

        //计算当前时间
        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        //计算是否超过 1 Min，超过则计算1min平均值
        if((now_ms - win_start )>= AGG_WINDOW_MS){
            min_agg_t agg = {
                .window_start_ms = win_start,
                .sample_count    = n_total,
                .pms_ok_count    = n_pms,
                .sht_ok_count    = n_sht,       //记录Co2数据数量，用于平均值计算
                .scd_ok_count    = n_scd,       //记录Co2数据数量，用于平均值计算
                .avg_pm2_5       = (n_pms > 0) ? (float)(sum_pm25 / n_pms) : 0.0f,
                .avg_pm10 = (n_pms > 0) ? (float)(sum_pm10 / n_pms) : 0.0f,
                .avg_temp        = (n_sht > 0) ? (float)(sum_temp / n_sht) : 0.0f,
                .avg_hum         = (n_sht > 0) ? (float)(sum_hum  / n_sht) : 0.0f,
                .avg_co2         = (n_scd > 0) ? (float)(sum_co2  / n_scd) : 0.0f,
            };
            aqm_point_t pt = {
                .uptime_s     = win_start / 1000U,
                .co2_ppm      = (n_scd > 0) ? (uint16_t)(agg.avg_co2 + 0.5f) : 0xFFFF,
                .pm2_5        = (n_pms > 0) ? (uint16_t)(agg.avg_pm2_5 + 0.5f) : 0xFFFF,
                .pm10         = (n_pms > 0) ? (uint16_t)(agg.avg_pm10 + 0.5f) : 0xFFFF,
                .temp_c_x100  = (n_sht > 0) ? (int16_t)(agg.avg_temp * 100.0f) : INT16_MIN,
                .rh_x100      = (n_sht > 0) ? (uint16_t)(agg.avg_hum * 100.0f) : 0xFFFF,
                .sample_count = (uint8_t)(n_total > 255U ? 255U : n_total),
                .quality      = (uint8_t)((n_pms > 0 ? 0x01 : 0) |
                                        (n_scd > 0 ? 0x02 : 0) |
                                        (n_sht > 0 ? 0x04 : 0)),
            };
            xSemaphoreTake(g_ring_mutex, portMAX_DELAY);
            ring_buf_push(&g_ring, &pt);
            xSemaphoreGive(g_ring_mutex);

            //发送一下提示信息，表示完成一包样本
           ESP_LOGI("AGG_1MIN",
                "[%lu ms] 样本:%lu | PM2.5:%.1f(%lu) | T:%.1fC H:%.1f%%(%lu) | CO2:%.0f(%lu) | 环存:%u | pt(co2=%u,pm2.5=%u,q=0x%02x)",
                (unsigned long)agg.window_start_ms,
                (unsigned long)agg.sample_count,
                agg.avg_pm2_5,
                (unsigned long)agg.pms_ok_count,
                agg.avg_temp,
                agg.avg_hum,
                (unsigned long)agg.sht_ok_count,
                agg.avg_co2,
                (unsigned long)agg.scd_ok_count,
                (unsigned)g_ring.count,
                (unsigned)pt.co2_ppm,
                (unsigned)pt.pm2_5,
                (unsigned)pt.quality);
            // 重置下一个 1 分钟窗口
           win_start += AGG_WINDOW_MS;
            n_total = n_pms = n_sht = n_scd = 0;
            sum_pm25 = sum_pm10 = sum_temp = sum_hum = sum_co2 = 0.0;
        }
    }
}



void app_main(void)
{
    // 1. 创建互斥锁，并检查互斥锁是否成功
    g_i2c_mutex = xSemaphoreCreateMutex();
    if (g_i2c_mutex == NULL) {
        ESP_LOGE("MAIN", "内存不足，I2C 互斥锁创建失败！");
        return;
    }

    // 2. 初始化 OLED 屏幕（I2C）
    i2c_master_init(&dev, I2C_SDA_PIN, I2C_SCL_PIN, -1);
    ssd1306_init(&dev, 128, 64);
    ssd1306_clear_screen(&dev, false);
    ssd1306_display_text(&dev, 1, "Sensor Warming...", 17, false);
    ssd1306_display_text(&dev, 2, "Sensor Warming...", 17, false);
    ssd1306_display_text(&dev, 3, "Sensor Warming...", 17, false);
    
    // 3. 初始化硬件底层驱动
    pms5003_uart_init();
    sht40_init(dev._i2c_bus_handle); // 传入 OLED 的 I2C 总线句柄
    SCD40_init(dev._i2c_bus_handle); // 同样挂载在 OLED 同一组 I2C 总线上

    app_state_init();

    // 4. 创建真正的两道队列管线，并检查它们
    g_raw_queue = xQueueCreate(16, sizeof(sensor_data_t));
    g_ui_queue  = xQueueCreate(1, sizeof(sensor_data_t));
    g_ring_mutex = xSemaphoreCreateMutex();
    if (g_ring_mutex == NULL) {
        ESP_LOGE("MAIN", "内存不足，ring 互斥锁创建失败！");
        return;
    }

    if (g_raw_queue == NULL || g_ui_queue == NULL) {
        ESP_LOGE(TAG, "内存不足，数据队列创建失败！");
        return;
    }

    // 5. 启动三大独立任务
    xTaskCreate(pms_collector_task, "collector_task", 4096, NULL, 5, NULL); // 任务 1：统一采集
    xTaskCreate(data_agg_task,      "data_agg_task",  4096, NULL, 4, NULL); // 任务 2：1min 聚合与环存
    xTaskCreate(ui_display_task,    "ui_display_task",4096, NULL, 3, NULL); // 任务 3：UI 刷新

    ESP_LOGI(TAG, "M2 系统多任务启动完成");
}