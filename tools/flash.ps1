<#
  flash.ps1  --  编译并烧录 xiao_cam 固件到 XIAO ESP32S3 Sense

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -Port COM6
    powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -BuildOnly
    powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -Sketch ..\firmware\xiao_cam

  依赖: 本机已装 Arduino IDE 2.x 的 esp32 core 2.0.11 (含 esp32-camera 预编译库)
#>
[CmdletBinding()]
param(
  [string]$Port = "COM6",
  [string]$Sketch = "",
  [switch]$BuildOnly
)

$ErrorActionPreference = "Stop"

# ---- 找 arduino-cli ----
$candidates = @(
  "C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe",
  "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
)
$acli = $null
foreach ($c in $candidates) { if (Test-Path $c) { $acli = $c; break } }
if (-not $acli) {
  $cmd = Get-Command arduino-cli -ErrorAction SilentlyContinue
  if ($cmd) { $acli = $cmd.Source }
}
if (-not $acli) { throw "找不到 arduino-cli.exe (装一个 Arduino IDE 2.x 即可)" }
Write-Host "arduino-cli : $acli"

# ---- 路径 ----
$here = Split-Path -Parent $PSCommandPath
$root = [System.IO.Path]::GetFullPath((Join-Path $here ".."))
if (-not $Sketch) { $Sketch = Join-Path $root "firmware\xiao_cam" }
$Sketch = [System.IO.Path]::GetFullPath($Sketch)
$build  = Join-Path $root "..\_local\build\esp32\build"
if (-not (Test-Path $build)) { $null = New-Item -ItemType Directory -Force -Path $build }

$fqbn = "esp32:esp32:XIAO_ESP32S3:PSRAM=opi,FlashSize=8M,PartitionScheme=default_8MB,USBMode=hwcdc,CDCOnBoot=default"
Write-Host "sketch      : $Sketch"
Write-Host "fqbn        : $fqbn"
Write-Host ""

# ---- 编译 ----
Write-Host "=== compile ===" -ForegroundColor Cyan
& $acli compile --fqbn $fqbn --build-path $build --warnings none --no-color $Sketch
if ($LASTEXITCODE -ne 0) { throw "编译失败 (exit $LASTEXITCODE)" }

if ($BuildOnly) { Write-Host "`n仅编译, 产物在 $build" -ForegroundColor Yellow; return }

# ---- 烧录 ----
Write-Host "`n=== upload -> $Port ===" -ForegroundColor Cyan
& $acli upload -p $Port -b $fqbn --input-dir $build --no-color
if ($LASTEXITCODE -ne 0) { throw "烧录失败 (exit $LASTEXITCODE). 试着按住 BOOT 再点 RESET, 然后重跑" }

Write-Host "`n完成. 等 2 秒后可以用 snap.ps1 抓图:" -ForegroundColor Green
Write-Host "  powershell -NoProfile -ExecutionPolicy Bypass -File `"$here\snap.ps1`" -Port $Port"
