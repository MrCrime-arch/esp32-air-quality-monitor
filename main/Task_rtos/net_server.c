/**
 * @file net_server.c
 * @brief WiFi STA + HTTP API 的实现。
 *
 * 这个文件只做三件事：
 * 1. 保存“最新一包”传感器数据，供 /api/now 查询；
 * 2. 连接 WiFi（STA 模式，只支持 2.4GHz）；
 * 3. 启动 HTTP 服务器，提供 /api/now 和 /api/history。
 *
 * 不负责：采集、聚合、显示、状态机。那些在 main.c/app_state.c 里。
 * 这样分层的好处是：网络挂了不影响采集，采集改动也不影响 HTTP。
 */
#include "net_server.h"
#include "app_ringbuf.h"
#include "app_state.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"   // IPSTR/IP2STR，用于打印分配的 IP
#include "esp_event.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "mdns.h"      // mDNS：让局域网用 http://aqm.local/ 访问
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>     // snprintf

static const char *TAG = "NET";

// ======================= 最新数据快照 =======================
// data_agg_task 每收到一包就更新这里；HTTP 回调读这里。
// 用互斥锁保证 HTTP 不会读到“写了一半”的结构体。
static SemaphoreHandle_t s_latest_mutex = NULL;
static sensor_data_t s_latest;
static bool s_has_latest = false;

// 最近分配的 IPv4 字符串，OLED 开机前 15 秒会显示它。
// 事件回调和 UI 任务之间只读/写这 16 字节；最坏情况是显示一帧半截 IP，
// 下一帧就会恢复，不需要额外加锁。
static char s_ip_str[16] = "0.0.0.0";

// ======================= WiFi 事件 =======================
static EventGroupHandle_t s_wifi_events = NULL;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
static int s_retry_count = 0;

// JSON 里的“无效值”哨兵，和 aqm_point_t 里的约定保持一致。
#define INVALID_U16 0xFFFF
#define INVALID_I16 INT16_MIN

// ESP-IDF 的 EMBED_TXTFILES("web/index.html") 会把 HTML 嵌进固件，
// 并生成这个链接符号；TXTFILES 会在末尾补一个 '\0'，所以可以直接当 C 字符串用。
extern const uint8_t index_html_start[] asm("_binary_index_html_start");

void net_server_init(void)
{
    s_latest_mutex = xSemaphoreCreateMutex();
    configASSERT(s_latest_mutex != NULL);

    memset(&s_latest, 0, sizeof(s_latest));
    s_has_latest = false;
}

void net_server_update_latest(const sensor_data_t *pkt)
{
    if (pkt == NULL) {
        return;
    }

    // 拷贝一份，调用者的 pkt 在函数返回后可以继续被复用。
    xSemaphoreTake(s_latest_mutex, portMAX_DELAY);
    s_latest = *pkt;
    s_has_latest = true;
    xSemaphoreGive(s_latest_mutex);
}

const char *net_server_ip_str(void)
{
    return s_ip_str;
}

// ======================= WiFi STA =======================

/**
 * WiFi/IP 事件回调。运行在 ESP-IDF 的事件任务里，不是中断，可以调用
 * FreeRTOS 的 EventGroup API。
 */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // 驱动启动完成，主动发起第一次连接。
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // 断线重连：最多 5 次，避免无限刷屏/耗电。
        if (s_retry_count < 5) {
            s_retry_count++;
            ESP_LOGW(TAG, "WiFi 断开，重连 %d/5", s_retry_count);
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "WiFi 重试耗尽");
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        // 存一份给 OLED 显示；同时打日志方便调试。
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&evt->ip_info.ip));
        ESP_LOGI(TAG, "WiFi 已连接，IP: %s", s_ip_str);
        s_retry_count = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

/**
 * 初始化 NVS/WiFi/事件，连接路由器，并等待结果。
 * 返回 ESP_OK 表示拿到 IP；其他值表示没连上（调用者只打日志，不重启）。
 */
