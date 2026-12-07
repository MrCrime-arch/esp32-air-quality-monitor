# 室内空气质量监测仪（ESP32-S3）

一台不依赖云的空气质量小设备：能测 PM1.0 / PM2.5 / PM10、CO₂、温度和湿度，数据在本地屏幕和网页上看，网页还有最近 24 小时的曲线。

这是我大三上学期一边学 ESP-IDF 一边做出来的个人项目。起因挺简单：市面上能买到的空气检测仪，要么贵，要么数据直接传到厂商云上、看不到原始值，想接自己的程序还得另外付费。我就想自己做一台，数据在自己手里，接口也能随便改。

**现在的状态**：连续跑过 2 小时，0 重启；网页、历史数据、传感器掉线自动降级都验证过。**24 小时长跑和精度校准还没做**，具体见下面「我测了什么」。

---

## 它现在能干什么

- 三路传感器同时采：PMS5003（PM）、SCD40（CO₂）、SHT40（温湿度），每秒采一次
- 每分钟聚合成一个点，存在内存里，最多存 1440 个点（正好 24 小时），写满后覆盖最旧的
- 0.96 寸 OLED 显示实时数据、设备状态和 IP
- 局域网网页：`/api/now` 拿当前值，`/api/history?minutes=1440` 拿历史，页面每 2 秒刷新一次，带 24 小时曲线
- 传感器掉线不会死机：自动降级、自动恢复，三种都坏了才进错误态
- MQTT 上报（遥测 + 在线状态），断线自动重连 —— 这部分只做了冒烟测试，还没长跑

## 硬件

| 器件 | 型号 | 接法 |
|---|---|---|
| 主控 | ESP32-S3 DevKit | — |
| 颗粒物 | PMS5003 | UART（9600） |
| CO₂ | SCD40 | I2C（0x62） |
| 温湿度 | SHT40 | I2C（0x44） |
| 屏幕 | SSD1306 0.96" | I2C（0x3C） |

一条 I2C 总线挂三个器件，统一 100kHz。面包板搭的，没画 PCB。

## 软件是怎么分的

一开始我把采集、刷屏、网页都塞在一个循环里，结果问题很明显：OLED 刷一屏要几十毫秒，网页一次请求要吐 1440 个点，这两件事一发生，采样节奏就被推后了。

后来拆成了三个任务：

```
PMS5003 ─┐
SCD40   ─┼─→ 采集任务(优先级5) ─→ 队列(16深) ─→ 聚合任务(4) ─→ 环形缓冲 1440 点 ─→ HTTP / MQTT
SHT40   ─┘                                          │
                                               显示任务(3) ─→ OLED
```

几个当时想清楚的点，给同样在学的朋友参考：

- **采集优先级最高**，屏幕最低。网络和屏幕慢一点没关系，采样不能等。
- **采集→聚合用 16 深的队列**，满了宁可丢最旧的一包，也不让采集停在 `xQueueSend` 上等。
- **聚合→显示只用 1 深的队列，配 `xQueueOverwrite`**：屏幕只关心"最新一帧"，排队反而会越显示越旧。
- **共用一条 I2C 总线要加锁**，不然刷屏的事务会和传感器的读事务插在一起。
- **环形缓冲和"最新一包"都用互斥锁拷一份快照出来**，网页那边拿着副本慢慢拼 JSON，不占着锁。

设备状态做成了四个：`INIT → RUN → DEGRADED → ERROR`。连续 3 次读失败才降级，恢复后要稳定 30 秒才回 RUN，三个都坏 2 秒就进 ERROR。这比"读失败一次就报警"稳得多——传感器偶尔 NACK 一下很正常。

## 踩过的坑

这部分可能是整个项目里最值得看的，都是真卡了我一阵子的。

**1. SHT40 时不时读失败，查了两天才发现是 FreeRTOS 的 tick 粒度**

现象是大概每几十次读就有一次 `ESP_ERR_INVALID_RESPONSE`。先怀疑 CRC，又怀疑焊接，都不是。真正原因是：系统 tick 配的是 100Hz，1 个 tick = 10ms，而 `vTaskDelay(pdMS_TO_TICKS(10))` 只等于 1 个 tick，实际可能只睡了 1-2ms——比 SHT40 高精度模式最长 8.3ms 的测量时间还短。改成等 20ms（2 个 tick）之后就再没出现。这也让我记住了：`vTaskDelay(N)` 的实际延时是 `[(N-1)×tick, N×tick]`，不是精确值。

**2. SCD40 拔下来再插回去，能通信但不出数**

它断电会丢掉"每 5 秒测一次"的配置，但 I2C 还是能 ACK，看起来像活着。所以不能只看通信是否成功，得重发启动命令 `0x21B1`，并且用"超过 15 秒没有新的 CO₂"来判断它是不是真的停了。改完之后拔插能自己恢复，大概 1 分钟回到正常状态。

