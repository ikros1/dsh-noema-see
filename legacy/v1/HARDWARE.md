# 硬件交接 · RP2040 双轴云台 + USB 摄像头

> **存档说明**：本文件是 v1（RP2040 + Python daemon）时代的硬件档案，里面的 `input/see/`、
> `plugin/dsh-noema-see/` 等路径已经不存在；现行文档见 [../../README.md](../../README.md)。


> `dsh-noema-see` 的硬件本体档案：接线、固件、机械极限、标定脚本与实测数据。
> 器官契约在 [器官契约](../../README.md)，插件实现在 [`dsh-plugin/`](../../dsh-plugin/README.md)。
> 最后更新：2026-11-15

---

## 1. 硬件与接线（已跑通）

| 项目 | 现状 |
|---|---|
| 主控 | Raspberry Pi Pico (RP2040)，已刷 **MicroPython v1.29.0**（原本是 BOOTSEL 空片） |
| 串口 | USB CDC，Windows 下为 **COM8**（插拔后会变） |
| 水平舵机 | 信号 → **GP3**（PWM 切片 1B），50 Hz |
| 俯仰舵机 | 信号 → **GP4**（PWM 切片 2A），50 Hz |
| 舵机电源 | 接 Pico 的 **VBUS**（USB 5V 直连，无保护）⚠️ |
| 地 | 与 Pico 共地 |
| 摄像头 | UVC「HD camera」`USB\VID_349C&PID_2317`，**1280×720 max，仅 YUY2** |

⚠️ **已知风险**：两个 MG90S 同时动作时峰值可达 1.4 A，PC 的 USB 口只有 500–900 mA。
实测空载慢速运动 1 小时未掉线，但**堵转或大角度猛甩会导致 Pico 掉线重连**。
正式使用建议换成独立 5V 2A 供电（GND 共地），或加 1000 µF + 限流。

---

## 2. 摄像头特性（实测，非标称）

| 模式 | 实测帧率 |
|---|---|
| 1280×720 YUY2 | **7.7–8.0 fps**（标称 25，实为带宽受限） |
| 640×480 YUY2 | **25 fps** |

- 无 MJPG、无 1080p、无 Still Image 引脚 → **没有独立拍照模式**，只能抓视频帧。
- 曝光/增益不可通过 DirectShow 调整（`CAP_PROP_EXPOSURE` 恒返回 −1），只能调亮度/对比度/饱和度。
- 链路总带宽约 15 MB/s，分辨率与帧率此消彼长。

---

## 3. 图像朝向（重要）

装到支架上后画面**旋转了 90°**，需要 `cv2.ROTATE_90_CLOCKWISE` 才是正的。
判定方法：四个方向分别跑 YuNet，只有 90CW 能检出人脸（其余为 0），置信度 0.93。

另外还有约 **20° 的横滚**（天花板线是斜的），属于支架装配歪，尚未在软件里补偿。
建议先垫平支架；若要用软件补，需裁边。

---

## 4. 固件（`firmware/pico_fw.py`）— v2 非阻塞

v2（2026-11-15）把阻塞的 `goto` 换成 **状态机 + 20 ms 定时器**：

```
Timer(20 ms) → 每轴独立梯形速度：amax 加速 → vmax 匀速 → amax 减速
goto() 只写目标、立即返回；运动途中可随时改目标，速度连续、不跳变
```

- 控制律：`vcap = -a·dt + sqrt((a·dt)² + 2a·|err|)`，再线性插值速度、梯形积分
  `pos += (v_old+v_new)/2·dt`；末端 `|err|<0.06°` 且 `v<2°/s` 时吸附到位。
- **轴独立**：两轴各走各的梯形，总时长 = max(T_pan, T_tilt)。v1 是按最大距离归一化
  同时到位，跟踪环需要单轴独立响应，所以改了。
- 上载时**复用旧 PWM 对象并读回占空比**（新建 PWM 会把占空比清零），所以重传固件
  不跳变；只有冷启动才回到默认 (90, 95)。
- 软限位、速度、俯仰取反、20 ms 轨迹（750 点 = 15 s）都在固件里。

API（`firmware/pico_lib.py` 封装，串口自动按 USB VID:PID `2E8A:0005` 找）：

| 调用 | 说明 |
|---|---|
| `goto(pan, tilt, vmax=45, amax=140)` | 非阻塞，返回连续梯形估算的 T |
| `wait_done(ms=15000)` | 阻塞到两轴停稳，返回耗时（ms） |
| `cur()` / `status()` | 当前角 / `(cp,ct,tp,tt,vp,vt,moving)` |
| `set_limits` / `set_speed` / `set_invert` / `stop` | |
| `trace()` | 取回 20 ms 轨迹 `(t_ms, pan, tilt, tgt_pan, tgt_tilt)` |
| `soft_reboot()` | 清掉所有全局/定时器（上载失败时自动重试一次） |

