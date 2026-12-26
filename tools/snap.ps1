<#
  snap.ps1  --  从 XIAO ESP32S3 Sense 固件 (xiao_cam.ino) 通过 USB 串口抓一张 JPEG

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1 -Port COM6 -Out out.jpg
    powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1 -Framesize 8 -Quality 8
    powershell -NoProfile -ExecutionPolicy Bypass -File .\snap.ps1 -Info

  分辨率编号 (固件 framesize_t 序号):
    0 96x96   1 160x120  2 176x144  3 240x176  4 240x240   5 320x240
    6 400x296 7 480x320  8 640x480  9 800x600  10 1024x768 11 1280x720
   12 1280x1024 13 1600x1200 14 1920x1080 15 720x1280 16 864x1536
   17 2048x1536 18 2560x1440 19 2560x1600 20 1080x1920 21 2560x1920
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [int]$Baud = 921600,
  [string]$Out = "",
  [int]$Framesize = -1,
  [int]$Quality = -1,
  [int]$TimeoutMs = 20000,
  [switch]$Info
)

$ErrorActionPreference = "Stop"

function Open-Port([string]$name, [int]$baud) {
  $sp = New-Object System.IO.Ports.SerialPort $name, $baud, ([System.IO.Ports.Parity]::None), 8, ([System.IO.Ports.StopBits]::One)
  $sp.DtrEnable    = $false
  $sp.RtsEnable    = $false
  $sp.ReadTimeout  = 150
  $sp.WriteTimeout = 3000
  $sp.Open()
  return $sp
}

function Read-Until {
  param($sp, $buf, [scriptblock]$Done, [int]$timeoutMs)
  $chunk    = New-Object byte[] 32768
  $deadline = (Get-Date).AddMilliseconds($timeoutMs)
  while ((Get-Date) -lt $deadline) {
    $n = 0
    try { $n = $sp.Read($chunk, 0, $chunk.Length) }
    catch { $n = 0; if (-not $sp.IsOpen) { throw "serial port closed" } }
    if ($n -gt 0) {
      for ($i = 0; $i -lt $n; $i++) { $buf.Add($chunk[$i]) }
      if (& $Done) { return $true }
    }
    else { Start-Sleep -Milliseconds 20 }
  }
  return $false
}

function Find-Marker {
  param($buf, [byte[]]$marker)
  for ($i = 0; $i -le ($buf.Count - $marker.Length); $i++) {
    $hit = $true
    for ($j = 0; $j -lt $marker.Length; $j++) {
      if ($buf[$i + $j] -ne $marker[$j]) { $hit = $false; break }
    }
    if ($hit) { return $i }
  }
  return -1
}

function Get-Text($bytes) {
  return [System.Text.Encoding]::ASCII.GetString($bytes)
}

