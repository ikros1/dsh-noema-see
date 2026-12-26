<#
  camera_check.ps1  --  一键体检：摄像头到底还活着吗？

  依次做 5 件事，任何一步失败都说明排线/连接/相机板有问题：
    1) PING        串口通不通、固件在不在跑
    2) INFO        驱动是否成功 init、PSRAM 是否正常
    3) BENCH 30    连续采 30 帧（不走 USB）→ sensor 有没有真的在出图
    4) PROBE       SCCB 扫描 → 0x30 有没有 ACK（相机芯片在不在总线上）
    5) CAP         抓一张真图 → 校验 JPEG 完整性 + 画面亮度（全黑 = 没进光/排线坏了）

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\camera_check.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\camera_check.ps1 -Port COM6 -Save ..\..\_local\captures\check.jpg
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [int]$Baud = 921600,
  [string]$Save = ""
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

function RL($sp, [int]$max = 256) {
  $sb = New-Object System.Text.StringBuilder
  for ($i = 0; $i -lt $max; $i++) {
    $b = $sp.ReadByte()
    if ($b -lt 0) { break }
    if ($b -eq 10) { break }
    if ($b -ne 13) { [void]$sb.Append([char]$b) }
  }
  return $sb.ToString()
}

$result = [ordered]@{}
$verdict = "???"

