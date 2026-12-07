/**
 * @file app_mqtt.c
 * @brief MQTT 上行实现（W1：发布 + LWT + 自动重连）。
 *
 * 设计要点（面试也会问）：
 * 1. 单独一个 mqtt_task，优先级 2（低于 UI 的 3）。网络慢或断线时不能抢
 *    采集(5)、聚合(4) 的 CPU，否则传感器时序会被网络拖坏。
 * 2. 事件回调里只置标志、不发消息。esp-mqtt 的事件回调跑在它自己的任务里，
 *    在回调里调用可能阻塞的 publish 有死锁风险，所以发布统一由 mqtt_task 做。
 * 3. QoS：遥测 0（丢了 30 秒后下一包自然补上）；状态 1 + retain（晚订阅也能看到当前状态）。
 * 4. LWT：硬断电时设备没法自己发 offline，靠 broker 在 keepalive 超时
 *    （30s × 1.5 ≈ 45s）后代发。所以“拔电到 offline 出现”要等几十秒，是正常的。
 * 5. 断线不重建客户端、不手动重连：交给 esp-mqtt 自动重连（间隔 5s），
 *    这里只在事件里记时间戳，用来量“断开 → 重连成功”的耗时。
 */
#include "app_mqtt.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "sdkconfig.h"

#include "app_state.h"
#include "app_telemetry.h"
#include "net_server.h"

static const char *TAG = "MQTT";

#if CONFIG_AQM_MQTT_ENABLE

#define MQTT_TASK_STACK   4096
#define MQTT_TASK_PRIO    2          // 低于 UI(3)：网络永远排在采集/聚合/显示之后
#define MQTT_TICK_MS      1000       // 任务轮询粒度：状态变化最多延迟 1s 上报
#define MQTT_KEEPALIVE_S  30         // broker 约 45s 判定设备失联，然后发 LWT

static esp_mqtt_client_handle_t s_client = NULL;
static volatile bool s_connected = false;
static volatile bool s_need_sync = false;   // 刚连上：补发 online + 当前状态 + 一包遥测

static char s_client_id[16];                // "aqm-" + 6 hex
static char s_topic_tele[40];
static char s_topic_status[40];
static char s_topic_state[40];

static int64_t s_disconnect_us = 0;         // 断开时刻，用来算重连耗时
static bool    s_ever_disconnected = false;
static int32_t s_msg_seq = 0;               // 本机 MQTT 序号，用来数丢包
static dev_state_t s_last_state = DEV_INIT;

/**
 * 从 MAC 生成 client_id 和三个主题。
 * 不硬编码设备名：换板子/重烧固件后 ID 自动跟着芯片走，
 * 并且 client_id 唯一，避免两台设备互相把对方踢下线。
 */
static void build_ids(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    char dev_id[8];
    snprintf(dev_id, sizeof(dev_id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_client_id, sizeof(s_client_id), "aqm-%s", dev_id);
    snprintf(s_topic_tele,   sizeof(s_topic_tele),   "aqm/%s/telemetry", dev_id);
    snprintf(s_topic_status, sizeof(s_topic_status), "aqm/%s/status",    dev_id);
    snprintf(s_topic_state,  sizeof(s_topic_state),  "aqm/%s/state",     dev_id);
}

/** 发一包遥测。返回 false 表示这次没发出去（断线/内存不足），下个周期再试。 */
static bool pub_telemetry(void)
{
    sensor_data_t snap;
    bool has = net_server_get_latest(&snap);

    cJSON *root = app_telemetry_build(&snap, has);
    if (root == NULL) {
        ESP_LOGW(TAG, "遥测 JSON 构造失败（内存不足），跳过本周期");
        return false;
    }
    // msg_seq 是 MQTT 自己的序号（不是 PMS 帧序号），订阅端可以据此发现缺包。
    cJSON_AddNumberToObject(root, "msg_seq", ++s_msg_seq);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        ESP_LOGW(TAG, "遥测 JSON 序列化失败（内存不足），跳过本周期");
        return false;
    }

    // QoS0 是同步写 socket，会在本任务（优先级 2）里阻塞，不碰采集路径。
    int msg_id = esp_mqtt_client_publish(s_client, s_topic_tele, json, 0, 0, 0);
    if (msg_id < 0) {
        ESP_LOGW(TAG, "遥测发布失败(msg_id=%d)，下个周期重试", msg_id);
    } else {
        ESP_LOGI(TAG, "遥测 #%" PRId32 " %uB -> %s",
                 s_msg_seq, (unsigned)strlen(json), s_topic_tele);
        ESP_LOGD(TAG, "payload: %s", json);   // 要看内容就把日志级别调到 DEBUG
    }
    cJSON_free(json);
    return msg_id >= 0;
}

/** 发在线/离线状态（retained，QoS1）。 */
static void pub_status(const char *status)
{
    int msg_id = esp_mqtt_client_publish(s_client, s_topic_status, status, 0, 1, 1);
    ESP_LOGI(TAG, "status -> %s (msg_id=%d)", status, msg_id);
}

