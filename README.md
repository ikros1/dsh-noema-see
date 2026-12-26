# dsh-noema-see · 眼睛

> 器官名：看。
> 第一个真传感器：XIAO ESP32S3 Sense + OV2640 + PCA9685 双轴云台。
> 契约在这里；实现是 [`dsh-plugin/`](dsh-plugin/README.md)；板端 API 在 [docs/http-api.md](docs/http-api.md)。

## 它是什么

一只**可以转的头**，不是一台相机。相机只会给你它正对着的东西；云台让"看哪儿"变成可以被要求、
被记录、被算代价的动作。

整条链路都在板子上：相机、舵机、麦克风、SD 卡由 ESP32S3 自己驱动，自己跑 HTTP 服务。
DSH 侧只有一个插件，用 `fetch` 对局域网发请求——没有 Python、没有串口协议、没有本机相机占用。

## 长什么样

打印件 + 两颗 9g 舵机（MG90S）+ 两颗轴承 + XIAO ESP32S3 Sense 装起来的样机：

| 相机面 | 侧面 | 背面 |
|---|---|---|
| ![相机面](docs/show_1.jpg) | ![侧面](docs/show_2.jpg) | ![背面](docs/show_3.jpg) |

![CAD 爆炸图](docs/show.jpg)

*上图：CAD 爆炸图，零件沿转轴分开摆放；三张实拍是同一套结构的装配过程。*

## 3D 打印件（stl/）

`stl/` 里是这套云台的 7 个打印件，文件名为 `云台摄像头1..7.stl`（二进制 STL，单位 mm；编号不按功能命名，用途见下表）。
外形是从 STL 包围盒量的，四舍五入到 0.1 mm：

| 文件 | 零件 | 外形（mm） | 特征 |
|---|---|---|---|
| `云台摄像头1.stl` | 俯仰转筒（相机筒） | Ø46.9 × 20.0 | 一侧 Ø37 轴承座，中央过线槽 |
| `云台摄像头2.stl` | 俯仰支架 | 27.3 × 49.2 × 33.6 | Ø25 轴颈 + 舵机位 |
| `云台摄像头3.stl` | XIAO 托架 | 21.4 × 24.5 × 13.0 | U 形 |
| `云台摄像头4.stl` | 相机面板 | 21.7 × 25.0 × 11.9 | 方窗 |
| `云台摄像头5.stl` | 偏航转台 | Ø25.0 × 22.9 | 中心孔 + 侧槽 |
| `云台摄像头6.stl` | 底座壳 | 70.0 × 70.0 × 46.6 | 顶部转台孔、侧面开口 |
| `云台摄像头7.stl` | 底座侧盖 | 54.8 × 37.6 × 2.0 | 平板 |

只含打印件：两颗舵机、两颗轴承、XIAO ESP32S3 Sense + OV2640、PCA9685、线材与紧固件都要另外准备（型号、数量与采购链接见 [docs/bom.md](docs/bom.md)）。
没有随附打印参数或装配说明，装配对照上面的爆炸图与实拍；要改结构请从 CAD 源文件重新导出。

## 零件清单（BOM）

整机的电子/机电件、数量、购买链接和规格截图在 [docs/bom.md](docs/bom.md)。要点：

- 主控 **XIAO ESP32S3 Sense** ×1，舵机驱动 **PCA9685** ×1，舵机 **MG90S** ×2；
- 轴承 **61805-ZZ** ×2（俯仰、偏航各一颗；截图这一单是 1 个）；
- 电池 **102025 500 mAh** ×1，**2 A 5 V 充放模块** ×1，**2006 5V 风扇** ×1，散热片 5 个/包；
- microSD、线材、紧固件、电源/舵机线和 7 个打印件（STL）都不在这 7 个采购链接里，详见 BOM 的「结构件、存储与线材」。

## 三条规矩

1. **取帧只有 `see_capture`**：它让板子拍一帧**写到 SD 卡**并返回文件路径。
2. **取回只有 `see_files(download=…)`**：任何模式都不自动回传。
3. **轴只有 `pitch` / `yaw`**（板端物理通道就叫 ch0/ch1，参数同名，没有 pan/tilt 别名）。

这样"这张图是哪一帧/新不新鲜"就不再是一个问题：板端每次拍摄都**先删旧文件再写新文件**，
临时文件名写死，你下载到的必然是最后一次拍摄的结果。

## 工具（10 个）

