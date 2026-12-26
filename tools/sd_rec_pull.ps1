<#
  sd_rec_pull.ps1 -- 把 SD 卡录像下载到电脑并合成带音轨的 AVI

  两种下载方式:
    -Via serial  走 USB 串口 (实测 ~700 KB/s, 推荐)
    -Via wifi    走 TCP  (取决于 WiFi 环境, 这台机器实测只有 ~50 KB/s)

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -Names "V0001.MJV,A0001.MJA"
    powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -Via wifi -BoardIP 192.168.1.201
    powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_pull.ps1 -List

  产出:
    output\sd_rec\V0001.MJV, A0001.MJA   (原始数据)
    output\sd_rec\rec_V0001.avi           (MJPEG 视频 + PCM 音轨)
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [ValidateSet("serial","wifi")][string]$Via = "serial",
  [string]$BoardIP = "192.168.1.201",
  [int]$TcpPort = 5000,
  [string]$Names = "",
  [switch]$List,
  [string]$WifiSsid = "",
  [string]$WifiPass = "",
  [switch]$NoMux
)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $PSCommandPath
$root = [System.IO.Path]::GetFullPath((Join-Path $here ".."))
$outDir = Join-Path $root "..\_local\captures\sd_rec"
if (-not (Test-Path $outDir)) { $null = New-Item -ItemType Directory -Force -Path $outDir }

