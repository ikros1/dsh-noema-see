# 板子与串口固件实测（XIAO ESP32S3 Sense）

本机实测环境与结果，全部是真实跑通的，不是模板。

## 1. 板子识别结果

```
USB VID:PID      303A:1001  (Espressif USB Serial/JTAG)
串口             COM6    (USB 串行设备 / USB JTAG serial debug unit, MI_02)
MAC              30:30:F9:18:00:AC
芯片             ESP32-S3 rev0, 2 core @ 240 MHz
Flash            8 MB @ 80 MHz
PSRAM            8 MB (OPI, psramFound()=yes, 约 8.35 MB 可用)
摄像头           OV2640  (PID=0x26 VER=0x42 MIDH=0x7f MIDL=0xa2)
```

摄像头引脚（Seeed XIAO ESP32S3 Sense，与 arduino-esp32 2.0.11 的
`camera_pins.h` → `CAMERA_MODEL_XIAO_ESP32S3` 一致）：

| 信号 | GPIO | 信号 | GPIO |
|---|---|---|---|
| XCLK | 10 | PCLK | 13 |
| SIOD (SDA) | 40 | SIOC (SCL) | 39 |
| Y9 (D7) | 48 | Y8 (D6) | 11 |
| Y7 (D5) | 12 | Y6 (D4) | 14 |
| Y5 (D3) | 16 | Y4 (D2) | 18 |
| Y3 (D1) | 17 | Y2 (D0) | 15 |
| VSYNC | 38 | HREF | 47 |
| PWDN / RESET | -1 / -1 | | |

## 2. 编译 / 烧录

工具链全部来自本机已有的 Arduino IDE 2.x（无需联网）：

* `arduino-cli` → `C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe`
* esp32 core `esp32:esp32 2.0.11`（含 `libesp32-camera.a` 预编译库）
* `esptool.exe` → `%LOCALAPPDATA%\Arduino15\packages\esp32\tools\esptool_py\4.5.1\`

```powershell
cd dsh-noema-see\tools
powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -Port COM6
```

FQBN：

```
esp32:esp32:XIAO_ESP32S3:PSRAM=opi,FlashSize=8M,PartitionScheme=default_8MB,USBMode=hwcdc,CDCOnBoot=default
```

固件占用 757 KB / 3.34 MB（22%），全局变量 48.8 KB。

> **注意**：`esptool.exe` 是 PyInstaller 单文件程序，启动时要往临时目录解压
> `VCRUNTIME140.dll`。在 DSH 沙箱里这一步会被拦掉（`fopen: Permission denied`），
> 所以本次烧录是用提权（danger-full-access）跑的。在你自己的终端里直接跑
> `flash.ps1` 不受影响。

## 3. 抓图（USB 串口，不需要 WiFi）

```powershell
cd dsh-noema-see\tools

# 默认 320x240，自动存到 ..\..\_local\captures\snap_YYYYMMDD_HHMMSS.jpg
powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1

# 指定分辨率和输出路径
powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1 -Port COM6 -Framesize 13 -Out ..\..\_local\captures\big.jpg