static esp_err_t wifi_start_sta(void)
{
    // 没配 SSID 时直接跳过，方便只做传感器调试。
    if (strlen(CONFIG_AQM_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "未配置 WiFi SSID（menuconfig -> AQM WiFi），跳过联网");
        return ESP_ERR_INVALID_STATE;
    }

    // NVS 用来保存 WiFi 驱动的校准数据；空片首次启动需要 erase 一次。
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    s_wifi_events = xEventGroupCreate();
    configASSERT(s_wifi_events != NULL);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    if (sta_netif == NULL) {
        ESP_LOGE(TAG, "创建默认 STA netif 失败");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    // wifi_config_t 先清零，strncpy 后剩余字节仍是 0，等价于字符串结尾。
    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid,
            CONFIG_AQM_WIFI_SSID, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password,
            CONFIG_AQM_WIFI_PASSWORD, sizeof(wifi_cfg.sta.password) - 1);
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "正在连接 WiFi: %s ...", CONFIG_AQM_WIFI_SSID);

    // 阻塞等待“拿到 IP”或“重试耗尽”。采集任务已经创建，不受影响。
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,   // 不清除事件位，方便以后查询
        pdFALSE,   // 任意一个满足即可
        portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }

    ESP_LOGE(TAG, "WiFi 连接失败：检查 SSID/密码，以及路由器是否为 2.4GHz");
    return ESP_FAIL;
}

// ======================= mDNS =======================

/**
 * 启动 mDNS，让同一局域网可以用 http://aqm.local/ 访问。
 *
 * 失败只打日志、不中断：mDNS 依赖多播，部分企业/酒店网络会屏蔽；
 * 这种情况下仍然可以用 IP 访问。
 */
static void start_mdns(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init 失败: %s", esp_err_to_name(err));
        return;
    }

    err = mdns_hostname_set("aqm");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS 主机名设置失败: %s", esp_err_to_name(err));
        return;
    }

    mdns_instance_name_set("Air Quality Monitor");

    err = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS HTTP 服务注册失败: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "mDNS: http://aqm.local/");
}

// ======================= JSON 辅助 =======================

/**
 * 加一个数字字段；无效时写 null 而不是 0。
 * 这样前端能区分“真实测量值 0”和“没有数据”。
 */
static void add_number_or_null(cJSON *obj, const char *key, bool valid, double value)
{
    if (valid) {
        cJSON_AddNumberToObject(obj, key, value);
    } else {
        cJSON_AddNullToObject(obj, key);
    }
}

/**
 * 把浮点四舍五入到 2 位小数。
 *
 * 为什么需要：float 直接转 double 会输出 20.47913360595703 这种长尾，
 * 对 API 使用者不友好，也不是真实精度（传感器本身只有 ±0.1°C）。
 * 这里不用 math.h 的 round()，避免额外链接依赖；正负数分开处理。
 */
static double round2(double v)
{
    return (v >= 0.0) ? (double)((int)(v * 100.0 + 0.5)) / 100.0
                      : (double)((int)(v * 100.0 - 0.5)) / 100.0;
}

// ======================= /api/now =======================

/**
 * GET /api/now
 *
 * 返回“最新一包”的瞬时值 + 设备状态，JSON 对象。
 * 字段：
 *   state      "INIT"/"RUN"/"DEGRADED"/"ERROR"
 *   bad_mask   bit0=PMS, bit1=SHT, bit2=SCD
 *   uptime_s   开机秒数（不是 Unix 时间）
 *   pm_valid / th_valid / co2_valid   本次是否有值
 *   co2_fresh  true=本拍新读；false=5 秒周期内保留的旧值
 *   pm1_0 / pm2_5 / pm10 / co2_ppm / temp_c / rh_pct
 */