$sp = New-Object System.IO.Ports.SerialPort($Port, $Baud, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.ReadTimeout = 3000
$sp.WriteTimeout = 3000

try {
  try { $sp.Open() } catch { throw "打不开 $Port（板子没插? 端口被占用?）: $($_.Exception.Message)" }
  Start-Sleep -Milliseconds 400
  $sp.DiscardInBuffer()

  # ---- 1) PING
  $pong = $false
  for ($k = 0; $k -lt 10; $k++) {
    $sp.Write("PING`r`n")
    for ($j = 0; $j -lt 6; $j++) {
      try { $line = RL $sp } catch { continue }
      if ($line -match 'PONG') { $pong = $true; break }
    }
    if ($pong) { break }
    Start-Sleep -Milliseconds 250
  }
  $result['1. 串口/固件'] = if ($pong) { "OK  $line" } else { "FAIL 没有回应" }
  if (-not $pong) { $verdict = "板子没在跑固件，或者端口不对"; throw "PING 失败" }

  # ---- 2) INFO
  $sp.DiscardInBuffer(); $sp.Write("INFO`r`n")
  $info = @{}
  for ($k = 0; $k -lt 16; $k++) {
    try { $l = RL $sp } catch { break }
    if ($l -match '^(\w+)\s*:\s*(.*)$') { $info[$Matches[1]] = $Matches[2] }
    if ($l -match 'UPTIME') { break }
  }
  $camOk = ($info['CAMERA'] -eq 'ok')
  $result['2. 驱动 init'] = if ($camOk) { "OK  CAMERA=ok  PSRAM=$($info['PSRAM'])" } else { "FAIL CAMERA=$($info['CAMERA'])" }

  # ---- 3) BENCH
  $sp.DiscardInBuffer(); $sp.Write("BENCH 30`r`n")
  $bench = ""
  for ($k = 0; $k -lt 12; $k++) { try { $l = RL $sp } catch { break }; if ($l -match '^BENCH') { $bench = $l; break } }
  $benchFps = 0.0
  if ($bench -match '->\s*([\d.]+)\s*fps') { $benchFps = [double]$Matches[1] }
  $result['3. 采集能力'] = if ($benchFps -gt 0.5) { "OK  $bench" } else { "FAIL $bench" }

  # ---- 4) PROBE (SCCB)
  $sp.DiscardInBuffer(); $sp.Write("PROBE`r`n")
  $sccb = @()
  $pidLine = ""
  for ($k = 0; $k -lt 40; $k++) {
    try { $l = RL $sp } catch { break }
    if ($l) { $sccb += $l }
    if ($l -match 'ACK') { }
    if ($l -match '^SENSOR PID') { $pidLine = $l; break }
    if ($l -match 'nothing ACKed') { break }
  }
  $acked = ($sccb -join ' ') -match '0x30 ACK'
  $result['4. SCCB 总线'] = if ($acked) { "OK  相机芯片在总线上 (0x30 ACK)" } else { "FAIL 总线无应答 → 排线/相机板接触不良" }

  # ---- 5) CAP
  Start-Sleep -Milliseconds 300
  $sp.DiscardInBuffer(); $sp.Write("CAP`r`n")
  $jpg = $null
  $hdr = ""
  for ($k = 0; $k -lt 12; $k++) {
    try { $l = RL $sp } catch { break }
    if ($l -match 'IMG (\d+)') { $hdr = $l; break }
    if ($l -match 'ERR') { break }
  }
  if ($hdr -match 'IMG (\d+)') {
    $len = [int]$Matches[1]
    $buf = New-Object byte[] $len
    $got = 0
    while ($got -lt $len) {
      $n = $sp.Read($buf, $got, [Math]::Min(262144, $len - $got))
      if ($n -le 0) { break }
      $got += $n
    }
    if ($got -eq $len -and $buf[0] -eq 0xFF -and $buf[1] -eq 0xD8) { $jpg = $buf }
  }

  if ($null -eq $jpg) {
    $result['5. 抓图'] = "FAIL 没拿到完整 JPEG"
    $verdict = "能初始化但抓不到图 → 排线接触不良的可能性很大"
  } else {
    $tmp = if ($Save) { $Save } else { Join-Path $env:TEMP ("camcheck_{0}.jpg" -f (Get-Date -Format 'HHmmss')) }
    $tmp = [System.IO.Path]::GetFullPath($tmp)
    $d = Split-Path -Parent $tmp
    if ($d -and -not (Test-Path $d)) { $null = New-Item -ItemType Directory -Force -Path $d }
    [System.IO.File]::WriteAllBytes($tmp, $jpg)

    $bmp = [System.Drawing.Bitmap]::FromFile($tmp)
    $sum = 0.0; $n2 = 0; $max = 0; $min = 255
    for ($y = 0; $y -lt $bmp.Height; $y += 8) {
      for ($x = 0; $x -lt $bmp.Width; $x += 8) {
        $c = $bmp.GetPixel($x, $y)
        $l = 0.299 * $c.R + 0.587 * $c.G + 0.114 * $c.B
        $sum += $l; $n2++
        if ($l -gt $max) { $max = $l }
        if ($l -lt $min) { $min = $l }
      }
    }
    $mean = $sum / $n2
    $result['5. 抓图'] = ("OK  {0} 字节, {1}x{2}, 亮度 mean={3:N1} min={4:N0} max={5:N0}" -f $jpg.Length, $bmp.Width, $bmp.Height, $mean, $min, $max)
    $result['   图片'] = $tmp
    $bmp.Dispose()

    if ($mean -lt 3) {
      $verdict = "有帧但几乎全黑 → 镜头被完全遮挡 / 排线虽通但数据线异常"
    } elseif ($camOk -and $acked -and $benchFps -gt 0.5) {
      $verdict = "摄像头工作正常（sensor 在出图，画质/亮度也正常）"
    } else {
      $verdict = "部分异常，看上面哪一项是 FAIL"
    }
  }
}
catch {
  if (-not $result['5. 抓图']) { $result['失败原因'] = $_.Exception.Message }
}
finally {
  if ($sp) { if ($sp.IsOpen) { $sp.Close() }; $sp.Dispose() }
}

Write-Host ""
Write-Host "================== 摄像头体检 ==================" -ForegroundColor Cyan
foreach ($k in $result.Keys) {
  $v = $result[$k]
  $color = if ($v -match '^(OK|true)') { 'Green' } elseif ($v -match '^FAIL') { 'Red' } else { 'Gray' }
  Write-Host ("  {0,-12}: " -f $k) -NoNewline
  Write-Host $v -ForegroundColor $color
}
Write-Host ""
Write-Host ("  结论: " + $verdict) -ForegroundColor Yellow
Write-Host "==============================================="
Write-Host ""
