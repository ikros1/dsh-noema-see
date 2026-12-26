<#
  sd_rec_mux.ps1 -- 把板子录的 .MJV(视频) + .MJA(音频) 合成一个带音轨的 AVI，同时导出 WAV

  .MJV 格式: "MJV1" + 重复{ u32 jpegLen, u32 ptsMs, jpeg }
  .MJA 格式: "MJA1" + 重复{ u32 pcmLen,  u32 ptsMs, pcm16le }

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_mux.ps1 -Dir ..\..\_local\captures\sd_rec
    powershell -NoProfile -ExecutionPolicy Bypass -File .\sd_rec_mux.ps1 -Video X.MJV -Audio X.MJA
#>
[CmdletBinding()]
param(
  [string]$Dir = "",
  [string]$Video = "",
  [string]$Audio = "",
  [int]$SampleRate = 16000,
  [double]$HighPassHz = 30,
  [double]$GainDb = 0,
  [int]$Rotate = 0
)

$ErrorActionPreference = "Stop"

function Read-Records([string]$path, [string]$magic) {
  $b = [System.IO.File]::ReadAllBytes($path)
  if ($b.Length -lt 8) { throw "$path 太短" }
  $m = [System.Text.Encoding]::ASCII.GetString($b, 0, 4)
  if ($m -ne $magic) { throw "$path 头部不是 $magic (是 $m)" }
  $list = New-Object 'System.Collections.Generic.List[object]'
  $p = 4
  while ($p + 8 -le $b.Length) {
    $len = [System.BitConverter]::ToUInt32($b, $p)
    $pts = [System.BitConverter]::ToUInt32($b, $p + 4)
    $p += 8
    if ($p + $len -gt $b.Length) { break }
    $list.Add([pscustomobject]@{ Len = [int]$len; Pts = $pts; Off = $p; Buf = $b })
    $p += $len
  }
  return $list
}

function Write-FourCC($bw, $s) { $bw.Write([System.Text.Encoding]::ASCII.GetBytes($s)) }

# ---------------------------------------------------------------- 找文件对
if (-not $Dir) { $Dir = Join-Path (Split-Path -Parent $PSCommandPath) "..\..\_local\captures\sd_rec" }
$pairs = @()
if ($Video -and $Audio) {
  $pairs += [pscustomobject]@{ V = $Video; A = $Audio }
} else {
  $vids = Get-ChildItem -Path $Dir -Filter "*.MJV" -ErrorAction SilentlyContinue | Sort-Object Name
  foreach ($v in $vids) {
    # V0001.MJV 对应 A0001.MJA (同序号, 不同前缀)
    $idxPart = $v.BaseName.Substring(1)
    $a = Join-Path $Dir ("A" + $idxPart + ".MJA")
    $pairs += [pscustomobject]@{ V = $v.FullName; A = $(if (Test-Path $a) { $a } else { $null }) }
  }
}
if ($pairs.Count -eq 0) { throw "在 $Dir 下没找到 .MJV 文件" }

