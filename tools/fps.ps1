<#
  fps.ps1  --  实测每个分辨率的连续抓图速度（含 USB 传输），用来判断"够不够用"

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\fps.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\fps.ps1 -Port COM6 -Count 20
    powershell -NoProfile -ExecutionPolicy Bypass -File .\fps.ps1 -Framesize 8 -Count 30
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [int]$Baud = 921600,
  [int]$Framesize = -1,
  [int]$Quality = -1,
  [int]$Count = 15
)

$ErrorActionPreference = "Stop"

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

$sp = New-Object System.IO.Ports.SerialPort($Port, $Baud, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.ReadTimeout = 3000
$sp.WriteTimeout = 3000

try {
  $sp.Open()
  Start-Sleep -Milliseconds 300
  $sp.DiscardInBuffer()

  $sp.Write("PING`r`n")
  $hello = ""
  for ($k = 0; $k -lt 12; $k++) {
    $line = Read-Line $sp
    if ($line -match 'PONG') { $hello = $line; break }
  }
  if ($hello -notmatch 'PONG') { throw "板子没回应 PONG（重插/重烧？）" }

  if ($Framesize -ge 0) {
    $sp.Write("FS $Framesize`r`n")
    for ($k = 0; $k -lt 12; $k++) {
      $line = Read-Line $sp
      if ($line -match 'OK framesize|ERR') { Write-Host ("  " + $line); break }
    }
    Start-Sleep -Milliseconds 200
  }
  if ($Quality -ge 0) {
    $sp.Write("Q $Quality`r`n")
    for ($k = 0; $k -lt 12; $k++) {
      $line = Read-Line $sp
      if ($line -match 'OK quality|ERR') { Write-Host ("  " + $line); break }
    }
    Start-Sleep -Milliseconds 200
  }

  $sp.DiscardInBuffer()
  $chunk = New-Object byte[] 65536
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $total = 0
  $frames = 0
  $first = $true
  $jpegLen = 0

  for ($i = 0; $i -lt $Count; $i++) {
    $sp.Write("CAP`r`n")
    $hdr = ""
    for ($k = 0; $k -lt 12; $k++) {
      $line = Read-Line $sp
      if ($line -match 'IMG (\d+)') { $hdr = $line; break }
      if ($line -match 'ERR') { throw "板子报错: $line" }
    }
    if ($hdr -notmatch 'IMG (\d+)') { throw "第 $i 帧没收到 IMG 头" }
    $jpegLen = [int]$Matches[1]

    $got = 0
    while ($got -lt $jpegLen) {
      $n = $sp.Read($chunk, 0, [Math]::Min($chunk.Length, $jpegLen - $got))
      if ($n -le 0) { throw "第 $i 帧只收到 $got / $jpegLen" }
      if ($first -and $got -eq 0) {
        if ($chunk[0] -ne 0xFF -or $chunk[1] -ne 0xD8) { throw "第 $i 帧不是 JPEG 开头" }
        $first = $false
      }
      $got += $n
    }
    $total += $got
    $frames++
    for ($k = 0; $k -lt 6; $k++) {      # 尾巴上的 "OK ... bytes WxH"
      $line = Read-Line $sp
      if ($line -match '^OK ' -or $line -eq '') { break }
    }
  }
  $sw.Stop()

  $sec = $sw.Elapsed.TotalSeconds
  [pscustomobject]@{
    Framesize  = if ($Framesize -ge 0) { $Framesize } else { 'current' }
    Frames     = $frames
    Seconds    = [math]::Round($sec, 3)
    FPS        = [math]::Round($frames / $sec, 2)
    KB_per_s   = [math]::Round($total / 1024 / $sec, 1)
    AvgKB      = [math]::Round($total / 1024 / $frames, 1)
  } | Format-List
}
finally {
  if ($sp.IsOpen) { $sp.Close() }
  $sp.Dispose()
}
