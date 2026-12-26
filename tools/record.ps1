<#
  record.ps1  --  用 XIAO ESP32S3 Sense 以最高分辨率（1600x1200）录制视频，保存成本地 MJPEG AVI

  纯 PowerShell 实现，不需要 ffmpeg：直接按 AVI(RIFF) 规范写 MJPG 容器，
  帧数据就是固件吐出来的原始 JPEG，一帧一个 '00dc' chunk，末尾写 idx1 索引。

  用法:
    # 默认: 1600x1200, Q20, 600 秒, 存到 ..\..\_local\captures\rec_<时间>.avi
    powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1

    # 先录 20 秒试试
    powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Seconds 20

    # 自己指定参数
    powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Seconds 600 -Quality 30 -Out D:\cam.avi

    # 同时把每帧 JPEG 也存下来 + 保留时间戳日志
    powershell -NoProfile -ExecutionPolicy Bypass -File .\record.ps1 -Seconds 30 -KeepFrames

  参数:
    -Port       串口, 默认 COM6
    -Seconds    录制时长, 默认 600 (10 分钟)
    -Framesize  固件分辨率编号, 默认 13 = 1600x1200 (OV2640 上限)
    -Quality    JPEG 质量, 默认 30
                 实测 1600x1200: Q12=3.9fps/108KB  Q20=4.4fps/79KB
                                 Q30=4.8fps/60KB   Q45=6.4fps/51KB
    -Out        输出 .avi 路径
    -KeepFrames 另外把每帧存成 jpg (_local\captures\frames_<时间>\)
    -Fps        AVI 头里的帧率, 留空则用实测平均帧率
    -BatchFrames 流水线批量帧数, 默认 40 (用固件 STREAM 命令, 不再一问一答; 设 1 则回到老的 CAP 模式)

  产出:
    rec_xxx.avi   视频 (MJPEG, 1600x1200)
    rec_xxx.csv   每帧时间戳/字节数 (可变帧率, 便于以后按真实时间重新封装)
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [int]$Baud = 921600,
  [int]$Seconds = 600,
  [int]$Framesize = 13,
  [int]$Quality = 30,
  [string]$Out = "",
  [switch]$KeepFrames,
  [double]$Fps = 0,
  [int]$MaxRetries = 8,
  [int]$BatchFrames = 40,
  [switch]$SkipReset
)

$ErrorActionPreference = "Stop"

# ------------------------------------------------------------------ 工具函数
function Read-Line($sp, [int]$max = 256) {
  $sb = New-Object System.Text.StringBuilder
  for ($i = 0; $i -lt $max; $i++) {
    $b = $sp.ReadByte()
    if ($b -lt 0) { break }
    if ($b -eq 10) { break }
    if ($b -ne 13) { [void]$sb.Append([char]$b) }
  }
  return $sb.ToString()
}

