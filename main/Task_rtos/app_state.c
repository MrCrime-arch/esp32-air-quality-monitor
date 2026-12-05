#include "app_state.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

#define INIT_GRACE_MS    10000   // 上电 10s 内不判故障（等 SCD40 首次测量）
#define RECOVER_MS       30000   // 全部健康持续 30s 才回 RUN
#define ALL_BAD_MS       2000    // 全部故障持续 2s 才进 ERROR
#define FAULT_THRESHOLD  3       // 连续 3 次失败才置故障

static const char *TAG = "STATE";
static uint8_t s_last_bad = 0;

static dev_state_t s_state = DEV_INIT;
static uint8_t     s_fail[3] = {0};      // 0=PMS, 1=SHT, 2=SCD
static bool        s_fault[3] = {false};
static TickType_t  s_boot_tick;
static TickType_t  s_all_ok_since;
static bool        s_all_ok_timing;
static TickType_t  s_all_bad_since;
static bool        s_all_bad_timing;

static bool scd_is_healthy(const sensor_data_t *pkt)
{
    return (pkt->scd_valid && pkt->scd_health == SENSOR_STATE_OK) ||
           (pkt->scd_health == SENSOR_STATE_WAITING);
}

static void update_one(int i, bool healthy)
{
    if (healthy) {
        if (s_fail[i] > 0) s_fail[i]--;
        if (s_fail[i] == 0) s_fault[i] = false;
    } else {
        if (s_fail[i] < FAULT_THRESHOLD) s_fail[i]++;
        if (s_fail[i] >= FAULT_THRESHOLD) s_fault[i] = true;
    }
}

void app_state_init(void)
{
    s_last_bad = 0;
    s_state = DEV_INIT;
    memset(s_fail, 0, sizeof(s_fail));
    memset(s_fault, 0, sizeof(s_fault));
    s_boot_tick = xTaskGetTickCount();
    s_all_ok_timing = false;
    s_all_bad_timing = false;
}

void app_state_update(const sensor_data_t *pkt)
{
    if (pkt == NULL) return;

    bool healthy[3] = {
        pkt->pms_valid,
        pkt->sht_valid,
        scd_is_healthy(pkt)
    };

    for (int i = 0; i < 3; i++) {
        update_one(i, healthy[i]);
    }

    uint8_t bad = 0;
    for (int i = 0; i < 3; i++) {
        if (s_fault[i]) bad |= (uint8_t)(1u << i);
    }

    if (bad != s_last_bad) {
        if (s_state != DEV_INIT) {
            char names[24];
            app_state_bad_names(bad, names, sizeof(names));
            ESP_LOGW(TAG, "bad mask -> 0x%02x (%s)", bad, names);
        }
        s_last_bad = bad;
    }

    TickType_t now = xTaskGetTickCount();
    dev_state_t old = s_state;
    const char *reason = "";

    switch (s_state) {
    case DEV_INIT:
        if ((now - s_boot_tick) < pdMS_TO_TICKS(INIT_GRACE_MS)) {
            return;   // 上电宽限期，先不判
        }
        if (bad == 0) {
            s_state = DEV_RUN;
            reason = "all sensors ok";
        } else if (bad == 0x07) {
            s_state = DEV_ERROR;
            reason = "all sensors bad";
        } else {
            s_state = DEV_DEGRADED;
            reason = "partial sensors bad";
        }
        break;

    case DEV_RUN:
        if (bad != 0) {
            s_state = DEV_DEGRADED;
            reason = "sensor fault";
        }
        break;

    case DEV_DEGRADED:
        if (bad == 0) {
            if (!s_all_ok_timing) {
                s_all_ok_since = now;
                s_all_ok_timing = true;
            } else if ((now - s_all_ok_since) >= pdMS_TO_TICKS(RECOVER_MS)) {
                s_state = DEV_RUN;
                reason = "all sensors ok for 30s";
            }
        } else {
            s_all_ok_timing = false;
        }

        if (bad == 0x07) {
            if (!s_all_bad_timing) {
                s_all_bad_since = now;
                s_all_bad_timing = true;
            } else if ((now - s_all_bad_since) >= pdMS_TO_TICKS(ALL_BAD_MS)) {
                s_state = DEV_ERROR;
                reason = "all sensors bad for 2s";
            }
        } else {
            s_all_bad_timing = false;
        }
        break;

    case DEV_ERROR:
        if (bad != 0x07) {
            s_state = DEV_DEGRADED;
            reason = "sensor recovered";
        }
        break;

    default:
        break;
    }

    if (s_state != old) {
        s_all_ok_timing = false;
        s_all_bad_timing = false;

        char names[24];
        app_state_bad_names(bad, names, sizeof(names));
        ESP_LOGW(TAG, "%s -> %s (%s; bad=%s)",
                 app_state_name(old), app_state_name(s_state), reason, names);
    }
}

dev_state_t app_state_get(void)
{
    return s_state;
}

uint8_t app_state_bad_mask(void)
{
    uint8_t mask = 0;
    for (int i = 0; i < 3; i++) {
        if (s_fault[i]) mask |= (uint8_t)(1u << i);
    }
    return mask;
}

const char *app_state_name(dev_state_t s)
{
    switch (s) {
    case DEV_INIT:     return "INIT";
    case DEV_RUN:      return "RUN";
    case DEV_DEGRADED: return "DEGRADED";
    case DEV_ERROR:    return "ERROR";
    default:           return "?";
    }
}

void app_state_bad_names(uint8_t mask, char *buf, size_t len)
{
    if (buf == NULL || len == 0) return;

    const char *names[3] = {"PMS", "SHT", "SCD"};
    size_t pos = 0;
    buf[0] = '\0';

    for (int i = 0; i < 3; i++) {
        if ((mask & (1u << i)) == 0) continue;
        int n = snprintf(buf + pos, len - pos, "%s%s",
                         (pos == 0) ? "" : ",", names[i]);
        if (n < 0 || (size_t)n >= len - pos) break;
        pos += (size_t)n;
    }

    if (pos == 0) {
        snprintf(buf, len, "none");
    }
}