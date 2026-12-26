# XIAO ESP32S3 Sense 云台相机（gimbal-api/2.0）

> 固件：`dsh-noema-see/firmware/gimbal_api/gimbal_api.ino`（875 KB / 26% flash）
> 目标：**不依赖串口**，所有动作走局域网 HTTP；串口只用于烧录和看启动日志。

## 1. 轴

只有两个名字，物理通道与对外参数用同一套关键字：

| 轴 | PCA9685 通道 | 默认范围 | 增大方向 |
|---|---|---|---|
| `pitch` | ch0 | 10..170 | 越**抬头** |
| `yaw` | ch1 | 25..155 | 越向**左** |

没有 `pan`/`tilt` 别名。数值是**下发给舵机的指令角**（无编码器），死区约 2–3°。

## 2. SD 卡：两个目录，文件名写死

```
/TMP/    固定文件名，开机清空，覆盖写（总量恒定）
           frame.jpg         所有取帧（看一眼/拍照都用它）
           scan1.jpg … scan9.jpg   九宫格扫描
           video.mjv/.mja    录像（视频 + 音轨）
           audio.wav         录音
/PERM/   永久，开机不动，文件名由调用方指定
```

- **每次写数据前先删除同名文件**，所以下载到的必然是最后一次写的结果，不存在旧文件/旧帧问题。
- 开机只清 `/TMP`；`/PERM` 永远不动。
- 每次开机回平视（`pitch` 先、`yaw` 后），**不扫描**。

## 3. 端点

| 端点 | 说明 |
|---|---|
| `GET /status` | 状态（见 §4） |
| `GET /capture?q=high\|normal\|fast[&save=1&name=]` | 拍一帧写 SD；返回文件路径 |
| `GET /record?seconds=&q=[&save=1&name=]` | 录像（MJV + MJA 音轨） |
| `GET /audio?seconds=[&save=1&name=]` | 录音（WAV） |
| `GET /scan[&save=1&name=]` | 3×3 九宫格扫描（9 张，位置写死，扫完回平视） |
| `GET /transcode[?src=/TMP/video.mjv][&save=1&name=]` | **板端把 .mjv(+.mja) 封成 AVI 写 SD**（无损重打包） |
| `GET /stop` | 中止当前任务（录像/录音收尾落盘，运动中止） |
| `GET /move?pitch=&yaw=[&speed=&accel=]` | 运动；两个轴同时给就**并行走**（独立通道），只花 max(轴向时间) |
| `GET /golevel` | 平滑回到标定的平视位 |
| `GET /sensor[?preset=auto\|lowlight]` | 传感器预设（不带参数=只读） |
| `GET /files` | 列出 `/TMP` 与 `/PERM` |
| `GET /download?f=/TMP/frame.jpg[&start=&len=]` | **唯一的取回方式** |
| `GET /delete?f=` | 删除一个文件 |
| `GET /level?pitch=&yaw=` / `GET /save` | 把当前姿态记为平视 / 写 NVS |
| `GET /config[?speed=&accel=&jerk=&pitchmin=&pitchmax=&yawmin=&yawmax=]` | 安全参数（有硬上限，见 §6） |
| `GET /wifi[?ssid=&pass=]` / `/wifi/info` / `/wifi/reconnect` | WiFi 配置 |
| `GET /reboot` | 软重启 |

### 画质预设（写死，没有别的画质参数）

| `q` | 分辨率 | JPEG 质量 | 典型体积 |
|---|---|---|---|
| `high` | 1600×1200 | 4 | 120~400 KB |
| `normal`（默认） | 1600×1200 | 10 | 60~350 KB |
| `fast` | 640×480 | 20 | ~11 KB |

### 永久标记

`save=1` 时**必须**给 `&name=`，否则 400 `name_required`：

```bash
curl "/capture?q=high&save=1&name=demo"          # -> /PERM/demo.jpg
curl "/record?seconds=10&save=1&name=run1"       # -> /PERM/run1.mjv + run1.mja
curl "/scan?save=1&name=room"                    # -> /PERM/room_1.jpg … room_9.jpg
```

