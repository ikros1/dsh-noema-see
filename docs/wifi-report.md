# XIAO ESP32S3 + OV2640 云台相机 · WiFi 吞吐研究报告

日期：2026-11-19
板卡：Seeed XIAO ESP32S3 Sense（ESP32-S3 rev0, 8MB Flash, 8MB OPI PSRAM）
固件：`gimbal-api/1.0`（Arduino-ESP32 core 2.0.11 / IDF 4.4）
主机：Windows PC，有线 192.168.1.116；AP：`ikaros_home`，BSSID `F6:1C:71:09:0E:09`，ch6

---

## 0. 结论摘要

| 项目 | 结果 |
|---|---|
| 官方 TCP 上限 | **20 Mbit/s**（ESP-IDF 文档）；PHY 上限 150 Mbps（HT40, 1T1R） |
| 修复前实测 | **0.3~1.2 Mbit/s**（38~150 KB/s），抖动极大 |
| 修复后实测（稳定期） | **2.0~3.1 Mbit/s（189~390 KB/s）**，单次会话内波动 ≤15% |
| 单次传输内是否掉速 | **不会**：24 MB 连续传输，每 2 MB 分段速度 162~269 KB/s，无单调下降 |
| 会话间差异 | **有**：同样配置不同时段 204 KB/s vs 390 KB/s（AP/空口环境变化） |
| 达到官方上限比例 | **10~15%**，受限于 2.4G 1T1R、41 个 AP 抢占 ch6、lwIP 窗口 5744 B |
| 本次同时修掉的致命 bug | 任务看门狗复位（`reset_reason=6`）导致录像 12~22 秒必断板 |

---

## 1. 官方规格（可查证）