**俯仰约定已翻正**：API 里 tilt 越大越**向上**（固件内部做 `180 − 物理角` 映射）。
平视 ≈ **35**，看天花板 ≈ 90–110，向下 ≈ 20。旧的 `145 = 平视` 全部作废，`stable_pano.py`
已改。`align.py` / `explore.py` 仍直接写物理角（它们会先 `_tm.deinit()` 停掉固件定时器）。

实测见第 11 节：理论/模型/实测 T 差 <3%，末端过冲 0，停稳后无残余抖动。

---

## 5. 机械极限（实测）

用「每走 3° 抓一帧、算图像差分」的方法逼近机械挡块：

| 方向 | 实测无卡滞可达 | 判据 |
|---|---|---|
| pan 左 | 35°（继续到 31° 仍正常） | 差分 >11，噪声底 ~2.5 |
| pan 右 | 160°（继续到 165° 仍正常） | 同上 |
| tilt 下 | 31° | 同上 |
| tilt 上 | 156° | 同上 |

**注意**：第一次扫描其实撞的是软件限位（5/175），不是机械限位——图像不动是被夹住的。
放宽到 0–180° 重扫才得到上表。

安全限位已写入固件：**pan 12–168 / tilt 22–158**。

**俯仰方向**：物理角数值越大越往下（tilt 90–110 拍天花板，145 才是平视）。
v2 固件已在 API 层取反，**API 里数值越大越向上**（API = 180 − 物理），所以
平视写 **35**。上表是物理角，不要直接当 API 用。

---

## 6. 取图流程（已优化，消除伪影）

上一版全景有鬼影，原因有二：没等平台真正停稳、以及帧平均对瞬态扰动不免疫。

现在的流程（`scripts/stable_pano.py`）：

1. `goto()` 到位；
2. **自适应稳定判据**：先测噪声底（实测 1.62），阈值取 `max(1.8, 1.6×噪声)` = 2.59，
   连续 3 帧差分低于阈值才认为停稳（实测判定耗时 1.25 / 2.50 / 2.12 s）；
3. 取 15 帧，先算中值参考帧，**剔除偏离中值 >6 的帧**，再对余下帧做**逐像素中值合成**
   （中值对移动物体的鬼影天然免疫）；
4. 轻量增强：CLAHE(1.6) + bilateral，不再用会糊边的 NLM。

结果：`data/panorama_stable.png`（8 个方位，每格标注 pan 值与稳定耗时）。

---

## 7. 已完成的能力

| 能力 | 脚本 | 结果 |
|---|---|---|
| 摄像头枚举与抓帧 | `scripts/capture.py` | 1280×720，平均亮度 ~100 |
| 四方向转正判定 | `scripts/rotate_probe.py` | 90CW |
| 巡航找人 | `scripts/explore.py` | 15 个位置，pan=65/tilt=120 命中，置信度 0.93 |
| 闭环对准人脸 | `scripts/align.py` | 现场标定增益 pan +7.05 px/°、tilt −10.19 px/°；终值偏差 (−30,−1) px |
| 机械限位扫描 | `scripts/limit_scan2.py` | 见第 5 节 |
| 稳定全景 | `scripts/stable_pano.py` | 见第 6 节 |
| **非阻塞固件 + 阶跃响应标定** | `scripts/step_response.py` | 见第 11 节 |

---

## 8. 文件索引