/** 发设备状态机状态（retained，QoS1）：晚订阅/网页端也能立刻知道当前是 DEGRADED 还是 ERROR。 */
static void pub_state(const char *state)
{
    int msg_id = esp_mqtt_client_publish(s_client, s_topic_state, state, 0, 1, 1);
    ESP_LOGI(TAG, "state -> %s (msg_id=%d)", state, msg_id);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        int64_t now_us = esp_timer_get_time();
        if (s_ever_disconnected) {
            ESP_LOGI(TAG, "连接建立：距上次断开 %" PRId64 " ms",
                     (now_us - s_disconnect_us) / 1000);
        } else {
            ESP_LOGI(TAG, "首次连接成功 (%s)", CONFIG_AQM_MQTT_BROKER_URI);
        }
        s_connected = true;
        s_need_sync = true;      // 真正的发布交给 mqtt_task
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        s_disconnect_us = esp_timer_get_time();
        s_ever_disconnected = true;
        ESP_LOGW(TAG, "连接断开，esp-mqtt 自动重连中（间隔 %d ms）", 5000);
        break;
    case MQTT_EVENT_ERROR:
        if (ev != NULL && ev->error_handle != NULL) {
            if (ev->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                // broker 没启动 / Windows 防火墙 / IP 填错，都会走到这里。
                ESP_LOGW(TAG, "传输层错误：sock_errno=%d（先查 broker 是否在跑、1883 是否放行）",
                         ev->error_handle->esp_transport_sock_errno);
            } else {
                ESP_LOGW(TAG, "MQTT 错误：type=%d", ev->error_handle->error_type);
            }
        }
        break;
    default:
        break;
    }
}

static void mqtt_task(void *arg)
{
    (void)arg;

    s_last_state = app_state_get();
    TickType_t last_pub = xTaskGetTickCount() -
                          pdMS_TO_TICKS((uint32_t)CONFIG_AQM_MQTT_PERIOD_S * 1000U);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(MQTT_TICK_MS));

        if (!s_connected) {
            continue;   // 断线期间不发；断开/重连日志由事件回调负责
        }

        // 刚连上：把 online + 当前状态 + 一包遥测一起补发，避免订阅端空等一个周期。
        if (s_need_sync) {
            s_need_sync = false;
            pub_status("online");
            pub_state(app_state_name(s_last_state));
            pub_telemetry();
            last_pub = xTaskGetTickCount();
        }

        // 状态变化立即上报，不必等到下一个遥测周期。
        dev_state_t st = app_state_get();
        if (st != s_last_state) {
            ESP_LOGI(TAG, "状态变化 %s -> %s", app_state_name(s_last_state), app_state_name(st));
            pub_state(app_state_name(st));
            s_last_state = st;
        }

        if ((TickType_t)(xTaskGetTickCount() - last_pub) >=
            pdMS_TO_TICKS((uint32_t)CONFIG_AQM_MQTT_PERIOD_S * 1000U)) {
            last_pub = xTaskGetTickCount();
            pub_telemetry();
            // 注意：ESP-IDF 的 uxTaskGetStackHighWaterMark 返回“剩余字节数”，
            // 不是上游 FreeRTOS 文档写的 words（IDF 把栈深度参数也定义成字节）。
            ESP_LOGI(TAG, "heap=%" PRIu32 " stack_free=%u/%d B",
                     esp_get_free_heap_size(),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL), MQTT_TASK_STACK);
        }
    }
}

void app_mqtt_start(void)
{
    build_ids();

    esp_mqtt_client_config_t cfg = {0};
    cfg.broker.address.uri = CONFIG_AQM_MQTT_BROKER_URI;
    cfg.credentials.client_id = s_client_id;

    cfg.session.keepalive = MQTT_KEEPALIVE_S;
    cfg.session.disable_clean_session = false;   // clean session：broker 不替我们排 QoS1 积压
    cfg.session.last_will.topic = s_topic_status;
    cfg.session.last_will.msg = "offline";
    cfg.session.last_will.msg_len = 7;
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;

    cfg.network.reconnect_timeout_ms = 5000;
    cfg.network.timeout_ms = 10000;
    cfg.network.disable_auto_reconnect = false;

    s_client = esp_mqtt_client_init(&cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init 失败（内存不足？）");
        return;
    }

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    esp_err_t err = esp_mqtt_client_start(s_client);   // 非阻塞
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start 失败: %s", esp_err_to_name(err));
        return;
    }

    if (xTaskCreate(mqtt_task, "mqtt_task", MQTT_TASK_STACK, NULL, MQTT_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "mqtt_task 创建失败（内存不足）");
        return;
    }

    ESP_LOGI(TAG, "MQTT 启动: broker=%s client_id=%s 周期=%ds",
             CONFIG_AQM_MQTT_BROKER_URI, s_client_id, CONFIG_AQM_MQTT_PERIOD_S);
}

#else  /* !CONFIG_AQM_MQTT_ENABLE */

void app_mqtt_start(void)
{
    ESP_LOGI(TAG, "MQTT 未启用（menuconfig -> AQM MQTT -> Enable MQTT publish）");
}

#endif /* CONFIG_AQM_MQTT_ENABLE */
