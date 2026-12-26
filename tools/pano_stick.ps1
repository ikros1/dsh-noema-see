<#
  pano_stick.ps1 -- 按角度把一组扫视照片拼成真正的全景条幅

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\pano_stick.ps1 -Dir ..\..\_local\captures\pano -Out pano_t105.jpg -PanStart 10 -PanStep 10 -Rotate 90

  做法:
    1. 每帧先按 -Rotate 摆正（相机侧装时是 90）
    2. 用相邻帧的灰度互相关测出「每度多少像素」，再反推水平视场
    3. 以 x = (pan - PanStart) * pxPerDeg 放置每帧，边缘线性羽化做无缝融合
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory=$true)][string]$Dir,
  [string]$Pattern = "PANO_*.JPG",
  [Parameter(Mandatory=$true)][string]$Out,
  [double]$PanStart = 10,
  [double]$PanStep = 10,
  [int]$Rotate = 90,
  [double]$Feather = 0.22,      # 羽化宽度占帧宽比例
  [int]$Measure = 1             # 是否实测 px/度 (0=跳过, 用 -PxPerDeg)
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$files = @(Get-ChildItem -Path $Dir -Filter $Pattern | Sort-Object Name)
if ($files.Count -lt 2) { throw "帧数不足: $($files.Count)" }
Write-Host ("  帧数 {0}, 首帧 {1}" -f $files.Count, $files[0].Name)

# ---------- 载入并摆正 ----------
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

# ---------- 灰度缩略, 用于测位移 ----------
function Thumb-Rows([System.Drawing.Bitmap]$bmp, [int]$tw) {
  $th = [int]($tw * $bmp.Height / $bmp.Width)
  $s = New-Object System.Drawing.Bitmap $tw, $th
  $g = [System.Drawing.Graphics]::FromImage($s)
  $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBilinear
  $g.DrawImage($bmp, 0, 0, $tw, $th)
  $g.Dispose()
  $rows = New-Object System.Collections.Generic.List[object]
  for ($y = 0; $y -lt $th; $y++) {
    $row = New-Object 'double[]' $tw
    for ($x = 0; $x -lt $tw; $x++) {
      $c = $s.GetPixel($x, $y)
      $row[$x] = 0.299 * $c.R + 0.587 * $c.G + 0.114 * $c.B
    }
    $rows.Add($row)
  }
  $s.Dispose()
  return ,($rows -as [object[]])
}

# ---------- 测 px/deg ----------
$frame0 = Load-Rotated $files[0].FullName $Rotate
$FW = $frame0.Width; $FH = $frame0.Height
$frame0.Dispose()
Write-Host ("  摆正后帧尺寸 {0}x{1}" -f $FW, $FH)

$pxPerDeg = 0.0
if ($Measure -eq 1) {
  $TW = 360
  $a = Load-Rotated $files[0].FullName $Rotate
  $b = Load-Rotated $files[1].FullName $Rotate
  $rowsA = Thumb-Rows $a $TW
  $rowsB = Thumb-Rows $b $TW
  $a.Dispose(); $b.Dispose()
  $h = $rowsA.Count; $w = $rowsA[0].Length
  $maxD = [int]($w * 0.45)
  $best = 0; $bestErr = [double]::MaxValue
  foreach ($d in -$maxD..$maxD) {
    $err = 0.0; $cnt = 0
    for ($y = [int]($h*0.25); $y -lt [int]($h*0.75); $y += 2) {
      for ($x = [int]($w*0.3); $x -lt [int]($w*0.7); $x += 2) {
        $x2 = $x + $d
        if ($x2 -lt 0 -or $x2 -ge $w) { continue }
        $err += [Math]::Abs($rowsA[$y][$x] - $rowsB[$y][$x2]); $cnt++
      }
    }
    if ($cnt -gt 50) { $err = $err / $cnt; if ($err -lt $bestErr) { $bestErr = $err; $best = $d } }
  }
  $pxPerDeg = [Math]::Abs($best) * $FW / $TW / [Math]::Abs($PanStep)
  Write-Host ("  互相关: 位移 {0} 缩略像素 (SAD={1:N2}) -> {2:N2} px/度" -f $best, $bestErr, $pxPerDeg)
  Write-Host ("  水平视场 {0:N1} 度, 相邻重叠 {1:N0}%" -f ($FW / $pxPerDeg), ((1 - ($pxPerDeg * $PanStep / $FW)) * 100))
} else {
  $pxPerDeg = $FW / 40.0
  Write-Host ("  未实测, 假定 40 度视场 -> {0:N2} px/度" -f $pxPerDeg)
}
if ($pxPerDeg -lt 3 -or $pxPerDeg -gt 200) { throw "px/度 异常: $pxPerDeg" }