$sp = $null
try {
  $sp = Open-Port $Port $Baud
  Start-Sleep -Milliseconds 250
  $sp.DiscardInBuffer()

  if ($Info) {
    $sp.Write("INFO`r`n")
    $b = New-Object 'System.Collections.Generic.List[byte]'
    $null = Read-Until $sp $b { (Get-Text $b.ToArray()) -match 'UPTIME' } 4000
    Write-Output (Get-Text $b.ToArray())
    return
  }

  # 0) 握手, 确认对面是 xiao-cam 固件
  $sp.Write("PING`r`n")
  $b0 = New-Object 'System.Collections.Generic.List[byte]'
  $pinged = Read-Until $sp $b0 { (Get-Text $b0.ToArray()) -match 'PONG' } 4000
  if (-not $pinged) {
    throw "板子没有回 PONG -- 检查端口号 / 固件是否已烧录 / 摄像头排线是否插好"
  }

  # 1) 可选: 改分辨率 / 质量
  if ($Framesize -ge 0) {
    $sp.DiscardInBuffer()
    $sp.Write("FS $Framesize`r`n")
    $b1 = New-Object 'System.Collections.Generic.List[byte]'
    $null = Read-Until $sp $b1 { (Get-Text $b1.ToArray()) -match 'OK|ERR' } 9000
    Write-Host ("  " + (Get-Text $b1.ToArray()).Trim())
    Start-Sleep -Milliseconds 150
  }
  if ($Quality -ge 0) {
    $sp.DiscardInBuffer()
    $sp.Write("Q $Quality`r`n")
    $b2 = New-Object 'System.Collections.Generic.List[byte]'
    $null = Read-Until $sp $b2 { (Get-Text $b2.ToArray()) -match 'OK|ERR' } 9000
    Write-Host ("  " + (Get-Text $b2.ToArray()).Trim())
    Start-Sleep -Milliseconds 150
  }

  # 2) 触发抓图
  $t0 = Get-Date
  $sp.DiscardInBuffer()
  $sp.Write("CAP`r`n")

  $buf = New-Object 'System.Collections.Generic.List[byte]'
  $mk  = [System.Text.Encoding]::ASCII.GetBytes("IMG ")
  $script:hdrEnd = -1

  $null = Read-Until $sp $buf {
    $idx = Find-Marker $buf $mk
    if ($idx -lt 0) { return $false }
    for ($k = $idx + 4; $k -lt ($buf.Count - 1); $k++) {
      if ($buf[$k] -eq 13 -and $buf[$k + 1] -eq 10) { $script:hdrEnd = $k; return $true }
      if ($buf[$k] -lt 48 -or $buf[$k] -gt 57) { return $false }
    }
    return $false
  } $TimeoutMs

  if ($script:hdrEnd -lt 0) { throw "没有收到 IMG 头 (超时 ${TimeoutMs}ms)" }

  $mkIdx     = Find-Marker $buf $mk
  $lenStr    = Get-Text $buf.GetRange($mkIdx + 4, $script:hdrEnd - $mkIdx - 4).ToArray()
  $jpegLen   = [int]$lenStr
  $dataStart = $script:hdrEnd + 2
  Write-Host ("  header : IMG {0} bytes" -f $jpegLen)

  # 3) 收满 payload
  $need = $dataStart + $jpegLen
  $null = Read-Until $sp $buf { $buf.Count -ge $need } ($TimeoutMs + 60000)
  if ($buf.Count -lt $need) { throw ("只收到 {0} / {1} 字节" -f ($buf.Count - $dataStart), $jpegLen) }

  $jpeg = $buf.GetRange($dataStart, $jpegLen).ToArray()

  if ($jpeg[0] -ne 0xFF -or $jpeg[1] -ne 0xD8) {
    throw ("数据不是 JPEG (SOI 缺失): {0:X2} {1:X2}" -f $jpeg[0], $jpeg[1])
  }
  if ($jpeg[$jpegLen - 2] -ne 0xFF -or $jpeg[$jpegLen - 1] -ne 0xD9) {
    Write-Warning "JPEG 缺少 EOI 结尾, 图可能被截断"
  }

  if (-not $Out) {
    $dir = Join-Path (Split-Path -Parent $PSCommandPath) "..\..\_local\captures"
    if (-not (Test-Path $dir)) { $null = New-Item -ItemType Directory -Force -Path $dir }
    $Out = Join-Path $dir ("snap_{0}.jpg" -f (Get-Date -Format "yyyyMMdd_HHmmss"))
  }
  $Out    = [System.IO.Path]::GetFullPath($Out)
  $outDir = Split-Path -Parent $Out
  if ($outDir -and -not (Test-Path $outDir)) { $null = New-Item -ItemType Directory -Force -Path $outDir }
  [System.IO.File]::WriteAllBytes($Out, $jpeg)

  $tail = ""
  if ($buf.Count -gt $need) { $tail = (Get-Text $buf.GetRange($need, $buf.Count - $need).ToArray()).Trim() }
  $ms = [int]((Get-Date) - $t0).TotalMilliseconds

  Write-Host ("  saved  : {0}" -f $Out)
  Write-Host ("  size   : {0} bytes / {1} ms" -f $jpeg.Length, $ms)
  if ($tail) { Write-Host ("  board  : {0}" -f $tail) }

  [pscustomobject]@{
    Path      = $Out
    Bytes     = $jpeg.Length
    ElapsedMs = $ms
    Board     = $tail
  }
}
finally {
  if ($sp) {
    if ($sp.IsOpen) { $sp.Close() }
    $sp.Dispose()
  }
}