static esp_err_t api_now_get(httpd_req_t *req)
{
    // 先把 latest 拷出来，释放锁；后面拼 JSON 不占着锁。
    sensor_data_t snap;
    bool has;

    xSemaphoreTake(s_latest_mutex, portMAX_DELAY);
    snap = s_latest;
    has = s_has_latest;
    xSemaphoreGive(s_latest_mutex);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON_AddStringToObject(root, "state", app_state_name(app_state_get()));
    cJSON_AddNumberToObject(root, "bad_mask", app_state_bad_mask());
    cJSON_AddNumberToObject(root, "uptime_s",
                            has ? (double)(snap.timestamp_ms / 1000U) : 0);

    bool pms_ok = has && snap.pms_valid;
    bool sht_ok = has && snap.sht_valid;
    // SCD40 每 5 秒才更新一次；在等待周期内 scd_valid=false，
    // 但 co2 仍然是最近一次有效值。这里把“有值”和“本拍新值”分开表达。
    bool scd_has_value = has &&
                         (snap.scd_valid ||
                          (snap.scd_health == SENSOR_STATE_WAITING && snap.co2 > 0));

    cJSON_AddBoolToObject(root, "pm_valid", pms_ok);
    cJSON_AddBoolToObject(root, "th_valid", sht_ok);
    cJSON_AddBoolToObject(root, "co2_valid", scd_has_value);
    cJSON_AddBoolToObject(root, "co2_fresh", has && snap.scd_valid);

    add_number_or_null(root, "pm1_0", pms_ok, snap.pm1_0);
    add_number_or_null(root, "pm2_5", pms_ok, snap.pm2_5);
    add_number_or_null(root, "pm10", pms_ok, snap.pm10);
    add_number_or_null(root, "co2_ppm", scd_has_value, snap.co2);
    add_number_or_null(root, "temp_c", sht_ok, round2(snap.temperature));
    add_number_or_null(root, "rh_pct", sht_ok, round2(snap.humidity));

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json);
    return err;
}

// ======================= /api/history =======================

/**
 * GET /api/history?minutes=60
 *
 * 返回最近 N 分钟的 1 分钟聚合点，JSON 数组，按时间从旧到新。
 * 每个点：
 *   uptime_s, pm2_5, pm10, co2_ppm, temp_c, rh_pct, samples, quality
 * 无效值输出 null；quality 的 bit0=PM, bit1=CO2, bit2=温湿度。
 *
 * 限制：一次最多 60 个点。目的是让 HTTP 任务栈和 JSON 分配可控。
 * 完整 1440 点（24h）以后用 chunked 响应分块发送，不在这里一次性拼完。
 */
/**
 * 把一个 1 分钟点序列化成一个 JSON 对象。
 *
 * 为什么不用 cJSON：
 * - 1440 个点每个建一个 cJSON 对象会产生上千次小分配，堆碎片和耗时都不划算；
 * - 字段都是数字/null，没有需要转义的字符串，snprintf 足够。
 *
 * @return snprintf 的返回值（不含 '\0'）；调用者要检查是否 >= len 以防截断。
 */
static int format_point_json(const aqm_point_t *p, char *buf, size_t len, bool first)
{
    char pm25[16], pm10[16], co2[16], temp[16], rh[16];

    if (p->pm2_5 == INVALID_U16) snprintf(pm25, sizeof(pm25), "null");
    else                         snprintf(pm25, sizeof(pm25), "%u", p->pm2_5);

    if (p->pm10 == INVALID_U16)  snprintf(pm10, sizeof(pm10), "null");
    else                         snprintf(pm10, sizeof(pm10), "%u", p->pm10);

    if (p->co2_ppm == INVALID_U16) snprintf(co2, sizeof(co2), "null");
    else                           snprintf(co2, sizeof(co2), "%u", p->co2_ppm);

    if (p->temp_c_x100 == INVALID_I16) snprintf(temp, sizeof(temp), "null");
    else                               snprintf(temp, sizeof(temp), "%.2f", p->temp_c_x100 / 100.0);

    if (p->rh_x100 == INVALID_U16) snprintf(rh, sizeof(rh), "null");
    else                           snprintf(rh, sizeof(rh), "%.2f", p->rh_x100 / 100.0);

    return snprintf(buf, len,
        "%s{\"uptime_s\":%lu,\"pm2_5\":%s,\"pm10\":%s,\"co2_ppm\":%s,"
        "\"temp_c\":%s,\"rh_pct\":%s,\"samples\":%u,\"quality\":%u}",
        first ? "" : ",",
        (unsigned long)p->uptime_s,
        pm25, pm10, co2, temp, rh,
        (unsigned)p->sample_count,
        (unsigned)p->quality);
}