不带 `save` 就写 `/TMP` 下的固定名，下一次同类型拍摄直接覆盖。

### 九宫格布局（位置与文件名都写死）

行 = `{pitchMin, 平视pitch, pitchMax}`，列 = `{yawMin, 平视yaw, yawMax}` ——
**中间行/列穿过标定好的平视位**，所以中心那格就是"摆正视角"。

| | 列 1 yawMin | 列 2 平视yaw | 列 3 yawMax |
|---|---|---|---|
| **行 1** pitchMin | `scan1` | `scan2` | `scan3` |
| **行 2** 平视pitch | `scan4` | **`scan5` 摆正视角** | `scan6` |
| **行 3** pitchMax | `scan7` | `scan8` | `scan9` |

即 4 个极限角 + 4 个居中极限角 + 1 张平视。

**拍摄顺序**（不走文件名顺序，走一条闭合巡回）：
`scan5 → scan6 → scan3 → scan2 → scan1 → scan4 → scan7 → scan8 → scan9 → 回平视`。
从平视出发（第一张零位移）、每行单向扫过不再往返、只走一次 `pitchMax` 往返。
单格到位后等 **350 ms** 静置再拍（高速到位仍有残余振动，等它定住图才不虚）。

### 下载被拒

固件正在写 SD 时，`/download` 直接返回：

```
HTTP 409 {"ok":false,"err":"wait_for_write","msg":"board is writing to SD, retry after the job finishes"}
```

等任务结束再下即可（Host 侧会自动等待重试）。

## 4. `/status`

```json
{
  "fw": "gimbal-api/2.0",
  "state": "idle|done|capturing|recording|recording_audio|scanning|moving|error",
  "busy": false,
  "writing": false,            // 正在写 SD（/download 会被拒）
  "msg": "at level pitch=31.0 yaw=101.2",
  "progress": 1.00,
  "frames": 0, "bytes": 0,     // 本次任务的帧数/字节
  "gimbal": { "pitch": 31.0, "yaw": 101.2, "moving": false },
  "limits": { "pitch": [10,170], "yaw": [25,155] },
  "preset": "normal", "sensor": "auto",
  "level": { "pitch": 31.0, "yaw": 101.2, "saved": true },
  "hw": { "cam": true, "sd": true, "mic": true, "pca": true },
  "battery_v": null,
  "ip": "192.168.1.201", "rssi": -40, "heap": 244000, "uptime_ms": 12345
}
```

没有帧序号、帧年龄、健康计数那一套 —— 因为取帧只有"写 SD → 下载"一条路，且每次覆盖写，
不存在"这是哪一帧"的歧义。

## 5. 网络与延迟（实测）

板端 HTTP 吞吐 **~55~60 KB/s**，每请求另有 **~0.6 s** 固定开销。所以：

