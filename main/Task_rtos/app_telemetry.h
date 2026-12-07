/**
 * @file app_telemetry.h
 * @brief 遥测 JSON 的唯一拼装处：HTTP /api/now 与 MQTT telemetry 共用。
 *
 * 为什么单独抽一层：同一份字段如果在 HTTP 和 MQTT 各拼一次，
 * 改一个字段忘另一边，就会出现“网页有值、MQTT 是 null”这种事故。
 * 现在两边都调 app_telemetry_build()，字段增删只改 app_telemetry.c。
 */
#pragma once

#include <stdbool.h>

#include "cJSON.h"
#include "sensor_types.h"

/**
 * @brief 用一包最新数据构造遥测 JSON 对象。
 *
 * 字段（与 /api/now 完全一致）：
 *   state      "INIT"/"RUN"/"DEGRADED"/"ERROR"
 *   bad_mask   bit0=PMS, bit1=SHT, bit2=SCD
 *   uptime_s   开机秒数（不是 Unix 时间）
 *   pm_valid / th_valid / co2_valid   本次是否有值
 *   co2_fresh  true=本拍新读；false=5 秒周期内保留的旧值
 *   pm1_0 / pm2_5 / pm10 / co2_ppm / temp_c / rh_pct  无效时为 null
 *
 * @param snap 数据快照（调用者从互斥锁里拷出来的副本，不要传全局变量进来）
 * @param has  false 表示还没收到过任何一包，所有测量值输出 null
 * @return cJSON 对象，失败返回 NULL；调用者负责 cJSON_Delete()
 */
cJSON *app_telemetry_build(const sensor_data_t *snap, bool has);
