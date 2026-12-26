<#
  pano_strip.ps1 -- 按角度拼「全景条幅」(中央带铺排, 亮度归一化, 带角度刻度)

  关键: 不再靠互相关自动测 px/度 (舵机步进不可重复 + AE 抖动会让匹配失效),
  改用光学的确定值:
    镜头 f=4.8mm, 1/4" 传感器 (OV2640, 有效 3.6 x 2.7 mm)
    转 90 度摆正后, 画面宽 1200px 对应传感器竖直方向 -> VFOV = 2*atan(2.7/(2*4.8)) = 31.4 度
    => 1200 / 31.4 = 38.2 px/度

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\pano_strip.ps1 -Dir ..\..\_local\captures\pano -Out pano_t105.jpg -PanStart 10 -PanStep 10 -Rotate 90
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory=$true)][string]$Dir,
  [string]$Pattern = "PANO_*.JPG",
  [Parameter(Mandatory=$true)][string]$Out,
  [double]$PanStart = 10,
  [double]$PanStep = 10,
  [int]$Rotate = 90,
  [double]$PxPerDeg = 0,        # 0 = 用光学计算值
  [int]$Normalize = 1,          # 亮度归一化
  [int]$TickEvery = 20          # 刻度间隔(度)
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$files = @(Get-ChildItem -Path (Join-Path $Dir $Pattern) -File | Sort-Object Name)
if ($files.Count -lt 2) { throw "帧数不足: $($files.Count)" }

function Load-Rotated([string]$path, [int]$rot) {
  $src = [System.Drawing.Bitmap]::FromFile($path)
  if ($rot -eq 0) { return $src }
  if ($rot -eq 90 -or $rot -eq 270) { $dw = $src.Height; $dh = $src.Width } else { $dw = $src.Width; $dh = $src.Height }
  $dst = New-Object System.Drawing.Bitmap $dw, $dh
  $g = [System.Drawing.Graphics]::FromImage($dst)
  $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
  switch ($rot) {
    90  { $g.TranslateTransform($dw, 0); $g.RotateTransform(90) }
    180 { $g.TranslateTransform($dw, $dh); $g.RotateTransform(180) }
    270 { $g.TranslateTransform(0, $dh); $g.RotateTransform(270) }
  }
  $g.DrawImage($src, 0, 0, $src.Width, $src.Height)
  $g.Dispose(); $src.Dispose()
  return $dst
}

# 先全部摆正, 顺便算平均亮度
$frames = @()
foreach ($f in $files) {
  $bmp = Load-Rotated $f.FullName $Rotate
  $sum = 0.0; $n = 0
  for ($y = 0; $y -lt $bmp.Height; $y += 40) {
    for ($x = 0; $x -lt $bmp.Width; $x += 40) {
      $c = $bmp.GetPixel($x, $y); $sum += 0.299*$c.R + 0.587*$c.G + 0.114*$c.B; $n++
    }
  }
  $frames += [pscustomobject]@{ Bmp = $bmp; Lum = ($sum / $n) }
}
$FW = $frames[0].Bmp.Width; $FH = $frames[0].Bmp.Height
$target = ($frames | Measure-Object -Property Lum -Average).Average
if ($PxPerDeg -le 0) { $PxPerDeg = $FW / 31.4 }

$totalW = [int](($files.Count - 1) * $PanStep * $PxPerDeg + $FW)
$barH = 46
$canvas = New-Object System.Drawing.Bitmap $totalW, ($FH + $barH)
$g = [System.Drawing.Graphics]::FromImage($canvas)
$g.Clear([System.Drawing.Color]::FromArgb(12,12,14))
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality

for ($i = 0; $i -lt $frames.Count; $i++) {
  $pan = $PanStart + $i * $PanStep
  $x = [int](($pan - $PanStart) * $PxPerDeg)
  if ($Normalize -eq 1 -and $frames[$i].Lum -gt 1) {
    $gain = [Math]::Max(0.75, [Math]::Min(1.35, $target / $frames[$i].Lum))
    if ([Math]::Abs($gain - 1.0) -gt 0.02) {
      $cm = New-Object System.Drawing.Imaging.ColorMatrix
      $cm.Matrix00 = $gain; $cm.Matrix11 = $gain; $cm.Matrix22 = $gain; $cm.Matrix33 = 1; $cm.Matrix44 = 1
      $ia = New-Object System.Drawing.Imaging.ImageAttributes
      $ia.SetColorMatrix($cm)
      $rect = New-Object System.Drawing.Rectangle $x, 0, $FW, $FH
      $g.DrawImage($frames[$i].Bmp, $rect, 0, 0, $FW, $FH, [System.Drawing.GraphicsUnit]::Pixel, $ia)
      $ia.Dispose()
    } else {
      $g.DrawImage($frames[$i].Bmp, $x, 0, $FW, $FH)
    }
  } else {
    $g.DrawImage($frames[$i].Bmp, $x, 0, $FW, $FH)
  }
}

# 角度刻度条
$font = New-Object System.Drawing.Font("Consolas", 18, [System.Drawing.FontStyle]::Bold)
$pen  = New-Object System.Drawing.Pen ([System.Drawing.Color]::FromArgb(90,90,100)), 2
$g.DrawLine($pen, 0, $FH, $totalW, $FH)
$lastPan = $PanStart + ($frames.Count - 1) * $PanStep
for ($a = $PanStart; $a -le $lastPan; $a += $TickEvery) {
  $tx = [int](($a - $PanStart) * $PxPerDeg)
  $g.DrawLine($pen, $tx, $FH, $tx, ($FH + 12))
  $g.DrawString(("{0}" -f $a), $font, [System.Drawing.Brushes]::Gainsboro, ($tx + 4), ($FH + 12))
}
$g.DrawString(("pan 10..170  1px = {0:N2}deg  ({1}x{2})" -f (1.0/$PxPerDeg), $totalW, $FH), $font, [System.Drawing.Brushes]::DimGray, 8, ($FH + 12))

$outPath = if ([System.IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $Dir $Out }
$canvas.Save($outPath, [System.Drawing.Imaging.ImageFormat]::Jpeg)
$g.Dispose(); $canvas.Dispose()
foreach ($fr in $frames) { $fr.Bmp.Dispose() }
Write-Host ("  全景: {0} ({1}x{2}, {3:N1} MB)  px/度={4:N2}" -f $outPath, $totalW, ($FH+$barH), ((Get-Item $outPath).Length/1MB), $PxPerDeg)