**3. 1440 个点的历史，23KB，直接放进任务栈会炸**

HTTP 任务栈只有 8KB。改成 `malloc` 一份快照，再用 `httpd_resp_send_chunk()` 一块一块发出去（每块约 2KB），栈就一直是干净的。顺带也没用 cJSON 逐点建对象——1440 次小内存分配不划算，直接 `snprintf` 拼字符串。

**4. `aqm.local` 打不开，其实是电脑的锅**

mDNS 在设备侧是好的（`ping aqm.local` 能通），但浏览器打不开。最后发现是电脑上开着 VPN，`.local` 的请求被代理劫走了。关掉 VPN 或把它加进绕过列表就行，固件一个字没改。

## 我测了什么

跑过的（2026-12-06，固件 `b7e9d2c`）：

| 项 | 结果 |
|---|---|
| 连续运行 | 2 小时 0 分 2.6 秒，采样 6911 包，121 个分钟点，0 重启 |
| 内存 | free heap 220.9KB → 221.3KB，最低 179.5KB，没有往下掉的趋势 |
| SHT40 拔线 | 2.1 秒进降级，插回后 30.5 秒恢复 |
| PMS5003 拔线 | 3.3 秒进降级，插回后 30.5 秒恢复 |
| SCD40 拔线 | 2.1 秒检出，重发启动命令后约 1 分钟回到正常 |
| 三个全拔 | 3.2 秒进错误态 |

还没做的，写清楚免得误会：

- **24 小时长跑没跑过**。1440 个点是缓冲区的设计容量，不是实测。
- **没做精度校准**，用的是传感器出厂值，也没和参考仪对比过，数据只能用来看趋势。
- **功耗没测**，没上电池。
- **MQTT 只做过 66 秒冒烟**：建连约 400ms、30 秒一条、单包 195–198B，长跑和断线重连的完整测试还没做。

## 怎么跑起来

我用的环境：ESP-IDF **v6.1.1**，芯片 ESP32-S3。

```bash
idf.py set-target esp32s3
idf.py menuconfig      # 进 "AQM WiFi 配置"，填 SSID 和密码
idf.py build
idf.py -p COM3 flash monitor
```

几点说明：

- `sdkconfig` 不进仓库（里面有你的 WiFi 密码），所以第一次一定要跑一遍 `menuconfig` 填网络。
- 依赖（cJSON、mdns、mqtt）走组件管理器，第一次 build 会自动下载。
- 默认分区表只给 app 1MB，加完这些组件会装不下，`sdkconfig.defaults` 里已经改成 1.5MB 的 `SINGLE_APP_LARGE` 了。
- 烧完开机，OLED 前 15 秒会显示 IP，浏览器打开 `http://<那个IP>/` 就是网页。

<details>
<summary>Windows 下用 Git Bash / 命令行构建（可选）</summary>

ESP-IDF 的 `export.sh` 在 Git Bash 里会拒绝运行，所以仓库里放了 `tools/build.ps1`，直接调它就行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Port COM3 build
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Port COM3 flash monitor
```

日志会写到 `build\build.log`。用 VS Code 的 ESP-IDF 插件的话不需要这个脚本。

</details>

## 目录

```
main/
  main.c                 启动、三个任务、OLED
  Task_rtos/
    sensor_types.h       数据结构（传感器包、环形缓冲点）
    app_ringbuf.c/h      1440 点环形缓冲
    app_state.c/h        四态状态机
    net_server.c/h       WiFi、HTTP 接口、mDNS
    app_telemetry.c/h    遥测 JSON（HTTP 和 MQTT 共用）
    app_mqtt.c/h         MQTT 发布、LWT、重连
  hard_driven/           PMS5003 / SCD40 / SHT40 驱动
  web/index.html         内嵌网页（单文件，无框架）
  Kconfig.projbuild      WiFi 和 MQTT 配置项
components/
  ssd1306/               OLED 驱动（现成组件，不是我写的）
  BSP/ Middlewares/      开发板相关
tools/
  build.ps1              Windows 构建脚本
  mosquitto/             本地 MQTT broker 配置
```

## 已知限制 & 以后想做

- 24 小时长跑、断网重连的完整测试（现在只有 2 小时和冒烟）
- OTA 升级（分区表已经能扩，但还没做回滚）
- 配置存 NVS（现在 WiFi 是编译进去的，换网络要重烧）
- CO₂ 超阈值报警、离线补传
- 画一块载板，把面包板换掉

## 参考资料

- [AirGradient](https://github.com/airgradienthq/arduino)——项目结构和传感器选型参考了它
- [ESP-IDF 文档](https://docs.espressif.com/projects/esp-idf/)——HTTP server、FreeRTOS、esp-mqtt 都是照文档写的

代码还在整理中，有写得不清楚或者不对的地方欢迎提 issue。还没选开源协议，想拿去用的话先跟我说一声。