| 动作 | 工具 | 动硬件吗 | 得到什么 |
|---|---|---|---|
| 拍一张 | `see_capture` | 动（独占） | 文件路径 + 字节数 + 姿态（图在板子上） |
| 转过去 | `see_look` | 动（独占） | 到位姿态 + 残差 |
| 扫九宫格 | `see_scan` | 动（独占） | 9 个固定文件名，扫完回平视（实测 16.7 s） |
| 录像 | `see_record` | 动（独占） | MJV+MJA 文件路径 |
| 录音 | `see_audio` | 动（独占） | WAV 文件路径 |
| 转 AVI | `see_transcode` | 动（独占） | 板端把 .mjv 封成能直接播的 AVI |
| 取回/列目录 | `see_files` | 不动 | 文件列表；给了 `download=` 才下载 |
| 看状态 | `see_status` | 不动 | 固件/姿态/限位/预设/硬件/是否在写卡 |
| 切传感器 | `see_sensor` | 不动 | `auto` / `lowlight` |
| 急停 | `see_stop` | 旁路 | 中止当前任务 |

画质只有三档预设：`high` / `normal` / `fast`。没有别的画质参数。

> 不想用工具、想手动点按钮？浏览器开 `http://192.168.1.201/` —— 固件内嵌了控制台
> （状态/滑块/拍照/九宫格/录像/文件管理），不依赖外网。

## 延迟（先说清楚，避免误判）

板端 HTTP 实测 **~55~60 KB/s**（本机 2.4 GHz 信道拥挤时的值；同类固件在干净信道上 200~390 KB/s），每请求另有 **~0.6 s** 固定开销。所以一次 `see_capture`
在明亮处 0.4~2 s、暗光下 5~8 s（单帧 330~360 KB），下载还要再花一次传输时间。
**慢不等于失败**，内部已按板端 `409 wait_for_write` 与超时做等待重试。
要快就用 `quality="fast"`（640×480，约 11 KB）或给目标补光。

## 精度：没有编码器

这套舵机没有反馈，死区约 2–3°（这个范围内可能完全不动），返回的角度是**指令角**，
实际机械角可能差几度到十几度。所以"按数字找东西"不可靠，**按图找才可靠**：
`see_capture` + `see_files` 看图，别按角度推断。细节见 [dsh-plugin/README.md](dsh-plugin/README.md) §7。

## 存储

| 目录 | 内容 | 生命周期 |
|---|---|---|
| `/TMP` | `frame.jpg`、`scan1..9.jpg`、`video.mjv/.mja`、`audio.wav` | 文件名写死、同名覆盖、**每次开机清空** |
| `/PERM` | 调用方给名字的文件 | 永不自动删除 |

要留档就 `permanent=true` + `name=`。开机清 `/TMP` 是破坏性的：重启前没下载走的临时素材会丢。

## 开机行为

| 项目 | 行为 |
|---|---|
| 姿态 | 平滑走到标定的平视位（`pitch 31.0 / yaw 101.2`），先 pitch 后 yaw |
| 扫描 | **不自动扫描**；要房间预览必须 `see_scan()` |
| SD | 清空 `/TMP`，`/PERM` 不动 |
| 网络 | WiFi 掉线 15 s 自动重连；连不上切 AP `GIMBAL-CFG / 12345678` |

## 边界

- **不做判断**：不回答"这个人是谁""值不值得看"。出图、给姿态；含义交给模型。
- **不裁剪**：只在下载 jpg 时按 `image.rotation` 摆正一次，不改别的像素。
- **不排队装死**：等不到租约就返回 `GIMBAL_BUSY` + 持有者。
- **stop 永远可用**：不检查持有者、不排队。
- **独占即责任**：租约带 TTL，插件一死就释放。
- **板子不在线是常态**：`DEVICE_OFFLINE` 是正常返回值，`see_status` 仍能读出 `lastError`。

## 怎么算做对了

1. 连续两次 `see_capture`，`/TMP/frame.jpg` 被覆盖，下载到的就是第二次那张。
2. `see_scan()` 之后 `/TMP` 里正好 9 个固定名文件，且云台回到平视。
3. 两个会话同时 `see_look`，第二个拿到 `GIMBAL_BUSY`。
4. 录像进行中去下载，会等到写完再下（不报失败）。
5. 重启后 `/TMP` 空、`/PERM` 还在。
6. 侧装 90° 时下载的 jpg 是正的（`image.rotation: 90`）。