static esp_err_t api_history_get(httpd_req_t *req)
{
    // 默认 60 分钟；参数非法（非数字/0/超范围）也回落到 60。
    uint32_t minutes = 60;
    char query[64];
    char value[16];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "minutes", value, sizeof(value)) == ESP_OK) {
        long v = strtol(value, NULL, 10);
        if (v > 0 && v <= 1440) {
            minutes = (uint32_t)v;
        }
    }

    // 1440 个点 × 16B ≈ 23KB，不能放在 HTTP 任务 8KB 的栈上。
    // 每次请求 malloc/free，避免静态缓冲被并发请求踩踏。
    aqm_point_t *points = malloc((size_t)minutes * sizeof(aqm_point_t));
    if (points == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    size_t n = ring_buf_snapshot(points, minutes, minutes);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    // 分块发送：先 '[', 再每 ~2KB 一块对象, 最后 ']'。
    // 这样避免一次性拼 100KB+ 的 JSON 字符串，也不会把 23KB 放栈上。
    esp_err_t err = httpd_resp_send_chunk(req, "[", 1);
    if (err != ESP_OK) {
        free(points);
        return err;
    }

    char chunk[2048];
    size_t used = 0;
    bool first = true;

    for (size_t i = 0; i < n; i++) {
        char item[192];
        int item_len = format_point_json(&points[i], item, sizeof(item), first);
        if (item_len < 0 || (size_t)item_len >= sizeof(item)) {
            err = ESP_FAIL;
            break;
        }

        if (used + (size_t)item_len + 1 > sizeof(chunk)) {
            err = httpd_resp_send_chunk(req, chunk, used);
            if (err != ESP_OK) break;
            used = 0;
        }

        memcpy(chunk + used, item, (size_t)item_len);
        used += (size_t)item_len;
        first = false;
    }

    if (err == ESP_OK && used > 0) {
        err = httpd_resp_send_chunk(req, chunk, used);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, "]", 1);
    }
    if (err == ESP_OK) {
        // NULL/0 表示 chunked 响应结束。
        err = httpd_resp_send_chunk(req, NULL, 0);
    }

    free(points);
    return err;
}

// ======================= HTTP 服务器 =======================

/**
 * GET /
 *
 * 只负责把内嵌的 index.html 发出去；页面自己用 fetch 调
 * /api/now 和 /api/history。这样 HTML/JS 的改动不需要动 C 代码。
 */
static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // 开发期防止浏览器缓存旧页面；改完 HTML 刷新就能看到。
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start,
                           HTTPD_RESP_USE_STRLEN);
}

/**
 * GET /favicon.ico
 *
 * 浏览器打开页面时会自动请求这个地址；不处理的话日志里会刷 404。
 * 这里返回 204（无内容），不占带宽，也不需要准备图标文件。
 */
static esp_err_t favicon_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static void start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // 默认 4KB 栈对 cJSON + 60 个点偏小；这里给 8KB。
    config.stack_size = 8192;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 启动失败: %s", esp_err_to_name(err));
        return;
    }

    httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get,
        .user_ctx = NULL,
    };
    httpd_uri_t favicon_uri = {
        .uri = "/favicon.ico",
        .method = HTTP_GET,
        .handler = favicon_get,
        .user_ctx = NULL,
    };
    httpd_uri_t now_uri = {
        .uri = "/api/now",
        .method = HTTP_GET,
        .handler = api_now_get,
        .user_ctx = NULL,
    };
    httpd_uri_t history_uri = {
        .uri = "/api/history",
        .method = HTTP_GET,
        .handler = api_history_get,
        .user_ctx = NULL,
    };

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &favicon_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &now_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &history_uri));

    ESP_LOGI(TAG, "HTTP 已启动：http://<设备IP>/api/now");
    ESP_LOGI(TAG, "历史数据：http://<设备IP>/api/history?minutes=1440");
}

void net_server_start(void)
{
    // WiFi 没连上就不启动 HTTP；采集/显示/状态机继续工作。
    if (wifi_start_sta() != ESP_OK) {
        ESP_LOGW(TAG, "WiFi 未连接，HTTP 未启动（设备仍可本地采集/显示）");
        return;
    }

    start_http_server();
    start_mdns();   // HTTP 起来后再广播 _http._tcp:80
}
