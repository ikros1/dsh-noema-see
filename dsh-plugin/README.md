# dsh-noema-see · 眼睛插件（ESP32-S3 / gimbal-api 2.0）

Noema 的「看」这个器官。**纯 ESM，无构建步骤**，只 import Node 内置模块；
所有硬件动作都通过局域网 HTTP 交给板子自己做。

```text
                       ┌──────────── 局域网 HTTP ────────────┐
DSH Host ─ ctx.tools ─▶│ index.mjs  (本插件，Host 半边)       │
   │                   │  · 8 个工具 / 租约 / 附件 / 日志      │
   │                   │  · EspClient (fetch, 分段下载)       │
   │                   └──────────────┬───────────────────────┘
   │                                  │ /status /capture /record /scan
   │                                  │ /move /files /download …
   ▼                                  ▼
 ctx.see = service        XIAO ESP32S3 Sense + OV2640 + PCA9685 云台
                          相机/舵机/麦克风/SD 都由板子自己管
```

器官契约见 [`../README.md`](../README.md)；板端 API 见 [`../docs/http-api.md`](../docs/http-api.md)。

---

## 1. 三条规矩（其他都在下面）

1. **取帧只有一个工具**：`see_capture`。它让板子拍一帧**写到 SD 卡**，返回文件路径。
2. **取回只有一个方式**：`see_files(download="…")`。任何模式都不自动回传。
3. **轴只有两个名字**：`pitch`（俯仰，越大越抬头）/ `yaw`（水平，越大越向左）。
   板端物理通道就叫 ch0/ch1，参数就叫 `pitch`/`yaw`，**没有 pan/tilt 别名**。

## 2. 为什么不会有"旧帧"

板端每次拍摄都是**先删旧文件、再写新文件**，且临时文件名写死（`/TMP/frame.jpg`）。
所以：

- 你 `see_capture` 得到的一定是刚拍的那一张；
- 你下载 `/TMP/frame.jpg` 得到的一定是**最后一次**拍摄的结果；
- 不存在"这是哪一帧/新不新鲜/帧序号是多少"的问题，因此也没有那一套参数字段。

板子内部取帧时会先丢掉驱动队列里已完成的帧，再取一帧 —— 保证是请求之后采集的新帧。

> 想手动操作（点按钮拍照、拖滑块转云台、看九宫格）就直接开浏览器访问 `http://192.168.1.201/`
> —— 固件里内嵌了一个控制台，不需要装任何东西。

## 3. 延迟（最容易误判成"失败"）

板端 HTTP 实测 **~55~60 KB/s**（**本机信道拥挤时的实测值**；同一固件在干净信道上到过 200~390 KB/s，SD 读本身有 1.4 MB/s —— 慢在网络不在板子），每请求另有 **~0.6 s** 固定开销。

| 操作 | 明亮 | 暗光（高增益，单帧 330~360 KB） |
|---|---|---|
| `see_capture`（拍 + 写 SD） | 0.4~2 s | 5~8 s |
| `see_files(download)`（350 KB） | ~6 s | ~6 s |
| `see_capture(q=fast)`（11 KB） | ~0.4 s | ~0.6 s |
| 10 s 录像回传（3~4 MB） | 一分多钟 | 一分多钟 |

**慢不等于失败**：内部已按板端的 `409 wait_for_write` / 超时做等待重试。
不要按秒数判定失败，也不要因为慢就反复重试（只会更慢）。要快就 `q=fast` 或补光。

## 4. 工具（10 个）

| 工具 | 作用 | 租约 |
|---|---|---|
| `see_status` | 固件/状态/姿态/限位/画质预设/传感器/硬件/是否在写卡/WiFi/租约 | 无 |
| `see_capture` | **唯一的取帧工具**：`quality`=high\|normal\|fast，可选 `permanent`+`name`；返回文件路径（不回传） | exclusive |
| `see_look` | 转到绝对角或相对增量，等到停稳；两个轴**并行**走（一条请求） | exclusive |
| `see_scan` | 3×3 九宫格（9 张，位置固定），扫完自动回平视；`permanent`+`name` 可选。**实测 16.7 s** | exclusive |
| `see_record` | 录像（MJV+MJA），可选永久；**不自动回传** | exclusive |
| `see_audio` | 单独录音（WAV，`/TMP/audio.wav`），可选永久 | exclusive |
| `see_transcode` | **板端**把 .mjv 封成 AVI（无损重打包，约 5~8 s），可选永久 | exclusive |
| `see_files` | 列 `/TMP` 与 `/PERM`；`download=` 才下载（jpg 会附上图片） | shared |
| `see_sensor` | 传感器两档：`auto` / `lowlight` | 无 |
| `see_stop` | 中止当前任务（录像收尾落盘、运动停止） | 无 |

### 典型用法

```text
看一眼：   see_capture()                 -> /TMP/frame.jpg
           see_files(download="/TMP/frame.jpg")   -> 本机文件 + 图片
对位：     see_look(pitch=60)             -> 等停稳
           see_capture() + see_files(...) -> 确认画面里是什么
全景：     see_scan()                     -> /TMP/scan1..9.jpg
           see_files(download="/TMP/scan5.jpg")  …
留档：     see_capture(permanent=true, name="scene1")  -> /PERM/scene1.jpg（重启不丢）
```

> 下载回来的 `.mjv`/`.mja` 不是标准容器，解码方式：
> `node ../tools/mjv2avi.mjs video.mjv` → AVI（MJPEG+PCM），格式细节见
> [../docs/media-formats.md](../docs/media-formats.md)。`.jpg` / `.wav` 是标准格式，直接能看/能听。

## 5. 存储

