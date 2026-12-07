/**
 * @file net_server.h
 * @brief WiFi STA + HTTP API（/api/now、/api/history）。
 *
 * 数据来源：
 * - /api/now：net_server_update_latest() 保存的“最新一包” sensor_data_t。
 * - /api/history：app_ringbuf 里的 1 分钟点（通过 ring_buf_snapshot 拿副本）。
 *
 * 线程模型：
 * - net_server_update_latest() 由 data_agg_task 调用；
 * - /api/now、/api/history 的回调运行在 esp_http_server 自己的任务里；
 * - 两边通过 net_server.c 内部的互斥锁保护 s_latest。
 *
 * 调用顺序（app_main）：
 *   net_server_init();            // 建 latest 锁，越早越好
 *   ... 创建采集/聚合/UI 任务 ...
 *   net_server_start();           // 连 WiFi，成功后启动 HTTP；会阻塞等待连接结果
 *
 * 如果 WiFi 没配置或连不上，net_server_start() 只打印日志并返回，
 * 采集和显示继续运行，不会把整机拖死。
 */
#pragma once

#include "sensor_types.h"

/** 创建内部互斥锁、清空 latest 缓存。必须在任何 update/start 之前调用一次。 */
void net_server_init(void);

/**
 * @brief 更新“最新一包”数据，供 /api/now 使用。
 *
 * 由 data_agg_task 在收到采集包后调用。内部拷贝一份，调用者不需要
 * 保证 pkt 的生命周期；函数会加锁，HTTP 任务不会读到半更新的结构体。
 */
void net_server_update_latest(const sensor_data_t *pkt);

/**
 * @brief 取一份“最新一包”的副本。
 *
 * 给 MQTT 任务用（HTTP 的 /api/now 也走这里）：内部加锁拷贝，
 * 调用者拿到的是完整快照，不会被 update_latest 写一半。
 *
 * @param out 输出缓冲，不能为 NULL
 * @return true=至少收到过一包；false=还没有数据（此时 *out 是全 0）
 */
bool net_server_get_latest(sensor_data_t *out);

/**
 * @brief 返回当前 IPv4 字符串（如 "192.168.83.236"）；未连接时 "0.0.0.0"。
 *
 * 供 OLED 开机前 15 秒显示，方便没有串口/显示器时找到设备地址。
 * 返回值指向内部静态缓冲，调用者不要 free/修改。
 */
const char *net_server_ip_str(void);

/**
 * @brief 连接 WiFi 并启动 HTTP 服务器。
 *
 * 这是阻塞调用：会等待 WiFi 连接成功或重试耗尽（约几秒到几十秒）。
 * 因为采集任务已经在 app_main 里创建好了，阻塞 app_main 不影响采集。
 */
void net_server_start(void);