# ---------- 拼图 ----------
$pans = @()
for ($i = 0; $i -lt $files.Count; $i++) { $pans += ($PanStart + $i * $PanStep) }
$totalW = [int](($PanStart + ($files.Count - 1) * $PanStep - $PanStart) * $pxPerDeg + $FW)
$canvas = New-Object System.Drawing.Bitmap $totalW, $FH
$g = [System.Drawing.Graphics]::FromImage($canvas)
$g.Clear([System.Drawing.Color]::Black)
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceOver

$featherPx = [int]($FW * $Feather)
for ($i = 0; $i -lt $files.Count; $i++) {
  $frame = Load-Rotated $files[$i].FullName $Rotate
  $x = [int](($pans[$i] - $PanStart) * $pxPerDeg)

  # 左右两侧做 alpha 渐变, 中间不透明
  $mask = New-Object System.Drawing.Bitmap $FW, $FH
  $mg = [System.Drawing.Graphics]::FromImage($mask)
  $mg.Clear([System.Drawing.Color]::Transparent)
  $brush = New-Object System.Drawing.Drawing2D.LinearGradientBrush `
    (New-Object System.Drawing.Point 0,0), (New-Object System.Drawing.Point $FW,0), `
    ([System.Drawing.Color]::FromArgb(0,255,255,255)), ([System.Drawing.Color]::White)
  $blend = New-Object System.Drawing.Drawing2D.ColorBlend 3
  $blend.Colors = @(
    [System.Drawing.Color]::FromArgb($(if ($i -eq 0) { 255 } else { 0 }),255,255,255),
    [System.Drawing.Color]::White,
    [System.Drawing.Color]::FromArgb($(if ($i -eq $files.Count-1) { 255 } else { 0 }),255,255,255))
  $blend.Positions = [single[]]@(0.0, 0.5, 1.0)
  $brush.InterpolationColors = $blend
  $mg.FillRectangle($brush, 0, 0, $FW, $FH)
  $brush.Dispose(); $mg.Dispose()

  # 用 mask 的 alpha 把帧贴上去
  $tmp = New-Object System.Drawing.Bitmap $FW, $FH
  $tg = [System.Drawing.Graphics]::FromImage($tmp)
  $tg.DrawImage($frame, 0, 0, $FW, $FH)
  $tg.Dispose()
  # 逐列写入 (列 alpha 由 mask 决定)
  for ($cx = 0; $cx -lt $FW; $cx += 1) {
    $alpha = $mask.GetPixel($cx, [int]($FH/2)).A / 255.0
    $ax = $x + $cx
    if ($ax -lt 0 -or $ax -ge $totalW) { continue }
    if ($alpha -ge 0.999) {
      $clip = New-Object System.Drawing.Rectangle $cx, 0, 1, $FH
      $g.DrawImage($tmp, (New-Object System.Drawing.Rectangle $ax, 0, 1, $FH), $clip, [System.Drawing.GraphicsUnit]::Pixel)
    } elseif ($alpha -gt 0.01) {
      $cc = New-Object System.Drawing.Imaging.ColorMatrix
      $cc.Matrix00 = 1; $cc.Matrix11 = 1; $cc.Matrix22 = 1; $cc.Matrix33 = $alpha; $cc.Matrix44 = 1
      $attr = New-Object System.Drawing.Imaging.ImageAttributes
      $attr.SetColorMatrix($cc)
      $clip = New-Object System.Drawing.Rectangle $cx, 0, 1, $FH
      $g.DrawImage($tmp, (New-Object System.Drawing.Rectangle $ax, 0, 1, $FH), 0, 0, 1, $FH, [System.Drawing.GraphicsUnit]::Pixel, $attr)
      $attr.Dispose()
    }
  }
  $tmp.Dispose(); $mask.Dispose(); $frame.Dispose()
  if (($i % 4) -eq 0) { Write-Host ("    贴第 {0}/{1} 帧 (pan={2})" -f ($i+1), $files.Count, $pans[$i]) }
}

$outPath = if ([System.IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $Dir $Out }
$canvas.Save($outPath, [System.Drawing.Imaging.ImageFormat]::Jpeg)
$g.Dispose(); $canvas.Dispose()
Write-Host ("  全景: {0}  ({1}x{2}, {3:N1} MB)" -f $outPath, $totalW, $FH, ((Get-Item $outPath).Length/1MB))
