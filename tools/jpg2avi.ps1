<#
  jpg2avi.ps1 -- 把一堆 JPG 合成一个 MJPEG AVI（云台扫视回放用）

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\jpg2avi.ps1 -Dir ..\..\_local\captures\explore -Out ..\..\_local\captures\explore\sweep.avi -Fps 2
    powershell ... -Pattern "S*.JPG" -Fps 3
#>
[CmdletBinding()]
param(
  [string]$Dir = "",
  [string]$Out = "",
  [string]$Pattern = "*.JPG",
  [double]$Fps = 2.0,
  [int]$Width = 0,
  [int]$Height = 0
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

if (-not $Dir) { $Dir = Join-Path (Split-Path -Parent $PSCommandPath) "..\..\_local\captures\explore" }
$files = Get-ChildItem -Path $Dir -Filter $Pattern | Sort-Object Name
if ($files.Count -eq 0) { throw "在 $Dir 下没找到 $Pattern" }
if (-not $Out) { $Out = Join-Path $Dir "slideshow.avi" }

# 先解码成 JPEG 字节 + 取尺寸
$frames = @()
$w = $Width; $h = $Height
foreach ($f in $files) {
  $b = [System.IO.File]::ReadAllBytes($f.FullName)
  if ($w -eq 0 -or $h -eq 0) {
    $ms = New-Object System.IO.MemoryStream(,$b)
    $img = [System.Drawing.Image]::FromStream($ms)
    $w = $img.Width; $h = $img.Height
    $img.Dispose(); $ms.Dispose()
  }
  $frames += [pscustomobject]@{ Name = $f.Name; Buf = $b }
}
"帧数: $($frames.Count)  尺寸: ${w}x${h}  帧率: $Fps"

$fs = [System.IO.File]::Create($Out)
$bw = New-Object System.IO.BinaryWriter($fs)
function W4CC($s) { $bw.Write([System.Text.Encoding]::ASCII.GetBytes($s)) }

W4CC 'RIFF'; $posRiff = $fs.Position; $bw.Write([int]0); W4CC 'AVI '
W4CC 'LIST'; $posHdrl = $fs.Position; $bw.Write([int]0); W4CC 'hdrl'

W4CC 'avih'; $bw.Write([int]56)
$posAvih = $fs.Position
$bw.Write([int][Math]::Round(1000000.0 / $Fps)); $bw.Write([int]0); $bw.Write([int]0)
$bw.Write([int]0x110); $bw.Write([int]$frames.Count); $bw.Write([int]0); $bw.Write([int]1)
$bw.Write([int]($frames[0].Buf.Length)); $bw.Write([int]$w); $bw.Write([int]$h)
$bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)

W4CC 'LIST'; $posStrl = $fs.Position; $bw.Write([int]0); W4CC 'strl'
W4CC 'strh'; $bw.Write([int]56)
W4CC 'vids'; W4CC 'MJPG'
$bw.Write([int]0); $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int]0)
$bw.Write([int]1000); $bw.Write([int][Math]::Round($Fps * 1000)); $bw.Write([int]0)
$bw.Write([int]$frames.Count); $bw.Write([int]($frames[0].Buf.Length))
$bw.Write([int]-1); $bw.Write([int]0)
$bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int16][Math]::Min($w,32767)); $bw.Write([int16][Math]::Min($h,32767))
W4CC 'strf'; $bw.Write([int]40)
$bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]$h)
$bw.Write([int16]1); $bw.Write([int16]24); W4CC 'MJPG'
$bw.Write([int]($w * $h * 3)); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)
$strlEnd = $fs.Position
$hdrlEnd = $fs.Position

W4CC 'LIST'; $posMovi = $fs.Position; $bw.Write([int]0); W4CC 'movi'
$moviFourCC = $fs.Position - 4
$idx = @()
foreach ($fr in $frames) {
  $off = $fs.Position - $moviFourCC
  W4CC '00dc'; $bw.Write([int]$fr.Buf.Length); $bw.Write($fr.Buf)
  if ($fr.Buf.Length % 2 -ne 0) { $bw.Write([byte]0) }
  $idx += [pscustomobject]@{ Off = $off; Len = $fr.Buf.Length }
}
$moviEnd = $fs.Position
$moviSize = $moviEnd - $posMovi - 4
if ($moviSize % 2 -ne 0) { $bw.Write([byte]0); $moviSize++ }
W4CC 'idx1'; $bw.Write([int](16 * $idx.Count))
foreach ($it in $idx) {
  W4CC '00dc'; $bw.Write([int]0x10); $bw.Write([int]$it.Off); $bw.Write([int]$it.Len)
}
$end = $fs.Position
$fs.Position = $posRiff; $bw.Write([int]($end - 8))
$fs.Position = $posHdrl; $bw.Write([int]($hdrlEnd - $posHdrl - 4))
$fs.Position = $posStrl; $bw.Write([int]($strlEnd - $posStrl - 4))
$fs.Position = $posMovi; $bw.Write([int]$moviSize)
$fs.Position = $end
$bw.Flush(); $bw.Dispose(); $fs.Dispose()
"-> $Out  ($([math]::Round((Get-Item $Out).Length/1MB,2)) MB)"