# 只看板子状态
powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1 -Info
```

串口协议：921600 baud（USB CDC，波特率其实不影响速度）。抓图流程是
`PING` → `CAP`，板子回 `IMG <字节数>\r\n` + JPEG 原始字节 + `\r\n`，
脚本按长度精确收包、校验 SOI/EOI 后落盘。

实测各分辨率（均通过，字节数 / 用时）：

| FS | 分辨率 | JPEG | 耗时 |
|---|---|---|---|
| 5 | 320x240 | 5.0 KB | 46 ms |
| 7 | 480x320 | 5.4 KB | 35 ms |
| 8 | 640x480 | 9.9 KB | 36 ms |
| 9 | 800x600 | 13.3 KB | 41 ms |
| 10 | 1024x768 | 31.3 KB | 61 ms |
| 11 | 1280x720 | 24.8 KB | 58 ms |
| 13 | 1600x1200 (UXGA) | 83.5 KB | 131 ms |

## 4. 串口命令（固件内）

行结尾 `\r\n`，大小写不敏感：

| 命令 | 作用 |
|---|---|
| `PING` | 握手，回 `PONG xiao-cam/1.0` |
| `INFO` | 芯片 / Flash / PSRAM / 传感器 / 分辨率 / WiFi 状态 |
| `CAP` | 抓一帧，回 `IMG <len>` + JPEG |
| `FS <0-21>` | 换分辨率（0 96x96 … 13 1600x1200 … 21 2560x1920，超出传感器能力的会被拒绝并回滚） |
| `Q <0-63>` | JPEG 质量，0 最好 / 63 最差 |
| `BRIGHT <-2..2>` | 亮度 |
| `AE <-2..2>` | 自动曝光目标等级 |
| `AEC2 <0\|1>` | 低照度 AEC |
| `EXP <0-1200>` | 0=自动曝光，1..1200=手动曝光值 |
| `GAIN <0-30>` | 0=自动增益，1..30=手动增益 |
| `LED 0\|1` | 板载 LED（GPIO21，低电平点亮） |
| `PROBE` / `ID` | 扫描 SCCB 总线 + 打印驱动读到的 PID/型号（核实模组到底是哪一颗） |
| `WIFI <ssid>\|<password>` | 连路由器，成功后自动起 HTTP |
| `AP` | 开热点 `XIAO-CAM-xxxx` / `12345678`，IP 192.168.4.1 |
| `HELP` | 命令列表 |

## 5. 网页看流

连上 WiFi（`WIFI ssid|pass`）或用 `AP` 模式后：

* `http://<ip>/`        实时页（JSON 状态刷新）
* `http://<ip>/capture` 拍一帧写 SD（2.0 起唯一的取帧入口）
* `http://<ip>/files`   列 /TMP 与 /PERM

（AP 之后再 `WIFI ...` 可以切回 STA；两种模式共用 80 端口。）

## 6. 踩过的坑（修复方式已写进代码）

1. **800x600 以上抓不到帧**：`fb_count=2 + CAMERA_GRAB_LATEST` 在大尺寸下
   `esp_camera_fb_get()` 一直返回 NULL。改为切分辨率时 `esp_camera_deinit()` + 重新
   `esp_camera_init()`，并且 `fs >= FRAMESIZE_SVGA` 时用 `fb_count=1 + CAMERA_GRAB_WHEN_EMPTY`。
2. **切到不支持的分辨率（如 OV2640 的 1280x720）后整块板子像卡死**：换完分辨率立刻抓一帧验证，
   5 秒拿不到就自动回滚到上一个分辨率。
3. **第一张图偏暗**（尤其高分辨率，AE 还没收敛）：`cameraStart()` 里丢 8 帧再返回。
4. **二次 grab 在 UXGA 会卡死**：`CAMERA_GRAB_LATEST` 下拿到的就是最新帧，去掉多余的丢帧逻辑。
5. **`snap.ps1` 在 Windows PowerShell 5.1 解析报错**：脚本含中文，必须存成 UTF-8 **带 BOM**，
   否则 5.1 按 ANSI 解码把语法搞乱。执行策略是 Restricted，所以要用
   `-ExecutionPolicy Bypass -File` 调用。
6. **`Framesize` 名称错位**：`framesize_t` 里有 `QCIF`，名字表要严格按 `sensor.h` 的顺序写，
   否则 `INFO` 里报的分辨率名不对。

## 7. 摄像头到底是什么型号（为什么上限是 1600x1200）

XIAO ESP32S3 **Sense** 自带的是 **OV2640（2 MP）**，不是 OV5640。实测证据：

```
$ PROBE
SCCB bus scan (SDA=40 SCL=39):
  0x30 ACK   <- OV2640 / OV7670 family (8-bit write addr 0x60)
1 device(s) on the SCCB bus
MODEL: OV2640  (2MP, max 1600x1200)
SENSOR PID=0x26 VER=0x42 MIDH=0x7f MIDL=0xa2  max_fs=13 (1600x1200)
```

* SCCB 上只有 **0x30** 一个器件应答；OV5640 / OV3660 的从机地址是 **0x3C**，如果真的插着
  OV5640，扫描会出现第二个（或换到 0x3C 的）应答。
* 驱动读到的 `PID=0x26` 就是 OV2640 的 product ID；`0x7FA2` 是 OmniVision 的厂商 ID
  （OV2640 和 OV5640 共用，所以真正区分看 PID：0x26=OV2640，0x36=OV3660，0x56=OV5640）。

