# 运行环境（交接）

## 已用版本

| 组件 | 版本 / 路径 |
|---|---|
| OS | Windows 10（`C:\Users\ikaros`） |
| Python | **3.11** `C:\Users\ikaros\AppData\Local\Programs\Python\Python311\python.exe` |
| OpenCV | `opencv-python-headless` **5.0.0.93** |
| NumPy | 2.4.6 |
| pyserial | 3.5 |
| imageio-ffmpeg | 0.8.1（自带 ffmpeg.exe，用来枚举摄像头格式） |
| 人脸模型 | `models/yunet.onnx`（YuNet 2023mar，232 KB） |
| 固件 | MicroPython **v1.29.0**（`RPI_PICO-20260824-v1.29.0.uf2`） |

⚠️ **Python 3.15 装不上 OpenCV**（没有 cp315 wheel），必须用 3.11。机器上还装了 3.10 / 3.8，也可以但没验证。

## 依赖安装（全新环境）

```powershell
$py="C:\Users\ikaros\AppData\Local\Programs\Python\Python311\python.exe"
$libs="<项目>\pylibs"
& $py -m pip install --no-cache-dir --target $libs opencv-python-headless pyserial imageio-ffmpeg
```

或者用已有的那套（上一会话的工作区里）：
`C:\Users\ikaros\Documents\deepseek-harness\default-workspace\camera-capture\pylibs`

脚本通过环境变量找它：

```powershell
$env:PYLIBS="C:\Users\ikaros\Documents\deepseek-harness\default-workspace\camera-capture\pylibs"
python scripts\stable_pano.py
```

不设 `PYLIBS` 时默认找 `input\see\pylibs`。

## 模型下载

```
https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx
```

## 串口

- Pico 是 **USB CDC**，设备管理器里显示为 `USB 串行设备 (COMx)`，**每次插拔编号会变**。
- v2 的 `pico_lib.Pico` 会**自动找** Pico：按 USB VID:PID `2E8A:0005` 排序探测，
  也可用环境变量 `PICO_PORT=COMx` 强制指定。旧脚本（align/explore/limit_scan2）仍写死
  `COM8`，运行前确认：
  ```powershell
  [System.IO.Ports.SerialPort]::GetPortNames()
  ```
- 摄像头与 Pico 同时插在电脑上，两者互不影响。
- v2 固件用 raw REPL 上载（不软重启），PWM 对象会被复用，所以**重传固件不会跳角**；
  只有冷启动才会回到 (90, 95)。上载失败时 `pico_lib` 会自动 `soft_reboot` 重试一次。

## DSH 插件（dsh-noema-see）

- 入口 `plugin/dsh-noema-see/index.mjs`（免构建 ESM）；硬件 daemon `plugin/dsh-noema-see/daemon/gimbald.py`。
- 标准包：`plugin/dsh-noema-see/package.json`（`dsh.bundle.patch`）+ `cordis.patch.yml`。
  安装/卸载（命令中的路径相对 `dsh-noema` 仓库根）：
  ```powershell
  dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/plugin/dsh-noema-see
  dsh plugin --profile web remove dsh-noema-see
  ```
  安装后 profile 的 `dependencies` 与 `dsh.profile.bundles` 都会出现 `dsh-noema-see`；
  `node_modules/dsh-noema-see` 是 Junction，daemon 路径经 realpath 解析到工作区。
- 日志：`%DSH_HOME%/logs/dsh-noema-see/{plugin,daemon}.jsonl` + `heartbeat.json`。
- 测试：
  ```powershell
  python plugin\dsh-noema-see\daemon\gimbald.py --selftest --log-dir .logs\see-selftest --camera 0
  node plugin\dsh-noema-see\test\lease.mjs
  node plugin\dsh-noema-see\test\mock-apply.mjs
  node plugin\dsh-noema-see\test\integration.mjs   # 必须在宿主级运行
  ```
  `integration.mjs` 会 spawn gimbald；在 DSH 沙箱内 Node 的 `stdio:'pipe'` spawn 会被
  `EPERM` 拒绝（与 mcp-client 文档描述一致），这是沙箱边界不是插件 bug。

## 权限 / 环境坑（上一会话踩过的）

- `Get-PnpDevice`、`Get-Volume`、`Get-CimInstance Win32_*` 在这台机器的沙箱里**拒绝访问**；
  用 `pnputil /enum-devices`、`[System.IO.DriveInfo]::GetDrives()` 代替。
- 无头 Edge 渲染 PDF/PNG 需要**命名管道权限**，沙箱下会 `mojo platform_channel` 失败。
- 用 PowerShell 的 `Get-Content`/`Set-Content` 处理带中文的 UTF-8 文件会**乱码**，
  改动一律用 Python 或编辑器，别用 PowerShell 管道替换。