- `capture` = 拍一帧 + 写 SD ≈ **0.4~2 s**（明亮）/**5~8 s**（暗光，单帧 330~360 KB）
- `download` 单独再花一次传输时间（350 KB ≈ 6 s；11 KB ≈ 0.4 s）
- 10 s 录像 ≈ 3~4 MB，下载要一分钟以上

**慢不等于失败。** 想要快就用 `q=fast`（11 KB）或给目标补光。

## 6. 运动安全（防甩线）

| 参数 | 默认 | 硬上限 |
|---|---|---|
| `speed` | 85 °/s | 90 °/s |
| `accel` | 180 °/s² | 180 °/s² |
| `jerk` | 600 °/s³ | 600 °/s³ |
| pitch 行程 | 10~170 | — |
| yaw 行程 | 25~155 | — |

请求超过上限会被静默夹住（`/status` 的 `msg` 里是实际生效值）。运动是梯形 + jerk 限制曲线，
没有"起步抽一下/到点急停"。**两个轴并行驱动**，对角移动只花 max(轴向时间)。
硬件上仍要留 5~10 cm 服务环 + 固定点，别让 FPC 吃拉力。

> 实测（2026-11-23）：39° 单轴 1.1 s、139°+61° 对角 1.9 s（旧版串行 7.2 s）、
> 整轮九宫格 **16.7 s**（旧版 56.4 s）。85°/s 下抓拍的图与 30°/s 时体积/清晰度一致（无运动模糊）。
> 这些上限存在 NVS 里，`/config?speed=&accel=&jerk=` 可改；改完重启也保留。

## 7. 平视标定

```bash
curl "/move?pitch=31&yaw=101.2"     # 用 see_look / move 把镜头摆到真正水平
curl "/level?pitch=31&yaw=101.2"    # 记为平视（内存）
curl "/save"                        # 写 NVS，掉电不丢
curl "/golevel"                     # 之后随时平滑回到这里
```

出厂值 `pitch=31.0 yaw=101.2`（2026-11-19 实测）。

## 8. 开机流程

1. PCA9685 初始化 → SD（40 MHz，失败退 20 MHz）→ 相机 → 麦克风
2. 建 `/TMP`、`/PERM`，**清空 `/TMP`**
3. 云台平滑回平视（pitch → yaw）
4. 连 WiFi（20 s 超时后切 AP `GIMBAL-CFG / 12345678`），起 HTTP
5. WiFi 看门狗：掉线 15 s 自动重连

**没有开机自动扫描。** 要房间预览就 `/scan`。

## 9. 已知问题

- 偶发重启**未复现**（2.0 精简后 06:00 起连续功能测试与 9 格扫描均未见重启）。若再出现，
  `GET /status` 的 `state` 与串口日志是唯一线索（本版不再维护 `boot_count` 等诊断字段）。
- 暗光下 JPEG 体积大、传输慢（§5），这是硬件与网络限制，不是缺陷。

## 9.5 媒体文件格式

`.jpg` / `.wav` 是标准格式；`.mjv` / `.mja` 是裸记录流，需要解码：
`node tools/mjv2avi.mjs video.mjv` → AVI。字节级说明见 [media-formats.md](media-formats.md)。

### 板端转码（2.0 起）

录完的 `.mjv`/`.mja` 是裸记录流，板子可以自己把它们封成能直接播的 AVI：

```bash
curl "/transcode"                          # /TMP/video.mjv + .mja -> /TMP/video.avi
curl "/transcode?save=1&name=clip1"        # -> /PERM/clip1.avi
curl "/transcode?src=/PERM/clip1.mjv"      # 转永久目录里的录像
```

- 实现：独立任务里**流式**搬运（16 KB 缓冲），不把整段录像读进内存
- 状态：期间 `state="transcoding"`、`writing=true`，`/download` 回 `409 wait_for_write`，
  `/files` 返回空列表（SD 库不是线程安全的，写卡期间不开目录）
- 进度：`/status` 的 `progress` 按已搬运字节数算
- 实测：640×480 / 4.4 MB → **4.7 s**；1600×1200 / 3.7 MB → **8.3 s**
- **无损**：只重打包，AVI 里每帧与 `.mjv` 的记录逐字节相同（已逐字节比对验证）
- 不做旋转：板端没有 JPEG 解码器；侧装 90° 的摆正留给浏览器/CSS 或 PC 端工具

## 10. 网页控制台

浏览器打开 `http://192.168.1.201/` 就是一个完整的操作台（页面内嵌在固件里，**不依赖外网/CDN**）：

| 区块 | 能做什么 |
|---|---|
| 状态 | state / msg / 姿态 / rssi / heap / uptime，每秒刷新；busy 与"写 SD 中"会亮标记 |
| 云台 | pitch / yaw 滑块 + 移动、回平视、四个方向微调 ±10° |
| 拍照 | 三档画质 → 拍一张 → 直接显示在页面上（CSS 转正 90°）→ 下载这张 / 存为永久 |
| 九宫格 | 扫一轮（约 17 s），扫完自动铺 3×3 缩略图，点图放大 |
| 录像/录音 | 秒数 + 画质 → 开始 → **停止按钮任何状态都可点** |
| 传感器 | auto / lowlight 切换 |
| 运动参数 | speed / accel 直接改（写 NVS） |
| SD 卡 | 列出 `/TMP` 与 `/PERM`，逐行下载/删除 |
| 日志 | 页面内的操作流水（含错误原文） |

实现细节：

- 页面源码是 [`firmware/gimbal_api/webui.html`](../firmware/gimbal_api/webui.html)，**改它**，然后
  `node tools/embed-webui.mjs` 把内容嵌进 `.ino` 的 `PAGE` 字符串再编译烧录。
  `node tools/embed-webui.mjs --check` 用来自检"两边是否一致"（不一致退出码 1，可挂 CI）。
- 图片缓存：`/TMP/frame.jpg` 每次覆盖写，所以页面加载时都带 `?t=<时间戳>` 强制刷新。
- 板端写 SD 时下载会回 `409 wait_for_write`，页面会自动等它写完（最多约 24 s）再加载。
- 旋转：相机侧装 90°，板端不做旋转，由页面用 CSS `rotate(90deg)` + 等比缩放显示；
  下载下来的是**未旋转**的原始 JPEG（1600×1200）。

## 11. 诊断端点

排查"为什么这么慢"用的，不参与业务流程。

| 端点 | 作用 |
|---|---|
| `GET /bench?kb=N[&nd=1]` | **纯网络下行**：从 PSRAM 缓冲狂写 N KB，完全不碰 SD。结果写进 `/status.bench.net_kbs` |
| `POST /upbench?kb=N` | **纯网络上行**：读掉客户端灌进来的 N KB，结果写进 `/status.bench.up_kbs` |
| `GET /sdbench?f=<path>` | **纯 SD 读**：把文件读一遍，返回 `{bytes,ms,kbs}` |
| `GET /sniff?ms=N` | **抓包统计**：空口速率分布、管理/数据帧占比、估算占用率 |
| `GET /wifi/ps` | **只**关省电（`setSleep(false)` + `WIFI_PS_NONE`），不碰带宽；回读实际值 |
| `GET /wifi/tune[?bw=20\|40]` | 重新套用全部提速参数（省电/发射功率/带宽）并回读 ps、tx_power、ap_phy |

### 2026-11-23 实测（本机环境）

| 项目 | 数值 |
|---|---|
| 官方 TCP 目标（ESP-IDF 文档） | **20 Mbit/s**；PHY 上限 150 Mbps（HT40 1T1R） |
| 本机 WiFi 下行 | **53~70 KB/s（0.41~0.55 Mbit/s）** |
| 本机 WiFi 上行 | 69~100 KB/s（对称 → 瓶颈在空口，不是发送路径） |
| SD 读 | **1442 KB/s**（比网络快 20 倍 → 不是 SD 拖慢） |
| 1/2/4/8 条并发 | 总吞吐恒为 65 KB/s（每连接按比例下降 → 空口共享，不是 TCP 窗口） |
| HT20 vs HT40 | 57 vs 63 KB/s（无意义差别） |
| 省电 | 运行时回读 `ps=NONE`、`tx_power=20.0 dBm`、RSSI −45 dBm |
| 空口占用 | **43%**，其中 **82% 的帧是管理帧（beacon）** |
| AP 发给本机的速率 | 以 6 Mbps 为主（11g 基本速率，说明 AP 的速率控制认为链路差） |

**结论**：不是固件问题、也不是省电没关。是 2.4 GHz **信道 6 被周边约 40 个 AP 的 beacon 挤满**
（历史记录在 [wifi-report.md](wifi-report.md) 里也写过"41 个 AP 挤在 ch6"）。
同一固件在干净信道上曾测到 **200~390 KB/s**（见该报告 §3.5）。