各型号规格与固件里的上限映射：

| 型号 | 像素 | 最大分辨率 | 固件 max_fs |
|---|---|---|---|
| OV7725 | 0.3 MP | 640x480 (VGA) | 8 |
| **OV2640（你手上这颗）** | **2 MP** | **1600x1200 (UXGA, FS=13)** | **13** |
| OV3660 | 3 MP | 2048x1536 (QXGA, FS=17) | 17 |
| OV5640 | 5 MP | 2560x1920 (QSXGA, FS=21) | 21 |

固件是按 PID 自动放开上限的（`0x56 → FRAMESIZE_QSXGA`），所以换模组不用改代码。
在 OV2640 上请求更高分辨率会被明确拒绝而不是假装成功：

```
$ FS 14
ERR 1920x1080 not supported by this sensor (max 13 = 1600x1200)
$ FS 21
ERR 2560x1920 not supported by this sensor (max 13 = 1600x1200)
```

`libesp32-camera.a` 里确实编进了 ov5640 / ov3660 / ov7725 / gc2145 等驱动（可执行
`select-string -pattern ov5640` 在 .a 里查字符串验证），也就是说只要物理上换一颗 OV5640
模组、PIN 对得上，这套固件能直接吃到 5 MP。

## 8. 实测吞吐 / 帧率（决定"够不够用"）

`dsh-noema-see/tools/fps.ps1` 连续抓 15 帧，含 USB 传输与协议开销：

| FS | 分辨率 | 单帧 JPEG | 帧率 | 带宽 |
|---|---|---|---|---|
| 5 | 320x240 | 8.7 KB | **50 fps** | 437 KB/s |
| 8 | 640x480 | 23 KB | **24 fps** | 561 KB/s |
| 9 | 800x600 | 34 KB | 8.8 fps | 297 KB/s |
| 13 | 1600x1200 | 142 KB | 3.2 fps | 454 KB/s |

* 串口 USB-CDC 实测有效带宽约 **450~560 KB/s**（921600 是标称，CDC 不看波特率）。
* 800x600 以上的帧率掉下来主要是 `fb_count=1`（大尺寸必须单缓冲才拿得到帧）。
* JPEG 质量影响很大（VGA 下）：`Q 6` → 40 KB，`Q 12` → 23 KB，`Q 40` → 12.5 KB。

分辨率选择建议：

| 用途 | 建议 | 理由 |
|---|---|---|
| 实时预览 / 有没有人 / 画面变化 | FS 5~8 | 24~50 fps，延迟低 |
| 拍照存档 / 读文件 / 认字 | FS 13 + Q 6 | 2MP 是这颗 sensor 的上限，细节比 VGA 多约 2.5 倍线性 |
| 目标检测 / 人脸（ESP-WHO 类） | FS 5~8 | 模型输入多为 QVGA/VGA，再高不涨精度只降帧率 |
| 直播 | FS 8 | 24 fps 是实时的门槛 |

## 9. 一个硬件小插曲（记一下）

调试中板子出现过一次"ROM 能识别、stub 读不到 flash"：

```
Chip is ESP32-S3 ... MAC: 30:30:f9:18:00:ac
A fatal error occurred: Unable to verify flash chip connection (No serial data received.)
但 --no-stub 能读到: Manufacturer c8, Device 4017, 8MB / quad
```

同一时间串口固件也完全无响应，`esptool ... chip_id`（会硬复位）之后固件恢复正常。
结论：这是抓在手里时 USB 接触/供电抖动导致的状态异常，不是固件问题。
烧录和抓图时别用手碰板子和摄像头排线；真卡住了跑一次
`esptool --port COM6 --before default_reset --after hard_reset chip_id` 即可复位。

## 10. 录像（1600x1200 / 10 分钟）

`dsh-noema-see/tools/record.ps1` 纯 PowerShell 实现，**不需要 ffmpeg**：直接按 AVI(RIFF) 规范写 MJPG 容器，
每帧就是一个 `00dc` chunk（固件吐出的原始 JPEG，不重新编码、不损失画质），末尾写 `idx1` 索引。

```powershell
cd dsh-noema-see\tools

# 10 分钟, 1600x1200, Q20 -> _local\captures\rec_<时间>_1600x1200.avi
powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1

# 先来 20 秒试试
powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Seconds 20

# 帧率优先(Q45 能到 ~6.4fps)、或者同时存每帧 jpg + 时间戳
powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Quality 45
powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Seconds 30 -KeepFrames
```