## 安装

```powershell
dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/dsh-noema-see/dsh-plugin
# 宿主启动时才 import 一次：改完插件必须重启宿主
```

配置项（`dsh-plugin/cordis.patch.yml` 是这台机器的真值；下表是默认值）：

| 字段 | 默认 | 说明 |
|---|---|---|
| `baseUrl` | `http://192.168.1.201` | 板子地址 |
| `limits` | `pitch 10–170 / yaw 25–155` | 插件侧软限位，与板端一致 |
| `motion` | `vmax 85 / amax 180` | 板端默认 85°/s；只有显式给 speed 才下发 |
| `capture.quality` | `normal` | 默认画质预设 |
| `download` | `{chunkBytes:262144, writeWaitMs:60000, totalTimeoutMs:900000}` | 分段下载与等写卡预算 |
| `image` | `{rotation:90, quality:80}` | 侧装摆正 |
| `mediaDir` | `~/Downloads` | `see_files` 下载目录 |
| `logDir` | `<DSH_HOME>/logs/dsh-noema-see` | JSONL 日志 |

## 子工程里有什么

```text
dsh-noema-see/
├── README.md          ← 你在这里：器官契约
├── dsh-plugin/        ← 可安装插件包（Host 半边，纯 ESM）
├── firmware/          ← Arduino 固件；gimbal_api 是现役（2.0）
├── tools/             ← PowerShell 辅助脚本（串口时代抓图/录像/合成 AVI）
├── docs/              ← 板端 API、硬件实测、接线方案、WiFi 报告、实拍与爆炸图、BOM
├── stl/               ← 7 个打印件：底座、转台、俯仰筒、相机面板、托架
└── legacy/            ← v1（RP2040 + Python daemon），只读存档
```

`firmware/` 里只有 `gimbal_api` 是现役（HTTP 服务，插件连的就是它）；其余 sketch 是硬件自检与串口时代遗留。

## 验证

```powershell
cd dsh-noema-see
node dsh-plugin/test/check.mjs              # 10 个工具全量功能检查（18 项）
node dsh-plugin/test/soak.mjs --minutes 10  # 长时间压力（可选）
node dsh-plugin/test/check.mjs --readonly   # 只读
```

最近一次（2026-11-23，`gimbal-api/2.0` / 插件 3.0.0）：功能 **17/17**、10 分钟 soak **8/8**。

> 插件是 Host 侧模块、宿主只 `import` 一次，改完必须重启宿主；
> `see_status` 第一行的 `plugin: dsh-noema-see/3.0.0 (run xxxxxxxx)` 就是凭据。

## 还没做的

- **常驻采样**：还没有 `dsh-noema-input/sensors/see.mjs` 周期性地"看一眼、变了才说"。
- **身份**：只有像素，没有"是谁"。
- **闭环校准**：无编码器，移动后仍需取图确认。
- **偶发重启**：2.0 精简后本轮测试未复现；再出现看串口日志。

## 媒体格式

- JPEG / WAV 是标准格式，下载即可看/听。
- `.mjv`（视频）和 `.mja`（音轨）是板端自己写的**裸记录流**，需要转换：
  `node tools/mjv2avi.mjs video.mjv` → 得到能直接播的 AVI。
- 字节级格式说明与全部选项见 [docs/media-formats.md](docs/media-formats.md)。

## 相关

- [dsh-plugin/README.md](dsh-plugin/README.md) — 插件：工具语义、存储、延迟、测试
- [docs/http-api.md](docs/http-api.md) — 板端 API 2.0（端点、九宫格坐标、409 语义、安全上限）
- [docs/board.md](docs/board.md) — 板子实测：串口协议、帧率、画质档位
- [docs/cable-plan.md](docs/cable-plan.md) — 云台与舵机接线方案
- [docs/bom.md](docs/bom.md) — 零件清单（BOM）：主控、舵机、轴承、电池/电源、风扇、散热片与购买链接
- [docs/wifi-report.md](docs/wifi-report.md) — WiFi 吞吐实测
- [docs/show_1.jpg](docs/show_1.jpg) / [show_2.jpg](docs/show_2.jpg) / [show_3.jpg](docs/show_3.jpg) — 样机实拍（相机面 / 侧面 / 背面）
- [docs/show.jpg](docs/show.jpg) — CAD 爆炸图；[stl/](stl/) — 全部 7 个打印件（见上文「长什么样」「3D 打印件」）