| 目录 | 内容 | 生命周期 |
|---|---|---|
| `/TMP` | `frame.jpg`、`scan1..9.jpg`、`video.mjv/.mja`、`audio.wav` | **每次开机清空**，同名覆盖写，总量恒定 |
| `/PERM` | 调用方给名字的文件 | 永不自动删除（用 `see_files` 看，`/delete` 删） |

> 开机清空 `/TMP` 是**破坏性**的：重启前没下载走的临时素材会丢。要留就先 `see_files(download=...)`
> 或直接拍成 permanent。

## 6. 画质预设（写死）

| `quality` | 分辨率 | JPEG 质量 | 用途 |
|---|---|---|---|
| `high` | 1600×1200 | 4 | 要看清细节 |
| `normal`（默认） | 1600×1200 | 10 | 日常 |
| `fast` | 640×480 | 20 | 快速/暗光下提速 |

没有别的画质参数。要更亮只有 `see_sensor(preset="lowlight")` 或补光（提增益会放大噪声）。

## 7. 精度：没有编码器

PCA9685 + 两个普通模拟舵机，**无编码器、无闭环**：

- **死区约 2–3°**：只改 1–2° 可能一动不动；微调一次给 ≥5°。
- 返回的是**指令角**，不是真实机械角；同一组数字两次看到的画面不同是正常的。
- 想知道"到底拍到什么"只能 `see_capture` + `see_files` 看图，**别按数字推断**。
- 速度上限 85°/s、加速度 180°/s²（NVS 持久化，`/config` 可改）。实测 39° 单轴 1.1 s、
  139°+61° 对角 1.9 s、整轮九宫格 16.7 s；这个速度下抓拍的图与 30°/s 时同样清晰。

## 8. 画面朝向

相机模组侧装 90°，板端只有 `hflip/vflip`，所以摆正在 Host 侧做：
`see_files` 下载 jpg 时用 `jpeg-js` 解码 → 转置 → 重编码（1600×1200 约 150~270 ms），配置项
`image: { rotation: 90, quality: 80 }`；模组机械转正后设 `rotation: 0`。

## 9. 板端 API 一览

| 端点 | 用途 |
|---|---|
| `GET /status` | 状态（state/busy/writing/pose/limits/preset/sensor/hw/ip/rssi/heap） |
| `GET /capture?q=&save=&name=` | 拍一帧写 SD |
| `GET /record?seconds=&q=&save=&name=` | 录像 |
| `GET /audio?seconds=&save=&name=` | 录音 |
| `GET /scan?save=&name=` | 九宫格扫描 |
| `GET /move?pitch=|yaw=&speed=&accel=` | 单轴运动 |
| `GET /golevel` / `/level` / `/save` | 平视 |
| `GET /sensor?preset=auto\|lowlight` | 传感器 |
| `GET /files` / `/download?f=` / `/delete?f=` | 文件 |
| `GET /stop` / `/config` / `/wifi…` / `/reboot` | 其他 |

细节（含九宫格坐标表、409 语义、安全上限）见 [`../docs/http-api.md`](../docs/http-api.md)。

## 10. 安装与配置

```powershell
cd dsh-noema-see/dsh-plugin
npm install --omit=dev        # 只为 jpeg-js（纯 JS，约 30 KB）
dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/dsh-noema-see/dsh-plugin
# 宿主启动时才 import 一次、没有热重载：改完必须重启宿主
```

| 配置 | 默认 | 说明 |
|---|---|---|
| `baseUrl` | `http://192.168.1.201` | 板子地址 |
| `limits` | `{pitch:[10,170], yaw:[25,155]}` | 插件侧软限位（与板端一致） |
| `motion` | `{vmax:85, amax:180}` | 仅在调用时显式给 `speed` 才下发；否则用板端 85°/s |
| `capture.quality` | `normal` | 默认画质预设 |
| `download` | `{chunkBytes:262144, idleTimeoutMs:45000, totalTimeoutMs:900000, writeWaitMs:60000}` | 分段下载与"等写卡完成"的预算 |
| `image` | `{rotation:90, quality:80}` | 侧装摆正 |
| `mediaDir` | `~/Downloads` | `see_files` 下载目录 |
| `logDir` | `<DSH_HOME>/logs/dsh-noema-see` | JSONL 日志 |

## 11. 测试

```powershell
cd dsh-noema-see/dsh-plugin
node test/check.mjs              # 10 个工具全量功能检查（18 项；会动云台/拍照/录像/录音/扫描/转码）
node test/check.mjs --readonly   # 只读：status / files / sensor
node test/soak.mjs --minutes 10  # 长时间压力（混入 look/scan/record/sensor）
```

最近一次（2026-11-23，固件 `gimbal-api/2.0` / 插件 3.0.0）：
**功能 17/17 通过**（同名覆盖写、`permanent` 必填 name、九宫格固定名、写卡期间下载自动等待、
两轴并行到位、永久录像/扫描、录音、录像中途中止）；
**soak 8/8 通过**（25 分钟 452 轮混合 + 10 分钟 183 轮：0 失败、0 字节不一致、0 多余文件、
无重启、heap 全程稳定在 228.7 KB、取帧 p50 187 ms / 下载 p50 319 ms）。

`see_status` 第一行会打印插件版本与 run id —— 改完插件重启宿主后应该变化：

```
plugin: dsh-noema-see/3.0.0 (run 1a2b3c4d) · service=READY
```

## 12. 未做

- **常驻采样**：还没包成 `dsh-noema-input/sensors/see.mjs`。
- **身份**：只有像素，没有"是谁"。
- **闭环校准**：无编码器，移动后仍需取图确认。
- **偶发重启**：2.0 精简后本轮测试未复现；再出现就看串口日志。