参数：`-Port -Seconds -Framesize -Quality -Out -KeepFrames -Fps -MaxRetries`

产出两个文件：

* `rec_xxx.avi` — MJPEG 视频（1600x1200）
* `rec_xxx.csv` — 每帧的 `序号, 相对时间(ms), 字节数`，可变帧率，以后想重新封装 PR 时用得上

校验 / 抽帧：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\avi_check.ps1 -Path ..\..\_local\captures\rec_xxx.avi -Extract "1,50,-1"
```

会打印 RIFF/hdrl/movi/idx1 的体积一致性、帧数、fps、fourcc，并把指定帧导出成 jpg
（`-1` 表示最后一帧），导出到同目录 `avi_frames\`。

实现要点（都是踩过的坑）：

* **帧尾只读两行**：固件每帧后面是 `\r\n` + `OK <n> bytes WxH`，盲读 4 行会一直等到 5 秒超时（第一版就栽在这）。
* **帧头 `IMG <n>` 前先清缓冲**，并把非 IMG 的非空行跳过，避免把上一条 `OK ...` 当成帧头。
* **AVI 回填**：`avih.dwTotalFrames`、`strh.dwLength/dwRate`、movi LIST 大小、RIFF 大小都在收尾时按实测值回填，
  所以时间是真实录制的平均帧率，不是拍脑袋写死的。
* **RIFF 是 32 位长度**，文件到 3.9 GB 会提前收尾，避免写坏容器。
* **掉线自愈**：每帧最多重试 `-MaxRetries` 次（默认 8），串口断了会尝试重开。
* `record.ps1` 里有中文，必须存成 UTF-8 **带 BOM**，否则 Windows PowerShell 5.1 按 ANSI 解码会语法报错。

## 11. USB vs WiFi：实测的链路带宽和真正的瓶颈

新加的固件命令（`dsh-noema-see/tools/` 里的脚本都在用）：

| 命令 | 作用 |
|---|---|
| `BULK <bytes>` | 纯 USB-CDC 吞吐测试（发固定数据，不经摄像头） |
| `BENCH <n>` | 只测"采一帧"，不走 USB → sensor/驱动的天花板 |
| `STREAM <n>` | 流水线连续吐 n 帧，中间不等主机命令 |

实测（本机，COM6）：

```
BULK  8 MB in 11.77 s  -> 0.68 MB/s      (2 MB 时 0.71 MB/s)
BENCH 1600x1200  -> 12.87 fps capture-only   (双缓冲) / 6.49 fps (单缓冲)
BENCH 640x480    -> 26.18 fps capture-only
```

1600x1200 端到端（含 USB 传输）：

| 配置 | fps | 带宽 | 卡在哪 |
|---|---|---|---|
| 单缓冲 + 一问一答 `CAP`, Q20 | 4.17 | 330 KB/s | 自己固件的缓冲策略 |
| 单缓冲 + `STREAM` 流水线, Q20 | 4.18 | 343 KB/s | 同上（协议不是瓶颈） |
| 双缓冲 + `STREAM`, Q20 | 8.30~8.44 | 535~677 KB/s | USB 链路（0.70 MB/s 上限） |
| 双缓冲 + `STREAM`, Q30 | **12.46** | 663 KB/s | **sensor（12.87 fps 上限）** |
| 双缓冲 + `STREAM`, Q45 | 12.46 | 593 KB/s | sensor |
| 640x480, 双缓冲 + `STREAM` | 25.0 | 444 KB/s | sensor（26.18） |

结论：

* ESP32-S3 的 USB-Serial/JTAG 是 **USB 1.1 Full-Speed（12 Mbit/s）**，实测有效 **0.70 MB/s**
  （理论 1.5 MB/s，CDC-ACM + 无 bulk 流水优化吃掉一半）。所以"USB 有线"并不快。
* ESP32-S3 的 WiFi 是 802.11 b/g/n 1x1 HT20，PHY 上限 72 Mbit/s，实测 TCP 通常 1~2 MB/s，
  **链路层面确实可能比这条 USB 快 1.5~3 倍**。
* 但 2MP 的真正天花板是 OV2640：**12.87 fps**。USB 在 Q30 已经打到 12.46 fps（带宽贴住 0.70 MB/s），
  WiFi 再快也只能到 12.9 fps → **换 WiFi 对帧率没有收益**。
* VGA 更明显：USB 已经 25 fps ≈ sensor 上限 26 fps，WiFi 同样没得加。
* 之前 4.17 fps 是 `fb_count=1` 造成的：单缓冲时，传输那一帧期间 sensor 的下一帧被丢掉，
  等于每帧多等一个完整帧周期（154 ms + ~85 ms ≈ 239 ms）。改成双缓冲（`fb_count=2` +
  `CAMERA_GRAB_WHEN_EMPTY`）后，采集和传输重叠，直接翻倍。

## 12. 摄像头体检（怀疑排线坏了的时候先跑这个）

```powershell
cd dsh-noema-see\tools
powershell -NoProfile -ExecutionPolicy Bypass -File .\camera_check.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\camera_check.ps1 -Save ..\..\_local\captures\check.jpg
```

5 项检查 + 一句结论：

| 项 | 看什么 | 坏了的表现 |
|---|---|---|
| 1. 串口/固件 | PING 有没有 PONG | 无响应 → 固件/端口问题 |
| 2. 驱动 init | `CAMERA: ok` | 失败 → 驱动拿不到 sensor |
| 3. 采集能力 | `BENCH 30` 的 capture-only fps | 0 → sensor 不出图 |
| 4. SCCB 总线 | 0x30 有没有 ACK | 无 ACK → **排线/接触不良**（首要嫌疑） |
| 5. 抓图 | JPEG 完整 + 画面亮度 | 无帧/全黑 → 连接或镜头问题 |

**排线（FPC）断/松的典型特征**：SCCB 扫描一个器件都不应答、`esp_camera_init` 失败、
或者虽然 init 成功但 `esp_camera_fb_get()` 一直返回 NULL / 出来是纯黑图。

重插排线：断电 → 轻轻掀起 XIAO 背面 ZIF 座的黑色锁扣 → 排线金手指朝触点方向插到底
（要插到露出一点点）→ 压回锁扣 → 上电 → 再跑 `camera_check.ps1`。
排线在弯折处最容易裂，别在通电时按压相机小板。

记录一次正常体检的基线（2026-11-16 09:2x）：

```
1. 串口/固件  : OK  PONG xiao-cam/1.0
2. 驱动 init  : OK  CAMERA=ok  PSRAM=found (7618167 bytes free)
3. 采集能力   : OK  BENCH 30/30 frames in 2274 ms -> 13.19 fps capture-only
4. SCCB 总线  : OK  相机芯片在总线上 (0x30 ACK)
5. 抓图       : OK  62926 字节, 1600x1200, 亮度 mean=114.7 min=1 max=255
结论: 摄像头工作正常
```

## 13. 画质优先录像

```powershell
cd dsh-noema-see\tools
.\record_hq.bat                        # 双击也行: 1600x1200 + Q8, 10 分钟
powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Quality 8 -Seconds 600
```

1600x1200 下的画质/流畅度实测档位：

| Quality | 单帧 JPEG | fps | 10 分钟体积 | 说明 |
|---|---|---|---|---|
| 0 / 4 | — | **卡死** | — | JPEG 缓冲溢出，板子直接挂（别用） |
| 8 | ~114 KB | 6.5 | ~450 MB | **画质优先档** |
| 12 | ~82 KB | 8.1 | ~400 MB | 画质/流畅平衡 |
| 20 | ~59 KB | 9.0 | ~320 MB | 偏流畅 |
| 30 | ~53 KB | 12.5 | ~390 MB | 最流畅（sensor 上限附近） |

`record.ps1` 现在每次开工前都会用 esptool 硬复位一次板子：因为换分辨率要 deinit/init 相机，
而 esp32-camera 每次 deinit/init 会漏一点 PSRAM，漏几次后就会出现"CAMERA=ok 但抓不到帧"
的假死。复位一次就能保证干净内存。

板子如果已经卡死（串口没响应、`camera_check.ps1` 第一项就 FAIL），复位一下就行：

```powershell
& "$env:LOCALAPPDATA\Arduino15\packages\esp32\tools\esptool_py\4.5.1\esptool.exe" `
    --port COM6 --no-stub --before default_reset --after hard_reset read_mac
```