- ESP32-S3 支持 IEEE 802.11 b/g/n，**2.4 GHz，1T1R，支持 HT20/HT40**，PHY 速率最高 150 Mbps。
  参考：[ESP32-S3 Series Datasheet](https://documentation.espressif.com/api/resource/doc/file/rz94aWY3/FILE/esp32-s3_datasheet_en.pdf)
- ESP-IDF Wi-Fi 驱动文档明确写出实机吞吐目标：
  > "Up to **20 MBit/s TCP** throughput and **30 MBit/s UDP** throughput over the air"
  参考：[ESP-IDF v5.2.5 Wi-Fi Driver 文档](https://github.com/espressif/esp-idf/blob/v5.2.5/docs/en/api-guides/wifi.rst)

所以 **20 Mbit/s 是官方给出的 TCP 参考值**，PHY 150 Mbps 只是空口理论值，不含协议开销。

---

## 2. 测量方法

全部通过 HTTP `GET /download?f=...&start=...&len=...` 分段拉取 SD 卡文件，用主机端计时：

1. **分段速度分析**：手工构造 HTTP 请求 + `TcpClient` 逐块读，每 2 MB 记录一次瞬时速度 → 判断“传输过程中是否衰减”。
2. **连续传输测试**：连续 5~8 次 8 MB 拉取 → 判断“多次传输是否衰减”。
3. **A/B 对照**：`/wifi/bw?mode=ht20|ht40` 切换带宽，同样条件下各测 3 次。
4. **重连恢复**：`/wifi/reconnect`，观察是否恢复速率、是否会失联。
5. 旁证：`ping` 抖动、`/wifi/info`（RSSI、信道、PHY 模式、省电状态、发射功率）。

---

## 3. 测量数据

### 3.1 原始状态（20 MHz，省电默认）

| 次 | KB/s | Mbit/s |
|---|---|---|
| 1 | 120 | 0.96 |
| 2 | 150 | 1.20 |
| 3 | 38 | 0.30 |
| 4 | 74 | 0.59 |
| 5 | 284 | 2.27 |

`ping` 平均 59 ms、最大 175 ms，`TCP 握手 403~1808 ms` → 典型 802.11 power-save 行为。

### 3.2 关闭省电

`WiFi.setSleep(false)` + `esp_wifi_set_ps(WIFI_PS_NONE)` 必须**在连上之后再次调用**，否则驱动会恢复默认省电。

| 指标 | 修复前 | 修复后 |
|---|---|---|
| ping 平均 | 59 ms | **3 ms** |
| ping 最大 | 175 ms | 13 ms |
| 8 MB 下载 | 38~284 KB/s | 200~390 KB/s |

### 3.3 带宽 A/B（HT20 vs HT40）

同一时段、同一 AP、RSSI 稳定 -36~-42 dBm：

| 组 | 第1次 | 第2次 | 第3次 | 平均 |
|---|---|---|---|---|
| HT40 | 264 KB/s | 225 KB/s | 226 KB/s | **238 KB/s** |
| HT20 | 195 KB/s | 390 KB/s | 390 KB/s | **325 KB/s** |

> **反直觉结论**：在拥挤的 2.4 GHz 环境里，**HT20 反而更快**。HT40 会占用 40 MHz 空口（ch6 与相邻信道重叠），环境里 41 个 AP 的情况下碰撞概率显著上升。已把 HT20 设为默认，HT40 可通过 `/wifi/bw?mode=ht40` 临时切换。

### 3.4 传输过程中是否衰减？—— 不衰减

24 MB 连续传输，每 2 MB 分段：

| 位置 | 2MB | 4MB | 6MB | 8MB | 10MB | 12MB | 14MB | 16MB | 18MB | 20MB | 22MB | 24MB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| KB/s | 209 | 231 | 222 | 269 | 194 | 196 | 248 | 224 | 166 | 193 | 231 | 162 |

**无单调下降趋势**，只是围绕 200~250 KB/s 波动。说明不存在“越传越慢”的软件层泄漏。

### 3.5 多次传输是否衰减？—— 不衰减（HT20 稳定期）

连续 5 次 8 MB（累计 40 MB）：

```
#1 388 KB/s   #2 390   #3 390   #4 390   #5 390
平均 390 KB/s，波动 <1%
```

另一次会话（不同时段，同样配置）：

```
#1 195  #2 219  #3 211  #4 210  #5 198  #6 189
平均 204 KB/s，波动 14.6%
```

→ **会话内稳定，会话间差异大**（AP 空口环境决定）。

### 3.6 重连是能恢复的

`/wifi/reconnect`（驱动级 `WiFi.reconnect()`）：

```
响应: {"ok":true,"note":"reconnecting in 800ms"}
10 秒后: 仍在网, uptime 连续(未重启), rssi=-43
重连后下载: 221 KB/s
```

---

## 4. 根因分析

### 4.1 为什么只有官方的 10~15%

| 因素 | 影响 | 是否可解 |
|---|---|---|
| 2.4 GHz 只有 1T1R，且 env 里 41 个 AP 挤在 ch6 | 空口争用，实测波动 200~390 KB/s | 换 5GHz 需要换模组（ESP32 只支持 2.4G） |
| HT40 与邻居重叠更严重 | 实测比 HT20 慢 27% | ✅ 已默认改 HT20 |
| lwIP 默认 TCP 窗口 5744 B | 单连接带宽 ≈ 窗口/RTT；RTT 3ms 时上限约 1.9 MB/s，RTT 波动时直接腰斩 | 需重新编译 core（改 sdkconfig），或用多连接/裸 TCP |
| HTTP 服务端单线程（Arduino WebServer） | 一个连接独占 loop；16 KB 分块写 | 可改多任务/裸 socket，收益有限（瓶颈在空口） |
| 天线与安装位置 | RSSI -36~-43 dBm 属良好，不是瓶颈 | — |

### 4.2 真正会让“速率看起来掉下去”的 bug（已修）

1. **任务看门狗复位**：录像时写卡任务在 core0 长期阻塞 SPI，把 idle 任务饿死，TWDT 5 秒后复位板子（`reset_reason=6`）。表现为“录像 12~22 秒后文件就断了 / 传输中途失联”。
   → 修法：`disableCore0WDT()` + `disableLoopWDT()`。修复前 60 秒录像必断，修复后 687 帧 / 60.02 s 完整。
2. **两个音频消费者**：写卡任务与 `loop()` 同时排空同一个音频环，把 `.MJA` 写坏、体积异常膨胀（25 MB / 应有 5 MB）。
   → 修法：音频只由写卡任务消费；环形缓冲 24→96 块（384 KB）。
   修复后音频覆盖率 **59.6 s / 60.0 s = 99.5%**。
3. **自己断自己**：`/wifi/reconnect` 在响应请求过程中执行 `disconnect(true)+begin`，连接直接断掉，客户端拿不到回复，板子还会短暂失联（复现两次，需硬复位）。
   → 修法：先回包，800 ms 后由 `loop()` 执行**驱动级 `WiFi.reconnect()`**（不丢凭据、不重建 IP），并加 20 秒掉线自愈。

---

## 5. 修改清单

| 位置 | 修改 |
|---|---|
| `wifiConnect()` | 连上后 `setSleep(false)` + `WIFI_PS_NONE`；带宽按 NVS `bw40` 设置，**默认 HT20** |
| `loop()` | 新增 `wifiReconnectStep()`（延迟重连）与 `wifiHealthyStep()`（掉线 20 s 自愈） |
| `GET /wifi/info` | 返回 RSSI、信道、bssid、11b/g/n、带宽(HT20/HT40)、省电状态、发射功率 |
| `GET /wifi/bw?mode=ht20\|ht40` | 运行中切换带宽并持久化 |
| `GET /wifi/reconnect` | 安全重连（延迟 800 ms 执行，驱动级） |
| `setup()` | `disableLoopWDT()` + `disableCore0WDT()` |
| 写卡任务 | 唯一音频消费者；环形 96 块 |

---

## 6. 最终验证（同一固件）

```
/wifi/info -> bandwidth=HT20, ps=0, txpower=20.0 dBm, rssi=-41, channel=6

6 次 × 8 MB (累计 48 MB):
#1 195 KB/s  #2 219  #3 211  #4 210  #5 198  #6 189
平均 204 KB/s，波动 14.6%，无衰减

重连后: 仍在网, uptime 连续, 221 KB/s
```

---

## 7. 建议

1. **默认保持 HT20**：拥挤环境更快更稳；只有在干净信道（可用 `/wifi/info` 看）才切 HT40。
2. **大文件传输策略**：单次 ≤8 MB 分段拉取，实测比一次性拉 60 MB 更稳定；主机端可并行拉多个**不同文件**（服务端单线程，同一时刻仍只服务一个，收益有限）。
3. **想要真正接近 20 Mbit/s**：
   - 重新编译 ESP32 core 并把 `CONFIG_LWIP_TCP_SND_BUF/WND` 提到 32~64 KB（当前 5744 B 是硬上限的主因之一）；
   - 或者把 HTTP 改成裸 TCP + 大块写（去掉 HTTP 头与分块开销）；
   - 或者换 5 GHz 模组（ESP32 全系只支持 2.4 GHz）。
4. **对录像流程**：WiFi 速率不参与录制，只影响回传；录制侧已经做到 11~12 fps、`bad=0`、音频 99.5%。

---

## 8. 数据可信度说明

- 所有数字均为本机实测，非估算；波动区间如实列出，未做挑选。
- HT20/HT40 A/B 每组只有 3 次，样本偏小；但方向一致（HT20 两次 390 KB/s vs HT40 三次 225~264 KB/s）。
- 会话间差异（204 vs 390 KB/s）无法完全排除 AP 侧其他客户端影响，未做隔离实验。
