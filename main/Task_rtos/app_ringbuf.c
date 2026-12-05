/**
 * @file app_ringbuf.c
 * @brief 环形缓冲区的实现：固定 1440 个 1 分钟点，满了覆盖最旧。
 *
 * 内存：sizeof(aqm_point_t) 约 16 字节 × 1440 ≈ 23 KB，放在 .bss 静态区。
 * 线程：push 和 snapshot 都可能被不同任务调用，因此所有对
 *       s_buf/s_head/s_tail/s_count 的访问都在 s_mutex 保护下。
 */
#include "app_ringbuf.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "RINGBUF";

// 静态存储：不 malloc，容量固定，地址在编译期确定。
static aqm_point_t s_buf[RING_BUF_LEN];

static size_t s_head;   // 下一个要写入的位置
static size_t s_tail;   // 当前最旧数据的位置（只在满时使用）
static size_t s_count;  // 当前有效点的数量（0..RING_BUF_LEN）

// 保护上面四个变量的互斥锁；在 ring_buf_init() 里创建。
static SemaphoreHandle_t s_mutex = NULL;

void ring_buf_init(void)
{
    // 1. 清空数据，避免上电后 snapshot 读到随机值。
    memset(s_buf, 0, sizeof(s_buf));

    // 2. 三个下标归零。此时缓冲区为空。
    s_head = 0;
    s_tail = 0;
    s_count = 0;

    // 3. 创建互斥锁。失败说明堆内存不足，直接断言停在现场，
    //    比后面 xSemaphoreTake(NULL) 崩溃更容易定位。
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != NULL);

    ESP_LOGI(TAG, "init: %d points × %d bytes = %d bytes",
             RING_BUF_LEN, (int)sizeof(aqm_point_t), (int)sizeof(s_buf));
}

void ring_buf_push(const aqm_point_t *item)
{
    if (item == NULL) {
        return;  // 防御性检查：调用者传空指针时不写坏缓冲区
    }

    // 写者和读者可能并发，整个“写数据 + 移动下标”必须原子完成。
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    s_buf[s_head] = *item;
    s_head = (s_head + 1) % RING_BUF_LEN;

    if (s_count < RING_BUF_LEN) {
        // 还没满：有效点数 +1，tail 不动。
        s_count++;
    } else {
        // 已满：head 覆盖了最旧的位置，所以 tail 也要前进一格。
        // 这样“最旧点”始终是 s_tail，snapshot 从它开始读。
        s_tail = (s_tail + 1) % RING_BUF_LEN;
    }

    xSemaphoreGive(s_mutex);
}

size_t ring_buf_count(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t n = s_count;
    xSemaphoreGive(s_mutex);
    return n;
}

size_t ring_buf_snapshot(aqm_point_t *dst, size_t max_points, uint32_t minutes)
{
    if (dst == NULL || max_points == 0) {
        return 0;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    // 1. 先决定本次要拷贝多少个点：受三个上限约束
    //    - 实际有效点数 s_count
    //    - 调用者要的最近 minutes 个点（1 点/分钟）
    //    - 调用者数组容量 max_points
    size_t n = s_count;
    if (minutes > 0 && n > (size_t)minutes) {
        n = (size_t)minutes;
    }
    if (n > max_points) {
        n = max_points;
    }

    // 2. 找到“最旧有效点”的下标。
    //    没满时 s_count == s_head，结果自然是 0；
    //    满了时 s_count == RING_BUF_LEN，结果就是 s_head（下一次写会覆盖它）。
    size_t oldest = (s_head + RING_BUF_LEN - s_count) % RING_BUF_LEN;

    // 3. 我们要最新的 n 个点，所以要跳过前面 (s_count - n) 个更旧的点。
    size_t start = (oldest + (s_count - n)) % RING_BUF_LEN;

    // 4. 从 start 开始顺序拷贝，遇到数组末尾用 % 绕回开头。
    //    这样 dst[0] 最旧、dst[n-1] 最新，方便 JSON 按时间顺序输出。
    for (size_t i = 0; i < n; i++) {
        dst[i] = s_buf[(start + i) % RING_BUF_LEN];
    }

    xSemaphoreGive(s_mutex);
    return n;
}