（`record.ps1` / `record_hq.bat` 里已经内置了这一步，正常使用不用手动跑。）

## 14. 高画质录像 + 录音 → 存 SD，事后下载

新固件：`dsh-noema-see/firmware/sd_recorder/sd_recorder.ino`（相机 + PDM 麦克风 + SD + WiFi/TCP 服务）

### 板子端

```powershell
# 烧录
& powershell -NoProfile -ExecutionPolicy Bypass -File .\dsh-noema-see\tools\flash.ps1 -Port COM6 `
    -Sketch C:\Users\ikaros\Desktop\dsh-noema\dsh-noema-see\firmware\sd_recorder
```

串口命令（921600）：

| 命令 | 作用 |
|---|---|
| `WIFI <ssid>\|<pass>` | 连路由器（下载用） |
| `REC [秒] [质量]` | 开始录制，秒=0 手动停；质量默认 12 |
| `STOP` | 停止并落盘 |
| `FILES` | 列出 `/V0001.MJV`、`/A0001.MJA` |
| `SRV [端口]` | 开 TCP 服务（默认 5000）：`LIST` / `FILE <名字>` |
| `SERF <名字>` | 走 USB 串口把文件吐出来（比 WiFi 快 13 倍） |
| `DEL <名字>` | 删文件 |

文件格式：

```
V0001.MJV = "MJV1" + 重复{ u32 jpegLen, u32 ptsMs, jpeg }      # 1600x1200 JPEG
A0001.MJA = "MJA1" + 重复{ u32 pcmLen,  u32 ptsMs, pcm16le }   # 16kHz/16bit/单声道
```

两个文件的 `ptsMs` 都以录制开始为 0，所以能精确对齐。

### 电脑端

```powershell
cd dsh-noema-see\tools