```
input/see/                     ← 硬件本体（rig root；daemon 经 NOEMA_SEE_ROOT 找到它）
├─ README.md                   ← 器官契约（看什么、边界、工具语义）
├─ HARDWARE.md                 ← 本文件（接线 / 固件 / 限位 / 标定）
├─ DESIGN.md                   ← 插件设计文档（启动/发现/失活/日志）
├─ env.md                      ← 运行环境（Python/依赖/路径）
├─ firmware/
│  ├─ pico_fw.py               ← v2 非阻塞固件（20 ms 定时器 + 轨迹记录）
│  ├─ pico_lib.py              ← PC 端串口封装（自动找口 / goto / trace / soft_reboot）
│  └─ sim_trapezoid.py         ← 同一控制律的离线仿真（对照理论 T）
├─ models/yunet.onnx           ← YuNet 2023mar 人脸模型
├─ scripts/
│  ├─ capture.py               ← 单帧抓取（最简）
│  ├─ stable_pano.py           ← 稳定判据 + 中值合成全景（推荐取图流程）
│  ├─ explore.py               ← 巡航 + YuNet 找人（物理角，直写 PWM）
│  ├─ align.py                 ← 人脸闭环对准（物理角，直写 PWM）
│  ├─ limit_scan2.py           ← 机械限位扫描
│  ├─ rotate_probe.py          ← 四方向转正对照图
│  ├─ step_response.py         ← 阶跃响应 + 相机光学验证（第 11 节）
│  ├─ hold_drift.py            ← 12 s 保持漂移测试
│  ├─ deadband_probe.py        ← 机械死区/回差测试（2° 不动、3° 才动）
│  └─ plot_util.py             ← 无 matplotlib 的 OpenCV 画图工具
└─ (data/ 未迁移：全景/阶跃图留在旧工程 C:\Users\ikaros\Desktop\dsh-see\data)

plugin/dsh-noema-see/          ← DSH Host 插件（免构建 ESM + Python daemon）
├─ index.mjs                   ← 单例/租约/5 个工具/daemon 客户端/日志
├─ daemon/gimbald.py           ← 设备发现/重连/相机/稳定/YuNet/NDJSON
└─ test/                       ← mock/lease/integration 测试
```

---

## 9. 下一步（按优先级）

1. ~~固件改非阻塞~~ ✅ v2 已完成（第 4 节）。
2. ~~俯仰方向翻转~~ ✅ 已完成（API 越大越向上，平视 35）。
3. **PD 连续跟随（下一步）**：10 Hz 抓帧 → YuNet 人脸偏差 → PD 输出目标角 →
   `goto()`，不再 `wait_done()`。死区建议 **14 px（3% × 480 宽）**，但注意实测机械
   死区约 **2.5°**（见第 11 节），所以 PD 输出的最小有效步长要 ≥3°，否则舵机不动、
   积分项会积累后突然跳。建议 P 为主 + 小 I（或只在死区外积分）。
4. **20° 横滚补偿**：优先垫平支架；不行再加固定旋转 + 裁边（会损失约 17% 视野）。
5. **供电改造**：独立 5V 2A，避免 VBUS 过流掉线。
6. **暗光优化**：多帧中值已经能压噪；若要更亮可考虑补光，或换带 MJPG 的相机。

---

## 10. 常用命令

```bash
# 依赖（本模块的 pylibs；daemon 也认 PYLIBS 环境变量）
pip install --target <dir> opencv-python-headless pyserial imageio-ffmpeg
# 人脸模型
curl -L -o yunet.onnx https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx

# 跑一次稳定全景
python scripts/stable_pano.py
```

Python 3.11（3.15 装不上 OpenCV 的 cp315 wheel）。

跑阶跃响应标定（会动云台，注意留出空间）：

```bash
python scripts/step_response.py
# 输出 data/out/steps/summary.csv、每个用例的 PNG + trace/opt CSV
```

---

## 11. v2 阶跃响应实测（2026-11-15）

**测法**：Pico 内部 20 ms 轨迹（`trace()`）记录**命令实际执行**；相机装在云台上，
用帧间相位相关取**物理位移**，把累积位移对轨迹做拟合（只拟合时间延迟 + px/° 增益，
形状完全来自轨迹），残差 = 物理运动偏离命令的比例。

| 动作 | 理论 T | 模型 T | 实测 T（轨迹） | 光学拟合残差 | 过冲 |
|---|---|---|---|---|---|
| pan 50° v45 a140 | 1.433 s | 1.420 s | 1.400 s | 2.2 % | 0 |
| tilt 30° v45 a140 | 0.988 s | 0.980 s | 0.960 s | 1.3 % | 0 |
| pan50+tilt30 同时 | 1.433 s | 1.420 s | 1.400 s | 2.4 % | 0 |
| pan 80° v25 a80 | 3.513 s | 3.500 s | 3.480 s | 1.3 % | 0 |
| 中途改目标 0→70 | — | — | 1.180 s | 2.5 % | 0 |
| pan 2° | 0.239 s | 0.240 s | 0.220 s | 无法测 | 0 |
| pan 3° | 0.293 s | 0.300 s | 0.280 s | 5.8 % | 0.012° |

- 实测 T 从“轨迹里目标改变的那一拍”量到“位置到位的那一拍”；20 ms 采样最多少算一拍
  （0.02 s），所以实测普遍比理论低 1–3 %；模型与实测差 ≤2 %（轨迹起点最多晚一拍）。
