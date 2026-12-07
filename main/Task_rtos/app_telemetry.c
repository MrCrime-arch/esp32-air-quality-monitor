/**
 * @file app_telemetry.c
 * @brief 遥测 JSON 拼装实现。逻辑原样搬自 net_server.c 的 /api/now，
 *        改动的只有入口：现在 HTTP 和 MQTT 都调用这里的 app_telemetry_build()。
 */
#include "app_telemetry.h"

#include <stdint.h>

#include "app_state.h"

/**
 * 加一个数字字段；无效时写 null 而不是 0。
 * 这样前端/MQTT 订阅端能区分“真实测量值 0”和“没有数据”。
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

cJSON *app_telemetry_build(const sensor_data_t *snap, bool has)
{
    if (snap == NULL) {
        return NULL;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }

    cJSON_AddStringToObject(root, "state", app_state_name(app_state_get()));
    cJSON_AddNumberToObject(root, "bad_mask", app_state_bad_mask());
    cJSON_AddNumberToObject(root, "uptime_s",
                            has ? (double)(snap->timestamp_ms / 1000U) : 0);

    bool pms_ok = has && snap->pms_valid;
    bool sht_ok = has && snap->sht_valid;
    // SCD40 每 5 秒才更新一次；在等待周期内 scd_valid=false，
    // 但 co2 仍然是最近一次有效值。这里把“有值”和“本拍新值”分开表达。
    bool scd_has_value = has &&
                         (snap->scd_valid ||
                          (snap->scd_health == SENSOR_STATE_WAITING && snap->co2 > 0));

    cJSON_AddBoolToObject(root, "pm_valid", pms_ok);
    cJSON_AddBoolToObject(root, "th_valid", sht_ok);
    cJSON_AddBoolToObject(root, "co2_valid", scd_has_value);
    cJSON_AddBoolToObject(root, "co2_fresh", has && snap->scd_valid);

    add_number_or_null(root, "pm1_0", pms_ok, snap->pm1_0);
    add_number_or_null(root, "pm2_5", pms_ok, snap->pm2_5);
    add_number_or_null(root, "pm10", pms_ok, snap->pm10);
    add_number_or_null(root, "co2_ppm", scd_has_value, snap->co2);
    add_number_or_null(root, "temp_c", sht_ok, round2(snap->temperature));
    add_number_or_null(root, "rh_pct", sht_ok, round2(snap->humidity));

    return root;
}
