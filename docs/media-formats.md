# 板端媒体格式与解码

板子通过 `/download` 给你的是**裸数据**，没有常见容器。这里写清楚每个字节，以及怎么变成能播的文件。

## 1. 概览：SD 卡上有什么

| 文件 | 内容 | 能不能直接播 |
|---|---|---|
| `/TMP/frame.jpg`、`/TMP/scan1..9.jpg`、`/PERM/*.jpg` | 单帧 JPEG（1600×1200 或 640×480） | ✅ 直接双击 |
| `/TMP/audio.wav`、`/PERM/*.wav` | **标准 WAV**（RIFF，16 kHz 单声道 16 bit） | ✅ 直接双击 |
| `/TMP/video.mjv`、`/PERM/*.mjv` | 视频：定长记录流的 MJPEG | ❌ 需要解码 → AVI |
| `/TMP/video.mja`、`/PERM/*.mja` | 音轨：同结构的裸 PCM | ❌ 需要解码 |

> 图片和录音都是标准格式，不需要任何工具——**只有 `.mjv`/`.mja` 需要解**。

## 2. `.mjv` 格式（MJPEG 记录流）

```
偏移  长度  含义
0     4     magic "MJV1"（ASCII）
4     4     u32 小端 = 本帧 JPEG 字节数 N
8     4     u32 小端 = 时间戳（毫秒，从录制开始算）
12    N     第 1 帧 JPEG 原始数据（FF D8 ... FF D9）
...         紧接着下一帧的 8 字节头 + 数据，直到文件结束
```

伪代码：

```text
off = 4
while off + 8 <= len:
    n   = u32le(buf, off)
    pts = u32le(buf, off+4)
    jpg = buf[off+8 : off+8+n]
    off += 8 + n
```

没有帧率字段——**真实帧率要自己算**：`帧数 ÷ (最后一帧 pts − 第一帧 pts)`。
实测序列：`fast`(640×480) 约 25 fps，`normal`/`high`(1600×1200) 约 12~18 fps（随光照变，暗光掉帧）。

## 3. `.mja` 格式（同结构的音频记录流）

```
偏移  长度  含义
0     4     magic "MJA1"
4     4     u32 小端 = 本块 PCM 字节数（固定 4096）
8     4     u32 小端 = 时间戳（毫秒）
12    4096  PCM 原始数据：s16 little-endian，单声道，16000 Hz
...         重复
```

- 4096 字节 = 2048 样本 = **128 ms** 一块
- `pts` 按"已写出的样本数 ÷ 16"推算，所以整条音轨严格等间距
- 时间戳与视频的 `pts` **同一时基**（都从录制开始算毫秒），所以按 pts 交错即可同步

## 4. 一条命令转换（PC 或板端）

**板端也能转**（不用先把几十 MB 拉回电脑）：

```bash
curl "http://192.168.1.201/transcode"              # -> /TMP/video.avi
curl "http://192.168.1.201/transcode?save=1&name=x" # -> /PERM/x.avi
```

转码期间 `state=transcoding`、`writing=true`，下载会被挡到写完。实测 640×480 约 5 s、
1600×1200 约 8 s，输出与源记录逐字节一致（无损重打包——板子不解码 JPEG，所以也**不能旋转**）。

**PC 端**（本项目自带、零依赖）：

```powershell
cd dsh-noema-see
node tools/mjv2avi.mjs video.mjv
```

输出 `video.avi`（MJPEG + PCM），VLC / PotPlayer / Windows 电影和电视都能直接播。音频会自动找同目录的 `video.mja`。

| 选项 | 作用 |
|---|---|
| `--info` | 只打印结构（帧数/尺寸/时长/真实 fps/音频长度），不写文件 |
| `-o out.avi` | 指定输出 |
| `--fps N` | 强制恒定帧率（默认用实测平均值） |
| `--rotate 90` | 侧装 90° 摆正（需要 `jpeg-js`，会重新编码，文件更大更慢） |
| `--audio x.mja` | 指定音轨 |
| `--frames DIR` | 不生成 AVI，导出 `frame_0001.jpg…` + `audio.wav` + `list.txt` + `timestamps.txt` |

先下载再转换：

```powershell
curl.exe -o video.mjv "http://192.168.1.201/download?f=/TMP/video.mjv"
curl.exe -o video.mja "http://192.168.1.201/download?f=/TMP/video.mja"
node tools/mjv2avi.mjs video.mjv
```

## 5. 为什么是 AVI 而不是 mp4

AVI 的 MJPEG+PCM 容器可以**纯手写**（本工具零依赖）；mp4 需要 H.264 编码器，那不是 Node 能顺手做的事。
需要 mp4/压缩就导出帧再交给 ffmpeg：

```powershell
node tools/mjv2avi.mjs video.mjv --frames frames
ffmpeg -f image2 -framerate 25 -i frames/frame_%05d.jpg -i frames/audio.wav `
       -c:v libx264 -pix_fmt yuv420p -c:a aac out.mp4
```

`frames/timestamps.txt` 里是每帧的真实 pts，需要精确还原变帧率时间轴时用它。

## 6. 已知限制

- **AVI 表达不了变帧率**：暗光下帧间隔不均，AVI 只能用恒定 fps，播放节奏会被轻微拉平。要精确时间轴就用 `--frames` + ffmpeg。
- **`--rotate` 会重编码**：1600×1200 每帧解码约 7.7 MB，100 帧大约多花十几秒，文件也会变大。看画面用不着转正，转正只是为了好看。
- **时间戳是毫秒 u32**：单段最长约 49 天，够用。
- `pts` 是**采集时刻**（不是写盘时刻）。2026-11-23 之前录的音轨用写盘时刻打戳，写卡忙时整条音轨会后移（实测 4 s 录像时间戳能到 8 s），已修。
