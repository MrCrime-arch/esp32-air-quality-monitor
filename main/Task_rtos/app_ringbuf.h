/**
 * @file app_ringbuf.h
 * @brief 1 分钟环境数据点的环形缓冲区（1440 点 = 24 小时）。
 *
 * 为什么这样设计：
 * - 只存“1 分钟聚合点”，不存 1Hz 原始包。1Hz × 24h = 86400 个点，
 *   既浪费 RAM，也没有必要；历史趋势看 1 分钟粒度足够。
 * - 固定容量、静态数组，运行期不 malloc，避免内存碎片和分配失败。
 * - 写者只有一个（data_agg_task，每分钟写一次），读者是 HTTP 任务。
 *   两者通过内部互斥锁保护，调用者拿到的 snapshot 是副本，
 *   后续拼 JSON 时不需要一直持锁。
 *
 * 使用顺序（在 app_main 里）：
 *   ring_buf_init();          // 建锁、清空
 *   ... 创建任务 ...
 *   ring_buf_push(&pt);       // data_agg_task 每分钟调用
 *   ring_buf_snapshot(...);   // HTTP /api/history 调用
 */
#pragma once

#include <stddef.h>
#include "sensor_types.h"

/**
 * @brief 初始化环形缓冲区。
 *
 * 做三件事：清空数组、把 head/tail/count 归零、创建互斥锁。
 * 必须在任何 push/snapshot 之前调用一次；重复调用会泄漏旧的锁。
 */
void ring_buf_init(void);

/**
 * @brief 写入一个 1 分钟点。
 *
 * 缓冲区没满时追加；满了以后覆盖最旧的点（tail 前进一格）。
 * 内部加锁，可以从任意任务调用，但本项目里只有 data_agg_task 调用。
 *
 * @param item 要写入的点；NULL 会被忽略。
 */
void ring_buf_push(const aqm_point_t *item);

/**
 * @brief 当前缓冲区里有多少个有效点（0..1440）。
 *
 * 主要用于日志/调试，内部加锁，返回的是一瞬间的计数。
 */
size_t ring_buf_count(void);

/**
 * @brief 拷贝最近的若干点，按时间从旧到新排列。
 *
 * 调用者负责提供 dst 数组。函数在锁内完成拷贝，返回后调用者
 * 可以慢慢拼 JSON/发网络，不会阻塞写者。
 *
 * @param dst        目标数组，容量至少 max_points
 * @param max_points 最多拷贝多少个点（不能超过 dst 的容量）
 * @param minutes    只要最近多少分钟；0 表示“能取多少取多少”
 * @return 实际拷贝的点数；0 表示没有数据或参数非法
 *
 * 注意：minutes 按“1 分钟 1 个点”估算。如果以后改成 30 秒一个点，
 * 这里要改成按 uptime_s 过滤，否则 minutes 的含义会错。
 */
size_t ring_buf_snapshot(aqm_point_t *dst, size_t max_points, uint32_t minutes);