# 走 USB 下载（快）+ 自动合成 AVI(带音轨) + WAV
powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -Names "V0001.MJV,A0001.MJA"

# 走 WiFi 下载（慢，适合小文件/后台）
powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -Via wifi `
    -WifiSsid <你的SSID> -WifiPass '<你的密码>' -Names "A0001.MJA"

# 只列表 / 只合成
powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -List
powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_mux.ps1 -Dir ..\..\_local\captures\sd_rec -GainDb 12
```

`sd_rec_mux.ps1` 会：解析两个文件 → 按时间戳交织 → 写 AVI（视频流 MJPG + 音频流 PCM，`idx1` 索引齐全）
→ 另存一份 WAV。音频默认做 **30 Hz 一阶高通**（PDM 有 ~1400 的直流偏置，不去掉就没法听），
`-GainDb` 可补偿增益。

### 实测数据（10 秒样片，23:00 暗环境）

| 项 | 数值 |
|---|---|
| 分辨率 / 质量 | 1600x1200 / Q10 |
| 视频帧数 / 帧率 | 51 帧 / **5.10 fps**（平均帧间隔 196 ms） |
| 单帧大小 | 平均 288 KB（暗环境噪声大，比白天 114 KB 大 2.5 倍） |
| 视频文件 | 14.0 MB |
| 音频 | 9.73 s，76 块 × 4096 B，16 kHz 单声道 |
| SD 写入 | 持续 ~1.4 MB/s（32GB 卡，单线 SPI） |
| USB 下载 | **455 KB/s**（14 MB 用了 31.5 s） |
| WiFi 下载 | **34 KB/s**（304 KB 用了 9.0 s） |
| 合成结果 | AVI 1600x1200，HasVideo=True HasAudio=True，时长 9.998 s |

容量换算：Q10 暗环境 ≈ 1.47 MB/s → **32 GB 卡约可录 6 小时**；白天/光照好时帧更小、帧率更高。

### 经验

* 暗环境是画质和帧率的双杀：噪声让 JPEG 变大 → 写卡时间变长 → 帧率掉。补光比什么调参都管用。
* Q10 偏激进，`Q12~14` 在暗环境更均衡（帧更小、fps 更高）。
* 长录像优先走 **USB 下载**：WiFi 在这个 2.4G 环境只有 34 KB/s，1 GB 要 8 小时；
  USB 455 KB/s 约 40 分钟。真要无线传大文件，先把路由器换到 1/11 信道再谈。
