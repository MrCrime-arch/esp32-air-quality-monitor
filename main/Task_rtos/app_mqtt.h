/**
 * @file app_mqtt.h
 * @brief MQTT 上行：遥测发布 + 在线状态（LWT）+ 状态变化推送。
 *
 * 主题（device_id = MAC 后 3 字节，如 f7800c）：
 *   aqm/<id>/telemetry   QoS0, retain=false, 每 CONFIG_AQM_MQTT_PERIOD_S 秒一条
 *   aqm/<id>/status      QoS1, retain=true,  online / offline(LWT)
 *   aqm/<id>/state       QoS1, retain=true,  RUN / DEGRADED / ERROR ...（变化时发）
 */
#pragma once

/**
 * @brief 启动 MQTT 客户端和发布任务。
 *
 * 必须在 net_server_start() 之后调用：依赖 WiFi 已经连上。
 * 内部 non-blocking，broker 不可达时只打印日志并自动重连，
 * 不影响采集、聚合、OLED 和 HTTP 网页。
 */
void app_mqtt_start(void);