# ------------------------------------------------------------------ 串口工具
function Open-Port([string]$p) {
  $sp = New-Object System.IO.Ports.SerialPort($p, 921600, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
  $sp.DtrEnable = $false; $sp.RtsEnable = $false
  $sp.ReadTimeout = 5000; $sp.WriteTimeout = 5000
  $sp.Open()
  return $sp
}
function RL($sp, [int]$max = 400) {
  $sb = New-Object System.Text.StringBuilder
  for ($i = 0; $i -lt $max; $i++) {
    $b = $sp.ReadByte(); if ($b -lt 0) { break }
    if ($b -eq 10) { break }
    if ($b -ne 13) { [void]$sb.Append([char]$b) }
  }
  return $sb.ToString()
}

if ($Via -eq "serial") {
  $sp = Open-Port $Port
  try {
    Start-Sleep -Milliseconds 300
    $sp.DiscardInBuffer(); $sp.Write("PING`r`n"); $null = RL $sp

    if ($List) {
      $sp.DiscardInBuffer(); $sp.Write("FILES`r`n")
      $t0 = Get-Date
      while (((Get-Date) - $t0).TotalSeconds -lt 15) {
        try { $l = RL $sp } catch { break }
        if ($l) { Write-Host "  $l" }
        if ($l -match 'SD used') { break }
      }
      return
    }

    if (-not $Names) { throw "需要 -Names 或 -List" }
    foreach ($name in ($Names -split '[,; ]+')) {
      if (-not $name) { continue }
      $sp.DiscardInBuffer()
      $sp.Write("SERF $name`r`n")
      $hdr = ""
      $t0 = Get-Date
      while (((Get-Date) - $t0).TotalSeconds -lt 10) {
        $l = RL $sp
        if ($l -match '^SERF (\d+)') { $hdr = $l; break }
        if ($l -match 'ERR') { throw "板子报错: $l" }
      }
      if (-not $hdr) { throw "没有收到 SERF 头 ($name)" }
      $size = [int]$Matches[1]
      $dst = Join-Path $outDir ([System.IO.Path]::GetFileName($name))
      $fs = [System.IO.File]::Create($dst)
      $buf = New-Object byte[] 262144
      $got = 0
      $sw = [System.Diagnostics.Stopwatch]::StartNew()
      while ($got -lt $size) {
        $n = $sp.Read($buf, 0, [Math]::Min($buf.Length, $size - $got))
        if ($n -le 0) { break }
        $fs.Write($buf, 0, $n)
        $got += $n
      }
      $fs.Dispose()
      $sw.Stop()
      $kb = $got / 1KB
      Write-Host ("  {0}: {1:N2} MB in {2:N1}s = {3:N0} KB/s" -f (Split-Path $dst -Leaf), ($got/1MB), $sw.Elapsed.TotalSeconds, ($kb/$sw.Elapsed.TotalSeconds))
      if ($got -ne $size) { Write-Warning "收到 $got / $size 字节" }
      $null = RL $sp
    }
  }
  finally { if ($sp.IsOpen) { $sp.Close() }; $sp.Dispose() }
}
else {
  # ---- WiFi: 让板子连上, 开服务, 用 TCP 拉文件
  $sp = Open-Port $Port
  try {
    Start-Sleep -Milliseconds 300
    $sp.DiscardInBuffer(); $sp.Write("PING`r`n"); $null = RL $sp
    if ($WifiSsid) {
      $sp.DiscardInBuffer(); $sp.Write("WIFI $WifiSsid|$WifiPass`r`n")
      $t0 = Get-Date
      while (((Get-Date) - $t0).TotalSeconds -lt 30) {
        try { $l = RL $sp } catch { break }
        if ($l -match 'WIFI OK|WIFI FAIL') { Write-Host "  $l"; break }
      }
    }
    $sp.DiscardInBuffer(); $sp.Write("SRV $TcpPort`r`n")
    $t0 = Get-Date
    while (((Get-Date) - $t0).TotalSeconds -lt 8) {
      try { $l = RL $sp } catch { break }
      if ($l -match 'SRV on') { Write-Host "  $l"; break }
    }
  }
  finally { if ($sp.IsOpen) { $sp.Close() }; $sp.Dispose() }

  $c = New-Object System.Net.Sockets.TcpClient($BoardIP, $TcpPort)
  $c.NoDelay = $true
  $s = $c.GetStream(); $s.ReadTimeout = 20000; $s.WriteTimeout = 20000
  function TcpLine { $sb = New-Object System.Text.StringBuilder; while ($true) { $b = $s.ReadByte(); if ($b -lt 0 -or $b -eq 10) { break }; if ($b -ne 13) { [void]$sb.Append([char]$b) } }; return $sb.ToString() }

  if ($List) {
    $w = [System.Text.Encoding]::ASCII.GetBytes("LIST`n"); $s.Write($w, 0, $w.Length); $s.Flush()
    while ($true) {
      $l = TcpLine
      if ($l -match 'LIST_END') { break }
      if ($l) { Write-Host "  $l" }
    }
    $c.Close(); return
  }

  if (-not $Names) { $c.Close(); throw "需要 -Names 或 -List" }
  foreach ($name in ($Names -split '[,; ]+')) {
    if (-not $name) { continue }
    $w = [System.Text.Encoding]::ASCII.GetBytes("FILE $name`n"); $s.Write($w, 0, $w.Length); $s.Flush()
    $hdr = TcpLine
    if ($hdr -notmatch '^SIZE (\d+)') { throw "没有 SIZE: $hdr" }
    $size = [int]$Matches[1]
    $dst = Join-Path $outDir ([System.IO.Path]::GetFileName($name))
    $fs = [System.IO.File]::Create($dst)
    $buf = New-Object byte[] 65536
    $got = 0
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($got -lt $size) {
      $n = $s.Read($buf, 0, [Math]::Min($buf.Length, $size - $got))
      if ($n -le 0) { break }
      $fs.Write($buf, 0, $n); $got += $n
    }
    $fs.Dispose(); $sw.Stop()
    Write-Host ("  {0}: {1:N2} MB in {2:N1}s = {3:N0} KB/s" -f (Split-Path $dst -Leaf), ($got/1MB), $sw.Elapsed.TotalSeconds, (($got/1KB)/$sw.Elapsed.TotalSeconds))
    if ($got -ne $size) { Write-Warning "收到 $got / $size 字节" }
  }
  $c.Close()
}

# ------------------------------------------------------------------ 合成为 AVI + 音轨
if (-not $NoMux) {
  $mux = Join-Path $here "sd_rec_mux.ps1"
  if (Test-Path $mux) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File $mux -Dir $outDir
  } else {
    Write-Host "  (没有找到 sd_rec_mux.ps1, 跳过合成)"
  }
}
