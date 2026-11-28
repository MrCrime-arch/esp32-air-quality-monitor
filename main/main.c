#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include <string.h>
#include "esp_log.h"

//硬件驱动头文件
#include "ssd1306.h" // 引用 OLED 库
#include "driver_pms5003.h"
#include "driver/uart.h"
#include <driver_SHT40.h>

#define PMS_UART_PORT      UART_NUM_1        //串口1，发送至屏幕
#define PMS_BAUD_RATE     9600              //PMS_uart波特率

#define I2C_SDA_PIN       GPIO_NUM_8        //OLED_SDA引脚
#define I2C_SCL_PIN       GPIO_NUM_9        //OLED_SCL引脚
static const char *TAG = "MAIN";
SSD1306_t dev; // OLED 设备句柄

//采集任务
void monitor_task(void *pvParameters){
    uint8_t buffer[128];        //接收数据缓冲区
    pms_data_t pms_data ={0};   //大气颗粒检测结果
    char display_buf[32];       //显存
    //温湿度采集结果
    float temp = 0.0f;
    float humi = 0.0f;

    ESP_LOGI(TAG, "传感器物理启动中，正在建立数据对齐...");
    vTaskDelay(pdMS_TO_TICKS(1500)); // ① 等待 1.5 秒，确保传感器已经开始持续吐出数据
    uart_flush_input(PMS_UART_PORT); // ② 倒空缓冲区里的开机启动碎片，从一张白纸开始

    int countdown = 30; //30秒倒计时
    ESP_LOGI(TAG,"开始30秒倒计时数据采集……");

    while(countdown >=0){
        //尝试从串口读取数据，超时设置为500ms
        int len=uart_read_bytes(PMS_UART_PORT,buffer,sizeof(buffer),500/portTICK_PERIOD_MS);

        ESP_LOGI(TAG, "本轮实际从串口抓取到的字节数: len = %d", len);
        bool got_valid_packet = pms5003_read_frame(&pms_data, 1500);
        
        //刷新OLED屏幕显示
        ssd1306_clear_screen(&dev,false);

        //显示标题
        ssd1306_display_text(&dev,0,"AIR Quality", 11,false);

        // === 错误分支处理 ===
        if (!got_valid_packet) {
            ESP_LOGE(TAG, "本轮未能解析出有效传感器数据（可能是线松了或数据损坏）");
            ssd1306_display_text(&dev, 1, "Read Err", strlen("Read Err"), false);
            ssd1306_display_text(&dev, 2, "Read Err", strlen("Read Err"), false);
            ssd1306_display_text(&dev, 3, "Read Err", strlen("Read Err"), false);
        }
        else{
            //显示PM2.5实时浓度
            snprintf(display_buf,sizeof(display_buf),"PM1.0: %4d ug ",pms_data.pm1_0);
            ssd1306_display_text(&dev,1,display_buf,strlen(display_buf),false);
            snprintf(display_buf,sizeof(display_buf),"PM2.5: %4d ug",pms_data.pm2_5);
            ssd1306_display_text(&dev,2,display_buf,strlen(display_buf),false);
            snprintf(display_buf,sizeof(display_buf),"PM10: %4d ug",pms_data.pm10);
            ssd1306_display_text(&dev,3,display_buf,strlen(display_buf),false);

        }

        //显示温湿度数据
        if (sht40_read_data(&temp, &humi) == ESP_OK) {
            ESP_LOGI("MAIN", "温度: %.1f °C, 湿度: %.1f %%", temp, humi);
            snprintf(display_buf,sizeof(display_buf),"T:%.1fC H:%.0f%%",temp,humi);
            ssd1306_display_text(&dev,4,display_buf,strlen(display_buf),false);
        }
        else{
            ESP_LOGW(TAG, "SHT40 温湿度读取失败");
            ssd1306_display_text(&dev,4,"TH:Read Err",12,false);
        }

        //显示倒计时剩余秒数
        if(countdown>0){
            snprintf(display_buf,sizeof(display_buf),"Time left :%2ds",countdown);
        }else{
            snprintf(display_buf,sizeof(display_buf),"Status:DONE!");
        }
        
        ssd1306_display_text(&dev,6,display_buf,strlen(display_buf),false);
        //倒计时递减，一秒刷新一次
        countdown--;
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
    ESP_LOGI(TAG,"30s采集结束，屏幕保持最终数值显示.");
    //采集结束后任务自动挂起，不再执行任何读取操作
    vTaskDelete(NULL);
}

void app_main(void)
{

    //1.初始化OLED屏幕（I2C）
    i2c_master_init(&dev,I2C_SDA_PIN,I2C_SCL_PIN,-1);
    ssd1306_init(&dev,128,64);
    ssd1306_clear_screen(&dev,false);
    ssd1306_display_text(&dev,1,"Sensor Warming……",17,false);
    ssd1306_display_text(&dev,2,"Sensor Warming……",17,false);
    ssd1306_display_text(&dev,3,"Sensor Warming……",17,false);

    //2.初始化PMS5003串口和SHT40_i2c
    pms5003_uart_init();
    sht40_init(I2C_NUM_0);

    //3.创建执行任务
    xTaskCreate(monitor_task,"monitor_task",4096,NULL,5,NULL);
}
