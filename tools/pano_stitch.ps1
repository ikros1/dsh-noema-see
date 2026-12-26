<#
  pano_stitch.ps1 -- 用「一维投影互相关」实测相邻帧位移, 累积铺排成全景

  为什么用一维投影:
    云台是普通舵机 (无编码器/有回差), 实际每步角度与命令值不等, 而且逐帧变化。
    所以不能假设固定 px/度, 必须逐对测位移。水平位移最适合用「整列梯度能量的一维投影」
    做互相关 —— 比二维匹配快几百倍, 而且对逐帧曝光变化不敏感。

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\pano_stitch.ps1 -Dir ..\..\_local\captures\pano -Out pano.jpg -Rotate 90
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory=$true)][string]$Dir,
  [string]$Pattern = "PANO_*.JPG",
  [Parameter(Mandatory=$true)][string]$Out,
  [int]$Rotate = 90,
  [double]$MinNcc = 0.55,        # 低于此相关度就退回用中位步距
  [int]$WorkWidth = 800          # 分析用的宽度
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$files = @(Get-ChildItem -Path $Dir -File | Where-Object { $_.Name -match ('^' + ($Pattern -replace '\*', '.*') + '$') } | Sort-Object Name)
if ($files.Count -lt 2) { throw "帧数不足: $($files.Count)" }
Write-Host ("  帧数 {0}" -f $files.Count)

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

# 1D 投影: |水平梯度| 在竖直中段求和
function Project-Grad([System.Drawing.Bitmap]$bmp, [int]$tw) {
  $th = [int]($tw * $bmp.Height / $bmp.Width)
  $s = New-Object System.Drawing.Bitmap $tw, $th
  $g = [System.Drawing.Graphics]::FromImage($s)
  $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBilinear
  $g.DrawImage($bmp, 0, 0, $tw, $th); $g.Dispose()
  $y0 = [int]($th * 0.25); $y1 = [int]($th * 0.8)
  $prof = New-Object 'double[]' $tw
  for ($y = $y0; $y -lt $y1; $y++) {
    $prev = 0.0
    for ($x = 0; $x -lt $tw; $x++) {
      $c = $s.GetPixel($x, $y)
      $l = 0.299*$c.R + 0.587*$c.G + 0.114*$c.B
      if ($x -gt 0) { $prof[$x] += [Math]::Abs($l - $prev) }
      $prev = $l
    }
  }
  $sum = 0.0; $lum = 0.0
  for ($x = 0; $x -lt $tw; $x++) { $sum += $prof[$x] }
  for ($y = $y0; $y -lt $y1; $y += 3) { for ($x = 0; $x -lt $tw; $x += 3) { $c = $s.GetPixel($x,$y); $lum += 0.299*$c.R+0.587*$c.G+0.114*$c.B } }
  $s.Dispose()
  return @{ Prof = $prof; Lum = ($lum / ([Math]::Max(1,([Math]::Floor(($y1-$y0)/3) * [Math]::Floor($tw/3))))) ; W = $tw }
}

# 1D 归一化互相关
function Best-Shift([double[]]$A, [double[]]$B, [int]$maxD) {
  $w = $A.Length
  $best = 0; $bestScore = -2.0
  for ($d = -$maxD; $d -le $maxD; $d++) {
    $n = 0; $sa = 0.0; $sb = 0.0; $sab = 0.0; $saa = 0.0; $sbb = 0.0
    for ($x = 0; $x -lt $w; $x++) {
      $x2 = $x + $d
      if ($x2 -lt 0 -or $x2 -ge $w) { continue }
      $va = $A[$x]; $vb = $B[$x2]
      $sa += $va; $sb += $vb; $sab += $va*$vb; $saa += $va*$va; $sbb += $vb*$vb; $n++
    }
    if ($n -lt [int]($w*0.4)) { continue }
    $num = $n*$sab - $sa*$sb
    $den = [Math]::Sqrt(($n*$saa - $sa*$sa) * ($n*$sbb - $sb*$sb))
    if ($den -le 1e-9) { continue }
    $ncc = $num / $den
    if ($ncc -gt $bestScore) { $bestScore = $ncc; $best = $d }
  }
  return @{ Shift = $best; Ncc = $bestScore }
}

$frames = @(); $projs = @()
foreach ($f in $files) {
  $bmp = Load-Rotated $f.FullName $Rotate
  $frames += ,$bmp
  $projs += (Project-Grad $bmp $WorkWidth)
  Write-Host ("    分析 {0}" -f $f.Name)
}
$FW = $frames[0].Width; $FH = $frames[0].Height
$scale = $FW / $WorkWidth
$target = ($projs | ForEach-Object { $_.Lum } | Measure-Object -Average).Average