foreach ($pair in $pairs) {
  Write-Host ("=== {0}" -f (Split-Path $pair.V -Leaf))
  $vrec = Read-Records $pair.V "MJV1"
  $arec = if ($pair.A -and (Test-Path $pair.A)) { Read-Records $pair.A "MJA1" } else { @() }
  if ($vrec.Count -eq 0) { Write-Warning "没有视频帧"; continue }

  # 取第一帧的 JPEG 尺寸 (用 System.Drawing 解, 比手撸 SOF 稳)
  $first = $vrec[0]
  $w = 0; $h = 0
  try {
    Add-Type -AssemblyName System.Drawing -ErrorAction SilentlyContinue
    $ms = New-Object System.IO.MemoryStream
    $ms.Write($first.Buf, $first.Off, $first.Len)
    $ms.Position = 0
    $img = [System.Drawing.Image]::FromStream($ms)
    $w = $img.Width; $h = $img.Height
    $img.Dispose(); $ms.Dispose()
  } catch { }
  if ($w -eq 0 -or $h -eq 0) { $w = 1600; $h = 1200; Write-Warning "JPEG 尺寸解析失败, 按 1600x1200 处理" }

  # 画面旋转: 相机模组侧装时用 -Rotate 90/180/270 把成片摆正 (会重新编码这些帧)
  $rot = $Rotate
  if ($rot -ne 0) {
    Write-Host ("  旋转 {0} 度 (重新编码 {1} 帧, 稍慢)" -f $rot, $vrec.Count)
    for ($ri = 0; $ri -lt $vrec.Count; $ri++) {
      $rg = $vrec[$ri]
      $msr = New-Object System.IO.MemoryStream
      $msr.Write($rg.Buf, $rg.Off, $rg.Len); $msr.Position = 0
      $src = [System.Drawing.Image]::FromStream($msr)
      $nw = $src.Width; $nh = $src.Height
      if ($rot -eq 90 -or $rot -eq 270) { $dw = $nh; $dh = $nw } else { $dw = $nw; $dh = $nh }
      $dstb = New-Object System.Drawing.Bitmap $dw, $dh
      $g2 = [System.Drawing.Graphics]::FromImage($dstb)
      $g2.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
      switch ($rot) {
        90  { $g2.TranslateTransform($dw, 0); $g2.RotateTransform(90) }
        180 { $g2.TranslateTransform($dw, $dh); $g2.RotateTransform(180) }
        270 { $g2.TranslateTransform(0, $dh); $g2.RotateTransform(270) }
      }
      $g2.DrawImage($src, 0, 0, $nw, $nh)
      $g2.Dispose(); $src.Dispose(); $msr.Dispose()
      $oms = New-Object System.IO.MemoryStream
      $enc = [System.Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' }
      $ep = New-Object System.Drawing.Imaging.EncoderParameters 1
      $ep.Param[0] = New-Object System.Drawing.Imaging.EncoderParameter([System.Drawing.Imaging.Encoder]::Quality, [long]88)
      $dstb.Save($oms, $enc, $ep)
      $dstb.Dispose()
      $vrec[$ri] = [pscustomobject]@{ Len = [int]$oms.Length; Pts = $rg.Pts; Off = 0; Buf = $oms.ToArray() }
      $oms.Dispose()
    }
    $w = if ($rot -eq 90 -or $rot -eq 270) { 1200 } else { $w }
    $h = if ($rot -eq 90 -or $rot -eq 270) { 1600 } else { $h }
  }

  $vFirst = $vrec[0].Pts; $vLast = $vrec[$vrec.Count - 1].Pts
  $span = [Math]::Max(($vLast - $vFirst) / 1000.0, 0.001)
  $fps = [Math]::Max(1.0, ($vrec.Count - 1) / $span)
  # ---- 音频预处理: PDM 有很大直流偏置 + 低频哼声, 这里做一阶高通 + 可选增益
  $aExp = [Math]::Exp(-2.0 * [Math]::PI * $HighPassHz / $SampleRate)
  $gain = [Math]::Pow(10.0, $GainDb / 20.0)
  $prevIn = 0.0; $prevOut = 0.0
  foreach ($r in $arec) {
    $nb = New-Object byte[] $r.Len
    for ($i = 0; $i -lt $r.Len; $i += 2) {
      $x = [System.BitConverter]::ToInt16($r.Buf, $r.Off + $i)
      $y = $aExp * ($prevOut + $x - $prevIn)
      $prevIn = [double]$x; $prevOut = $y
      $o = [int][Math]::Round($y * $gain)
      if ($o -gt 32767) { $o = 32767 } elseif ($o -lt -32768) { $o = -32768 }
      $nb[$i] = [byte]($o -band 0xFF); $nb[$i + 1] = [byte](($o -shr 8) -band 0xFF)
    }
    $r | Add-Member -NotePropertyName PBuf -NotePropertyValue $nb -Force
  }

  $aBytes = 0; foreach ($r in $arec) { $aBytes += $r.Len }
  Write-Host ("  视频 {0} 帧 {1}x{2} 跨度 {3:N2}s -> {4:N2} fps  |  音频 {5} 块 {6:N1} KB ({7:N1}s)" -f `
      $vrec.Count, $w, $h, $span, $fps, $arec.Count, ($aBytes/1KB), ($aBytes / ($SampleRate*2.0)))

  $aviPath = [System.IO.Path]::ChangeExtension($pair.V, ".avi")
  $fs = [System.IO.File]::Create($aviPath)
  $bw = New-Object System.IO.BinaryWriter($fs)

  # ---- RIFF
  Write-FourCC $bw "RIFF"; $posRiff = $fs.Position; $bw.Write([int]0); Write-FourCC $bw "AVI "

  # ---- LIST hdrl
  Write-FourCC $bw "LIST"; $posHdrl = $fs.Position; $bw.Write([int]0); Write-FourCC $bw "hdrl"

  # avih (2 streams)
  Write-FourCC $bw "avih"; $bw.Write([int]56)
  $posAvih = $fs.Position
  $bw.Write([int][Math]::Round(1000000.0 / $fps))
  $bw.Write([int]0)                        # maxBytesPerSec
  $bw.Write([int]0)
  $bw.Write([int]0x110)                    # HASINDEX | ISINTERLEAVED
  $bw.Write([int]$vrec.Count)              # totalFrames
  $bw.Write([int]0)
  $bw.Write([int]2)                        # streams
  $bw.Write([int]0)
  $bw.Write([int]$w); $bw.Write([int]$h)
  $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)

  # ---- stream 0: video
  Write-FourCC $bw "LIST"; $posStrl0 = $fs.Position; $bw.Write([int]0); Write-FourCC $bw "strl"
  Write-FourCC $bw "strh"; $bw.Write([int]56)
  $posStrh0 = $fs.Position
  Write-FourCC $bw "vids"; Write-FourCC $bw "MJPG"
  $bw.Write([int]0); $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int]0)
  $bw.Write([int]1000); $bw.Write([int][Math]::Round($fps * 1000)); $bw.Write([int]0)
  $bw.Write([int]$vrec.Count); $bw.Write([int]$first.Len); $bw.Write([int]-1); $bw.Write([int]0)
  $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int16][Math]::Min($w,32767)); $bw.Write([int16][Math]::Min($h,32767))
  Write-FourCC $bw "strf"; $bw.Write([int]40)
  $bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]$h)
  $bw.Write([int16]1); $bw.Write([int16]24); Write-FourCC $bw "MJPG"
  $bw.Write([int]($w * $h * 3)); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)
  $strl0End = $fs.Position

  # ---- stream 1: audio (PCM)
  Write-FourCC $bw "LIST"; $posStrl1 = $fs.Position; $bw.Write([int]0); Write-FourCC $bw "strl"
  Write-FourCC $bw "strh"; $bw.Write([int]56)
  $posStrh1 = $fs.Position
  Write-FourCC $bw "auds"; $bw.Write([int]0)
  $bw.Write([int]0); $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int]0)
  $bw.Write([int]2)                            # scale = block align
  $bw.Write([int]($SampleRate * 2))            # rate  = bytes per second
  $bw.Write([int]0)
  $bw.Write([int]($aBytes / 2))                # length = samples
  $bw.Write([int]4096); $bw.Write([int]-1); $bw.Write([int]2)
  $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int16]0); $bw.Write([int16]0)
  Write-FourCC $bw "strf"; $bw.Write([int]16)
  $bw.Write([int16]1); $bw.Write([int16]1); $bw.Write([int]$SampleRate)
  $bw.Write([int]($SampleRate * 2)); $bw.Write([int16]2); $bw.Write([int16]16)
  $strl1End = $fs.Position

  $hdrlEnd = $fs.Position

  # ---- LIST movi + 交织写入
  Write-FourCC $bw "LIST"; $posMovi = $fs.Position; $bw.Write([int]0); Write-FourCC $bw "movi"
  $moviFourCC = $fs.Position - 4
  $idx = New-Object 'System.Collections.Generic.List[object]'

  # 按 pts 归并
  $entries = @()
  foreach ($r in $vrec) { $entries += [pscustomobject]@{ Kind='v'; Pts=$r.Pts; Rec=$r } }
  foreach ($r in $arec) { $entries += [pscustomobject]@{ Kind='a'; Pts=$r.Pts; Rec=$r } }
  $entries = $entries | Sort-Object -Property Pts

  foreach ($e in $entries) {
    $off = $fs.Position - $moviFourCC
    if ($e.Kind -eq 'v') {
      Write-FourCC $bw "00dc"; $bw.Write([int]$e.Rec.Len)
      $bw.Write($e.Rec.Buf, $e.Rec.Off, $e.Rec.Len)
      if ($e.Rec.Len % 2 -ne 0) { $bw.Write([byte]0) }
      $idx.Add([pscustomobject]@{ Id='00dc'; Off=$off; Len=$e.Rec.Len; Flags=0x10 })
    } else {
      Write-FourCC $bw "01wb"; $bw.Write([int]$e.Rec.Len)
      $bw.Write($e.Rec.PBuf, 0, $e.Rec.Len)
      if ($e.Rec.Len % 2 -ne 0) { $bw.Write([byte]0) }
      $idx.Add([pscustomobject]@{ Id='01wb'; Off=$off; Len=$e.Rec.Len; Flags=0x10 })
    }
  }
  $moviEnd = $fs.Position
  $moviSize = $moviEnd - $posMovi - 4
  if ($moviSize % 2 -ne 0) { $bw.Write([byte]0); $moviSize++ }

  # ---- idx1
  Write-FourCC $bw "idx1"; $bw.Write([int](16 * $idx.Count))
  foreach ($it in $idx) {
    $bw.Write([System.Text.Encoding]::ASCII.GetBytes($it.Id))
    $bw.Write([int]$it.Flags); $bw.Write([int]$it.Off); $bw.Write([int]$it.Len)
  }

  $endPos = $fs.Position
  # 回填
  $fs.Position = $posRiff;  $bw.Write([int]($endPos - 8))
  $fs.Position = $posHdrl;  $bw.Write([int]($hdrlEnd - $posHdrl - 4))
  $fs.Position = $posStrl0; $bw.Write([int]($strl0End - $posStrl0 - 4))
  $fs.Position = $posStrl1; $bw.Write([int]($strl1End - $posStrl1 - 4))
  $fs.Position = $posMovi;  $bw.Write([int]$moviSize)
  $fs.Position = $endPos
  $bw.Flush(); $bw.Dispose(); $fs.Dispose()

  Write-Host ("  -> {0}  ({1:N1} MB)" -f $aviPath, ((Get-Item $aviPath).Length / 1MB))

  # ---- WAV
  if ($arec.Count -gt 0) {
    $wav = [System.IO.Path]::ChangeExtension($pair.V, ".wav")
    $wfs = [System.IO.File]::Create($wav); $wbw = New-Object System.IO.BinaryWriter($wfs)
    $wbw.Write([System.Text.Encoding]::ASCII.GetBytes("RIFF")); $wbw.Write([int](36 + $aBytes))
    $wbw.Write([System.Text.Encoding]::ASCII.GetBytes("WAVEfmt ")); $wbw.Write([int]16)
    $wbw.Write([int16]1); $wbw.Write([int16]1); $wbw.Write([int]$SampleRate)
    $wbw.Write([int]($SampleRate * 2)); $wbw.Write([int16]2); $wbw.Write([int16]16)
    $wbw.Write([System.Text.Encoding]::ASCII.GetBytes("data")); $wbw.Write([int]$aBytes)
    foreach ($r in $arec) { $wbw.Write($r.PBuf, 0, $r.Len) }
    $wbw.Flush(); $wbw.Dispose(); $wfs.Dispose()
    Write-Host ("  -> {0}  ({1:N0} KB)" -f $wav, ((Get-Item $wav).Length / 1KB))
  }
}