function Open-Board([string]$p, [int]$b) {
  $sp = New-Object System.IO.Ports.SerialPort($p, $b, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
  $sp.DtrEnable   = $false
  $sp.RtsEnable   = $false
  $sp.ReadTimeout = 5000
  $sp.WriteTimeout = 5000
  $sp.Open()
  return $sp
}

function Say([string]$msg) { Write-Host $msg }

# ------------------------------------------------------------------ 路径准备
$here = Split-Path -Parent $PSCommandPath
$root = [System.IO.Path]::GetFullPath((Join-Path $here ".."))
$outDir = Join-Path $root "..\_local\captures"
if (-not (Test-Path $outDir)) { $null = New-Item -ItemType Directory -Force -Path $outDir }

$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$fsLabel = switch ($Framesize) { 5 {"320x240"} 7 {"480x320"} 8 {"640x480"} 9 {"800x600"} 10 {"1024x768"} 11 {"1280x720"} 13 {"1600x1200"} default {"fs$Framesize"} }
if (-not $Out) { $Out = Join-Path $outDir ("rec_{0}_{1}.avi" -f $stamp, $fsLabel) }
$Out = [System.IO.Path]::GetFullPath($Out)
$csvPath  = [System.IO.Path]::ChangeExtension($Out, ".csv")
$framesDir = Join-Path $outDir ("frames_{0}" -f $stamp)

# ------------------------------------------------------------------ 连板子
Say ""
Say "=========== xiao-cam recorder ==========="
Say ("port      : {0} @ {1}" -f $Port, $Baud)
Say ("duration  : {0} s  (~{1} min)" -f $Seconds, [math]::Round($Seconds / 60, 1))
Say ("framesize : {0}" -f $Framesize)
Say ("quality   : {0}" -f $Quality)
Say ("output    : {0}" -f $Out)

# 开工前硬复位: 换分辨率会 deinit/init 相机, 每轮漏一点 PSRAM, 复位一下保证干净内存
function Reset-Board {
  $esp = Join-Path $env:LOCALAPPDATA "Arduino15\packages\esp32\tools\esptool_py\4.5.1\esptool.exe"
  if (-not (Test-Path $esp)) { return $false }
  $tmp = Join-Path $env:TEMP "esptmp"
  if (-not (Test-Path $tmp)) { $null = New-Item -ItemType Directory -Force -Path $tmp }
  $oldTmp = $env:TMP; $oldTemp = $env:TEMP
  $env:TMP = $tmp; $env:TEMP = $tmp
  try {
    Say "pre-flight: 复位板子 (清 PSRAM) ..."
    & $esp --port $Port --no-stub --before default_reset --after hard_reset read_mac 2>&1 | Out-Null
    Start-Sleep -Milliseconds 2500
    return $true
  } catch { return $false }
  finally { $env:TMP = $oldTmp; $env:TEMP = $oldTemp }
}
if (-not $SkipReset) { $null = Reset-Board }

$sp = $null
for ($try = 1; $try -le 10; $try++) {
  try { $sp = Open-Board $Port $Baud; break } catch { Start-Sleep -Milliseconds 500 }
}
if ($null -eq $sp) { throw "打不开 $Port" }
try {
  Start-Sleep -Milliseconds 400
  $sp.DiscardInBuffer()

  # 握手
  $pong = $false
  for ($k = 0; $k -lt 12; $k++) {
    $sp.Write("PING`r`n")
    for ($j = 0; $j -lt 8; $j++) {
      $line = Read-Line $sp
      if ($line -match 'PONG') { $pong = $true; break }
    }
    if ($pong) { break }
    Start-Sleep -Milliseconds 300
  }
  if (-not $pong) { throw "板子没有回应 PONG (端口 / 固件 / 排线?)" }

  # 排空残留: 上一次录制如果被 Ctrl+C 打断, 板子可能还在吐上一批帧
  $sp.ReadTimeout = 250
  $raw = New-Object byte[] 65536
  $quiet = [System.Diagnostics.Stopwatch]::StartNew()
  while ($quiet.Elapsed.TotalMilliseconds -lt 500) {
    try { $n = $sp.Read($raw, 0, $raw.Length); if ($n -gt 0) { $quiet.Restart() } } catch { Start-Sleep -Milliseconds 20 }
  }
  $sp.DiscardInBuffer()
  $sp.ReadTimeout = 5000

  # 设置分辨率与质量
  $sp.Write("FS $Framesize`r`n")
  $got = $false
  for ($k = 0; $k -lt 14; $k++) {
    $line = Read-Line $sp
    if ($line -match '^OK framesize') { Say ("  " + $line); $got = $true; break }
    if ($line -match '^ERR') { throw ("板子拒绝该分辨率: " + $line) }
  }
  if (-not $got) { throw "设置分辨率没有确认" }

  $sp.Write("Q $Quality`r`n")
  for ($k = 0; $k -lt 14; $k++) {
    $line = Read-Line $sp
    if ($line -match '^OK quality') { Say ("  " + $line); break }
    if ($line -match '^ERR') { throw ("板子拒绝该质量: " + $line) }
  }
  $sp.DiscardInBuffer()

  # ------------------------------------------------------------------ 写 AVI 头
  $fs = New-Object System.IO.FileStream($Out, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read, 1MB)
  $bw = New-Object System.IO.BinaryWriter($fs)
  $asc = [System.Text.Encoding]::ASCII
  function W4CC([string]$s) { $bw.Write($asc.GetBytes($s)) }

  $width = 1600; $height = 1200
  switch ($Framesize) {
    5  { $width = 320;  $height = 240 }
    7  { $width = 480;  $height = 320 }
    8  { $width = 640;  $height = 480 }
    9  { $width = 800;  $height = 600 }
    10 { $width = 1024; $height = 768 }
    11 { $width = 1280; $height = 720 }
    13 { $width = 1600; $height = 1200 }
  }

  $guessFps = if ($Fps -gt 0) { $Fps } else { 4.0 }

  W4CC 'RIFF'
  $posRiffSize = $fs.Position; $bw.Write([int]0)
  W4CC 'AVI '

  # ---- LIST hdrl ----
  W4CC 'LIST'
  $posHdrlSize = $fs.Position; $bw.Write([int]0)
  W4CC 'hdrl'

  # avih (56 bytes)
  W4CC 'avih'; $bw.Write([int]56)
  $posAvih = $fs.Position
  $bw.Write([int][math]::Round(1000000 / $guessFps))  # dwMicroSecPerFrame
  $bw.Write([int]0)                                    # dwMaxBytesPerSec
  $bw.Write([int]0)                                    # dwPaddingGranularity
  $bw.Write([int]0x110)                                # dwFlags: HASINDEX | ISINTERLEAVED
  $bw.Write([int]0)                                    # dwTotalFrames
  $bw.Write([int]0)                                    # dwInitialFrames
  $bw.Write([int]1)                                    # dwStreams
  $bw.Write([int]0)                                    # dwSuggestedBufferSize
  $bw.Write([int]$width)
  $bw.Write([int]$height)
  $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)  # reserved

  # ---- LIST strl ----
  W4CC 'LIST'
  $posStrlSize = $fs.Position; $bw.Write([int]0)
  W4CC 'strl'

  # strh (56 bytes)
  W4CC 'strh'; $bw.Write([int]56)
  $posStrh = $fs.Position
  W4CC 'vids'
  W4CC 'MJPG'
  $bw.Write([int]0)                 # dwFlags
  $bw.Write([int16]0)               # wPriority
  $bw.Write([int16]0)               # wLanguage
  $bw.Write([int]0)                 # dwInitialFrames
  $bw.Write([int]1000)              # dwScale
  $bw.Write([int][math]::Round($guessFps * 1000))  # dwRate
  $bw.Write([int]0)                 # dwStart
  $bw.Write([int]0)                 # dwLength
  $bw.Write([int]0)                 # dwSuggestedBufferSize
  $bw.Write([int]-1)                # dwQuality
  $bw.Write([int]0)                 # dwSampleSize
  $bw.Write([int16]0); $bw.Write([int16]0)                # rcFrame left/top
  $bw.Write([int16][math]::Min($width,32767)); $bw.Write([int16][math]::Min($height,32767))

  # strf (BITMAPINFOHEADER, 40 bytes)
  W4CC 'strf'; $bw.Write([int]40)
  $bw.Write([int]40)
  $bw.Write([int]$width)
  $bw.Write([int]$height)
  $bw.Write([int16]1)               # biPlanes
  $bw.Write([int16]24)              # biBitCount
  W4CC 'MJPG'                       # biCompression
  $bw.Write([int]($width * $height * 3))
  $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)

  $hdrlEnd = $fs.Position

  # ---- LIST movi ----
  W4CC 'LIST'
  $posMoviSize = $fs.Position; $bw.Write([int]0)
  W4CC 'movi'
  $moviFourCC = $fs.Position - 4          # 'movi' 四字符码位置, idx1 偏移以此为基准
  $moviDataStart = $fs.Position

  Say ("AVI header written, movi starts at {0}" -f $moviDataStart)
  Say "录制开始，按 Ctrl+C 可随时停止（文件仍可播放）"

  # ------------------------------------------------------------------ 抓帧循环
  $offsets = New-Object 'System.Collections.Generic.List[long]'
  $sizes   = New-Object 'System.Collections.Generic.List[int]'
  $csv = New-Object System.Text.StringBuilder
  [void]$csv.AppendLine("frame,elapsed_ms,bytes")

  if ($KeepFrames) { $null = New-Item -ItemType Directory -Force -Path $framesDir }

  $chunk  = New-Object byte[] 262144
  $swAll  = [System.Diagnostics.Stopwatch]::StartNew()
  $frames = 0
  $totalBytes = 0L
  $errors = 0
  $lastReport = 0.0
  $ok = $false
  $stopAll = $false
  $firstFrameMs = -1
  $lastFrameMs = 0

  while ($swAll.Elapsed.TotalSeconds -lt $Seconds -and -not $stopAll) {
    # ---- 一批: STREAM 流水线 (-BatchFrames>1) 或者单帧一问一答 (-BatchFrames 1)
    $batch     = if ($BatchFrames -gt 1) { $BatchFrames } else { 1 }
    $pipelined = $BatchFrames -gt 1
    if ($pipelined) {
      $left = $Seconds - $swAll.Elapsed.TotalSeconds
      if ($left -le 0) { break }
      $fpsGuess = if ($frames -gt 3) { $frames / $swAll.Elapsed.TotalSeconds } else { 12.0 }
      $want = [int][math]::Ceiling($left * $fpsGuess) + 2
      if ($want -lt $batch) { $batch = [math]::Max($want, 1) }
      try { $sp.Write("STREAM $batch`r`n"); $null = Read-Line $sp } catch { }
    }

    $script:batchDone = $false
    for ($bi = 0; $bi -lt $batch; $bi++) {
      if ($swAll.Elapsed.TotalSeconds -ge $Seconds -or $stopAll) { break }
      $frameStartMs = $swAll.Elapsed.TotalMilliseconds
      $elapsed = $frameStartMs
      $jpeg = $null

      for ($attempt = 1; $attempt -le $MaxRetries; $attempt++) {
        try {
          if (-not $pipelined) { $sp.Write("CAP`r`n") }

          # 头: IMG <len>
          $hdr = ""
          for ($k = 0; $k -lt 10; $k++) {
            $line = Read-Line $sp
            if ($line -match 'IMG (\d+)') { $hdr = $line; break }
            if ($line -match 'ERR') { throw ("板子报错: " + $line) }
            if ($line -match '^DONE') { $script:batchDone = $true; break }
          }
          if ($script:batchDone) { break }
          if ($hdr -notmatch 'IMG (\d+)') { throw "没收到 IMG 头" }
          $jpegLen = [int]$Matches[1]

          $buf = New-Object byte[] $jpegLen
          $got = 0
          while ($got -lt $jpegLen) {
            $n = $sp.Read($buf, $got, [Math]::Min($chunk.Length, $jpegLen - $got))
            if ($n -le 0) { throw ("帧不完整 {0}/{1}" -f $got, $jpegLen) }
            $got += $n
          }
          if ($pipelined) {
            # 流水线模式只有帧尾的空行
            try { $null = Read-Line $sp } catch { }
          } else {
            # 一问一答模式: 空行 + "OK <n> bytes WxH"
            try { $null = Read-Line $sp } catch { }
            try { $null = Read-Line $sp } catch { }
          }

          if ($buf[0] -ne 0xFF -or $buf[1] -ne 0xD8) { throw "不是 JPEG(SOI)" }
          $jpeg = $buf
          break
        }
        catch {
          $errors++
          Write-Host ("  ! 第 {0} 帧出错 (第 {1} 次): {2}" -f ($frames + 1), $attempt, $_.Exception.Message) -ForegroundColor DarkYellow
          Start-Sleep -Milliseconds 200
          try { $sp.DiscardInBuffer() } catch { }
          if (-not $sp.IsOpen) {
            try { # 开工前硬复位: 换分辨率会 deinit/init 相机, 每轮漏一点 PSRAM, 复位一下保证干净内存
function Reset-Board {
  $esp = Join-Path $env:LOCALAPPDATA "Arduino15\packages\esp32\tools\esptool_py\4.5.1\esptool.exe"
  if (-not (Test-Path $esp)) { return $false }
  $tmp = Join-Path $env:TEMP "esptmp"
  if (-not (Test-Path $tmp)) { $null = New-Item -ItemType Directory -Force -Path $tmp }
  $oldTmp = $env:TMP; $oldTemp = $env:TEMP
  $env:TMP = $tmp; $env:TEMP = $tmp
  try {
    Say "pre-flight: 复位板子 (清 PSRAM) ..."
    & $esp --port $Port --no-stub --before default_reset --after hard_reset read_mac 2>&1 | Out-Null
    Start-Sleep -Milliseconds 2500
    return $true
  } catch { return $false }
  finally { $env:TMP = $oldTmp; $env:TEMP = $oldTemp }
}
if (-not $SkipReset) { $null = Reset-Board }

$sp = $null
for ($try = 1; $try -le 10; $try++) {
  try { $sp = Open-Board $Port $Baud; break } catch { Start-Sleep -Milliseconds 500 }
}
if ($null -eq $sp) { throw "打不开 $Port" }; Start-Sleep -Milliseconds 500; $sp.DiscardInBuffer() } catch { }
          }
          if ($pipelined -and $attempt -ge 2) {
            # 流水线里失步了: 排空到安静, 这一批就此作废
            try {
              $sp.ReadTimeout = 250
              $rawb = New-Object byte[] 65536
              $q = [System.Diagnostics.Stopwatch]::StartNew()
              while ($q.Elapsed.TotalMilliseconds -lt 600) {
                try { $n2 = $sp.Read($rawb, 0, $rawb.Length); if ($n2 -gt 0) { $q.Restart() } } catch { Start-Sleep -Milliseconds 20 }
              }
              $sp.ReadTimeout = 5000
              $sp.DiscardInBuffer()
            } catch { }
            $script:batchDone = $true
            break
          }
        }
      }
      if ($script:batchDone) { break }
      if ($null -eq $jpeg) { break }     # 这批放弃, 换下一批

      # 写 chunk: '00dc' + size + data (+pad)
      $chunkPos = $fs.Position
      $offsets.Add($chunkPos - $moviFourCC)
      $sizes.Add($jpeg.Length)
      W4CC '00dc'
      $bw.Write([int]$jpeg.Length)
      $bw.Write($jpeg)
      if ($jpeg.Length % 2 -ne 0) { $bw.Write([byte]0) }

      $frames++
      $totalBytes += $jpeg.Length
      if ($firstFrameMs -lt 0) { $firstFrameMs = $elapsed } 
      $lastFrameMs = $elapsed
      [void]$csv.AppendLine(("{0},{1},{2}" -f $frames, [int]$frameStartMs, $jpeg.Length))

      # RIFF 是 32 位长度, 超过约 4 GB 文件会坏, 到 3.9 GB 就收尾
      if ($fs.Position -gt 3900000000) {
        Say "达到 AVI 4GB 上限, 提前停止收尾"
        $stopAll = $true
        break
      }

      if ($KeepFrames) {
        [System.IO.File]::WriteAllBytes((Join-Path $framesDir ("f{0:D6}.jpg" -f $frames)), $jpeg)
      }

      $el = $swAll.Elapsed.TotalSeconds
      if ($el - $lastReport -ge 5) {
        $lastReport = $el
        $fpsNow = $frames / $el
        $freeGB = [math]::Round((Get-PSDrive ($Out.Substring(0,1))).Free / 1GB, 1)
        $eta = if ($fpsNow -gt 0) { [math]::Round(($Seconds - $el), 0) } else { 0 }
        Say ("  {0,5:N1}s / {1}s  frames={2,-5} fps={3,4:N2}  {4,6:N1} MB  free={5} GB  剩余 {6}s" -f `
              $el, $Seconds, $frames, $fpsNow, ($totalBytes / 1MB), $freeGB, $eta)
      }
    }   # for ($bi)

    # 吃掉这一批的 "DONE <n> frames ..." 尾巴 (正常情况上面已经读到了)
    if ($pipelined -and -not $script:batchDone) {
      try {
        $deadline = (Get-Date).AddSeconds(1)
        while ((Get-Date) -lt $deadline) {
          $line = Read-Line $sp
          if ($line -match '^DONE') { break }
        }
      } catch { }
    }
  }   # while
  $swAll.Stop()

  # 把板子这一批剩下的帧读掉丢掉, 免得下次打开端口读到上一批的残帧
  try {
    $sp.ReadTimeout = 250
    $raw = New-Object byte[] 65536
    $quiet = [System.Diagnostics.Stopwatch]::StartNew()
    while ($quiet.Elapsed.TotalMilliseconds -lt 600) {
      try { $n = $sp.Read($raw, 0, $raw.Length); if ($n -gt 0) { $quiet.Restart() } } catch { Start-Sleep -Milliseconds 20 }
    }
    $sp.DiscardInBuffer()
  } catch { }
  $ok = $true
}
finally {
  # ------------------------------------------------------------------ 收尾: 补索引 + 回填大小
  if ($null -ne $bw) {
    try {
      $moviBytes = $fs.Position - $moviDataStart
      if ($moviBytes % 2 -ne 0) { $bw.Write([byte]0); $moviBytes++ }

      # idx1
      $idxPos = $fs.Position
      W4CC 'idx1'
      $bw.Write([int](16 * $frames))
      for ($i = 0; $i -lt $frames; $i++) {
        W4CC '00dc'
        $bw.Write([int]0x10)                # AVIIF_KEYFRAME
        $bw.Write([int]$offsets[$i])
        $bw.Write([int]$sizes[$i])
      }
      $idxBytes = $fs.Position - $idxPos - 8

      $elapsed = [math]::Max($swAll.Elapsed.TotalSeconds, 0.001)
      $span = if ($frames -gt 1 -and $lastFrameMs -gt $firstFrameMs) { ($lastFrameMs - $firstFrameMs) / 1000.0 } else { $elapsed }
      $realFps = if ($frames -gt 1 -and $span -gt 0) { ($frames - 1) / $span } else { $guessFps }
      if ($Fps -gt 0) { $realFps = $Fps }

      # 回填 movi / hdrl / strl / RIFF
      $endPos = $fs.Position
      $fs.Position = $posMoviSize; $bw.Write([int](4 + $moviBytes))
      $fs.Position = $posHdrlSize; $bw.Write([int]($hdrlEnd - $posHdrlSize - 4))
      $fs.Position = $posStrlSize; $bw.Write([int]116)

      # avih
      $fs.Position = $posAvih
      $bw.Write([int][math]::Round(1000000 / $realFps))
      $bw.Write([int][math]::Round(($totalBytes) / $elapsed))
      $bw.Write([int]0)
      $bw.Write([int]0x110)
      $bw.Write([int]$frames)
      $bw.Write([int]0)
      $bw.Write([int]1)
      $bw.Write([int]($(if ($frames -gt 0) { [math]::Round($totalBytes / $frames) } else { 0 })))
      $bw.Write([int]$width)
      $bw.Write([int]$height)
      $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)

      # strh
      $fs.Position = $posStrh
      W4CC 'vids'; W4CC 'MJPG'
      $bw.Write([int]0)
      $bw.Write([int16]0); $bw.Write([int16]0)
      $bw.Write([int]0)
      $bw.Write([int]1000)
      $bw.Write([int][math]::Round($realFps * 1000))
      $bw.Write([int]0)
      $bw.Write([int]$frames)
      $bw.Write([int]($(if ($frames -gt 0) { [math]::Round($totalBytes / $frames) } else { 0 })))
      $bw.Write([int]-1)
      $bw.Write([int]0)
      $bw.Write([int16]0); $bw.Write([int16]0)
      $bw.Write([int16][math]::Min($width,32767)); $bw.Write([int16][math]::Min($height,32767))

      $fs.Position = $endPos
      $fs.Position = $posRiffSize; $bw.Write([int]($fs.Length - 8))
      $bw.Flush()
      $bw.Dispose()
      $fs.Dispose()

      [System.IO.File]::WriteAllText($csvPath, $csv.ToString(), (New-Object System.Text.UTF8Encoding($false)))

      Say ""
      Say "================ 录制完成 ================"
      Say ("file      : {0}" -f $Out)
      Say ("size      : {0:N1} MB" -f ((Get-Item $Out).Length / 1MB))
      Say ("frames    : {0}" -f $frames)
      Say ("duration  : {0:N1} s (实测 {1:N2} fps)" -f $elapsed, $realFps)
      Say ("resolution: {0}x{1} MJPEG" -f $width, $height)
      Say ("timestamps: {0}" -f $csvPath)
      if ($KeepFrames) { Say ("frames dir: {0}" -f $framesDir) }
      Say ("errors    : {0} 次重试" -f $errors)
      Say "========================================="
    }
    catch {
      Write-Host ("收尾失败: " + $_.Exception.Message) -ForegroundColor Red
      try { $bw.Dispose(); $fs.Dispose() } catch { }
    }
  }
  if ($sp -and $sp.IsOpen) { $sp.Close() }
  if ($sp) { $sp.Dispose() }
}