$shifts = @()
for ($i = 0; $i -lt $frames.Count - 1; $i++) {
  $r = Best-Shift $projs[$i].Prof $projs[$i+1].Prof ([int]($WorkWidth*0.95))
  $px = [Math]::Abs($r.Shift) * $scale
  $shifts += [pscustomobject]@{ i = $i; shiftThumb = $r.Shift; ncc = [math]::Round($r.Ncc,3); px = [math]::Round($px,0) }
  Write-Host ("    {0}->{1}: 位移 {2,4} (缩略) = {3,4} px  NCC={4:N3}" -f $i, ($i+1), $r.Shift, $px, $r.Ncc)
}

# 位移取中位数兜底, 并强制一致性 (方向应统一)
$good = @($shifts | Where-Object { $_.ncc -ge $MinNcc })
if ($good.Count -ge 3) { $medianPx = ($good | Measure-Object -Property px -Average).Average }
else { $medianPx = ($shifts | Measure-Object -Property px -Average).Average }
Write-Host ("  中位步距 {0:N0} px (相关度达标 {1}/{2})" -f $medianPx, $good.Count, $shifts.Count)

# 跳过"没动"的帧 (舵机死区/回差导致某些步进无效)
$keep = @(0)
for ($i = 1; $i -lt $frames.Count; $i++) {
  $s = $shifts[$i-1]
  $dx = if ($s.ncc -ge $MinNcc) { $s.px } else { $medianPx }
  if ($dx -lt 30) { Write-Host ("    跳过 F{0} (位移 <30px, 舵机没动)" -f ($i+1)); continue }
  $keep += $i
}
Write-Host ("  去重后保留 {0}/{1} 帧" -f $keep.Count, $frames.Count)
$x = New-Object 'double[]' $frames.Count
$x[0] = 0
for ($i = 1; $i -lt $frames.Count; $i++) {
  $s = $shifts[$i-1]
  $dx = if ($s.ncc -ge $MinNcc) { $s.px } else { $medianPx }
  if ($dx -lt 30) { $x[$i] = $x[$i-1]; continue }
  $x[$i] = $x[$i-1] + $dx
}
$totalW = [int]($x[$frames.Count-1] + $FW)
Write-Host ("  画布宽度 {0} px (总视角估计 {1:N0} 度)" -f $totalW, ($totalW / (1200/31.4)))

$barH = 46
$canvas = New-Object System.Drawing.Bitmap $totalW, ($FH + $barH)
$g = [System.Drawing.Graphics]::FromImage($canvas)
$g.Clear([System.Drawing.Color]::FromArgb(10,10,12))
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
foreach ($i in $keep) {
  $lum = $projs[$i].Lum
  $gain = if ($lum -gt 1) { [Math]::Max(0.75, [Math]::Min(1.35, $target / $lum)) } else { 1.0 }
  $rect = New-Object System.Drawing.Rectangle ([int]$x[$i]), 0, $FW, $FH
  if ([Math]::Abs($gain - 1.0) -gt 0.02) {
    $cm = New-Object System.Drawing.Imaging.ColorMatrix
    $cm.Matrix00 = $gain; $cm.Matrix11 = $gain; $cm.Matrix22 = $gain; $cm.Matrix33 = 1; $cm.Matrix44 = 1
    $ia = New-Object System.Drawing.Imaging.ImageAttributes
    $ia.SetColorMatrix($cm)
    $g.DrawImage($frames[$i], $rect, 0, 0, $FW, $FH, [System.Drawing.GraphicsUnit]::Pixel, $ia)
    $ia.Dispose()
  } else {
    $g.DrawImage($frames[$i], $rect)
  }
}
$font = New-Object System.Drawing.Font("Consolas", 20, [System.Drawing.FontStyle]::Bold)
$pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::FromArgb(120,120,130)), 2
$g.DrawLine($pen, 0, $FH, $totalW, $FH)
for ($i = 0; $i -lt $frames.Count; $i++) {
  $g.DrawLine($pen, [int]$x[$i], $FH, [int]$x[$i], ($FH + 10))
  $g.DrawString(("F{0}" -f ($i+1)), $font, [System.Drawing.Brushes]::Gainsboro, ([int]$x[$i] + 6), ($FH + 10))
}
$outPath = if ([System.IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $Dir $Out }
$canvas.Save($outPath, [System.Drawing.Imaging.ImageFormat]::Jpeg)
$g.Dispose(); $canvas.Dispose()
foreach ($f in $frames) { $f.Dispose() }
Write-Host ("  输出 {0} ({1}x{2}, {3:N1} MB)" -f $outPath, $totalW, ($FH+$barH), ((Get-Item $outPath).Length/1MB))
$shifts | Export-Csv (Join-Path $Dir "stitch_shifts.csv") -NoTypeInformation -Encoding UTF8
