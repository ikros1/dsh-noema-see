# legacy · 旧版本存档（不要用）

这里放的是**已经退役**的实现，只为"当时到底怎么做的"留一份证据。**没有任何代码从这里加载。**

```text
legacy/v1/            RP2040 + USB 摄像头 + Python daemon 那一代（2026-11 之前）
├── DESIGN.md         当时的插件设计：启动、发现、失活、日志
├── HARDWARE.md       当时的接线、固件、机械极限、阶跃响应实测
├── env.md            当时的 Python / OpenCV / 串口环境
├── firmware/         RP2040 固件（pico_fw.py / pico_lib.py / sim_trapezoid.py）
├── scripts/          当时的标定与探针脚本（步进响应、死区、稳定全景…）
├── models/           YuNet 人脸检测模型（ONNX）
└── plugin/           当时的 daemon（gimbald.py）与它的三个测试
```

为什么留着而不是删掉：

- HARDWARE.md 里的机械极限、阶跃响应、死区数据是**真测出来的**，换硬件前还有参考价值；
- 如果哪天要回到"本机 USB 相机"的方案，`gimbald.py` 是唯一一份能跑的旧实现。

为什么不能照它写新代码：

- v1 的位姿是 `pan/tilt`，v2 对外只有 `pitch/yaw`，两套轴语义混着看一定会错；
- v1 的 daemon 独占串口与相机，v2 由板子自己的 HTTP 服务负责，架构不同；
- 文档里的路径（`input/see/`、`plugin/dsh-noema-see/`）已经不存在。

现行契约看 [`../README.md`](../README.md)，现行实现在 [`../dsh-plugin/`](../dsh-plugin/README.md)，
板子与固件看 [`../docs/`](../docs/)。