- 停稳后（最后 0.5 s）帧间位移 ≤0.04–0.20 px，静止噪声 0.12 px → **没有残余抖动**；
  轨迹里到位后位置逐拍完全不变。
- 保持测试（`scripts/hold_drift.py`，12 s）：水平位姿净漂移 0.18 px、逐帧最大 0.07 px；
  抬头位姿（API 65）净漂移约 2 px/12 s（≈0.36°）——指令轨迹完全不变，属机械负重下垂，
  PD 需要慢积分吸收，不是控制抖动。
- 中途改目标：位置曲线连续、速度不过零跳变；目标从 90 改 70 后无过冲。若新目标落在
  刹车距离（v²/2a = 45²/280 ≈ 7.2°）以内，会有相应过冲再回位——这是加速度上限决定
  的物理结果，PD 目标连续变化时不会遇到。

**意外发现——机械死区约 2.5°**：pan 走 2° 时画面完全不动（帧间位移 <0.1 px），
3° 才有 7.9 px。原因是 MG90S 死区 + 齿轮回差。这对 PD 很关键：

- 死区设 14 px（3% × 480 宽）≈ 2.8°（按 ~5 px/°），正好压在机械死区上；
- PD 输出的修正量长期 <2.5° 时舵机不动；若加 I 项必须限幅或在死区内清零，否则会
  积累到突然一跳。

**光学的两个坑**（已写进工具）：

- 快速运动时滚动快门把画面“剪切”，帧间相位相关会偶发错误位移（低 resp），所以运动
  窗口用全局位移而不是帧差（房间里有活人，帧差噪声 2.6–4.1）；累积位移对噪声不敏感。
- 相机 DSHOW 管道有 0.1–0.2 s 延迟（拟合 latency 0.08–0.18 s），光学时间轴和串口
  时间轴不能直接对齐，只能拟合。

---

## 12. DSH 插件（dsh-noema-see）

把云台 + 相机作为 **DSH Host 原生插件**挂进 web profile。设计与启动/失活/日志细节见
[DESIGN.md](DESIGN.md)。

| 项 | 值 |
|---|---|
| 插件包 | [`dsh-plugin/`](../../dsh-plugin/README.md)（`package.json` + `cordis.patch.yml` + `index.mjs`） |
| 安装 | `dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/plugin/dsh-noema-see` |
| 挂载 | 包内 `dsh.bundle.patch` → profile 的 `dsh.profile.bundles`；不再是手工 insert |
| 硬件 daemon | `plugin/dsh-noema-see/daemon/gimbald.py`（NDJSON v1，唯一相机/串口 owner） |
| 本体路径 | `rigRoot` 默认 `input/see`（插件位置推导）；daemon 读 `NOEMA_SEE_ROOT` 找 firmware/models |
| 单例 | Host 作用域 `ctx.provide('see')`；租约 TTL + 心跳 + `stop` 旁路 |
| 工具 | `see_status` / `see_observe` / `see_look` / `see_capture` / `see_stop` |
| 日志 | `%DSH_HOME%/logs/dsh-noema-see/plugin.jsonl`、`daemon.jsonl`、`heartbeat.json` |
| 卸载 | `dsh plugin --profile web remove dsh-noema-see` |

安装后 profile `dependencies` 出现 `dsh-noema-see: link:…`，插件的「已安装插件」列表会出现；
`node_modules/dsh-noema-see` 是指向工作区的 Junction，daemon 经 realpath 仍能找到
`daemon/gimbald.py`，经 `NOEMA_SEE_ROOT` 找到 `input/see/models`、`input/see/firmware`。
`--dump-config` 中 `id: dsh-noema-see` 恰好一条。
列表简介来自包 manifest 的 `description`，所以 `exports` 必须导出 `./package.json`；
中文简介在 `locale/zh.json`，`exports` 还要导出 `./locale/*`。

已实测：daemon `--selftest`、Node integration、lease contract、DSH 会话内实调
（status/observe/look/capture，含 JPEG 附件）。冷启动约 1.7 s 到 hello；含 Pico 上载的
首个 `look` 约 1.9 s。

**HMR 注意**：只有组合后的配置**实际变化**才重载；只改注释不触发。改 `index.mjs` 源码
不会自动重载（`hmr.root` 为空，且 Node 的 ESM 缓存会复用旧模块）——改源码后请重启 Host。

**尚未实现**：`see_look_at` / `see_track` / `see_scan`（下一步）、720p 取图、
空闲关相机/daemon 退出、Pico/相机拔插实测、多 Host 的 OS 级单例锁。
