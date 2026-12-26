<#
  avi_check.ps1  --  检查 record.ps1 生成的 MJPEG AVI 结构，并能把指定帧导出成 jpg

  用法:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\avi_check.ps1 -Path ..\..\_local\captures\rec_xxx.avi
    powershell -NoProfile -ExecutionPolicy Bypass -File .\avi_check.ps1 -Path ..\..\_local\captures\rec_xxx.avi -Extract 1,50,-1
    （-Extract 里的 -1 表示最后一帧; 导出的 jpg 放在同目录 avi_frames\ 下）
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory=$true)][string]$Path,
  [string]$Extract = "",
  [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
$Path = [System.IO.Path]::GetFullPath($Path)
if (-not (Test-Path $Path)) { throw "找不到文件: $Path" }

$bytes = [System.IO.File]::ReadAllBytes($Path)
$fileLen = $bytes.Length

function U32([int]$off) { return [System.BitConverter]::ToUInt32($bytes, $off) }
function U16([int]$off) { return [System.BitConverter]::ToUInt16($bytes, $off) }
function CC([int]$off)  { return [System.Text.Encoding]::ASCII.GetString($bytes, $off, 4) }

Write-Host ("file        : {0}" -f $Path)
Write-Host ("size        : {0:N1} MB ({1} bytes)" -f ($fileLen / 1MB), $fileLen)

if ((CC 0) -ne 'RIFF') { throw "不是 RIFF 文件" }
$riffSize = U32 4
Write-Host ("RIFF size   : {0} (expected {1}) {2}" -f $riffSize, ($fileLen - 8), $(if ($riffSize -eq $fileLen - 8) { "OK" } else { "MISMATCH!" }))
if ((CC 8) -ne 'AVI ') { throw "不是 AVI" }

# ---- 找 LIST hdrl / LIST movi / idx1 ----
$pos = 12
$avih = $null; $strh = $null; $strf = $null
$moviStart = -1; $moviEnd = -1
$idxStart = -1; $idxCount = 0

while ($pos -lt $fileLen - 8) {
  $id = CC $pos
  $sz = [int](U32 ($pos + 4))
  if ($id -eq 'LIST') {
    $listType = CC ($pos + 8)
    if ($listType -eq 'hdrl') {
      # 进去找 avih / strh / strf
      $p = $pos + 12
      $end = $pos + 8 + $sz
      while ($p -lt $end - 8) {
        $cid = CC $p
        $csz = [int](U32 ($p + 4))
        if ($cid -eq 'LIST') { $p += 12; continue }
        if ($cid -eq 'avih') { $avih = $p + 8 }
        if ($cid -eq 'strh') { $strh = $p + 8 }
        if ($cid -eq 'strf') { $strf = $p + 8 }
        $p += 8 + $csz + ($csz % 2)
      }
    }
    elseif ($listType -eq 'movi') {
      $moviStart = $pos + 12
      $moviEnd = $pos + 8 + $sz
    }
    $pos = $pos + 8 + $sz + ($sz % 2)
    continue
  }
  if ($id -eq 'idx1') {
    $idxStart = $pos + 8
    $idxCount = [int]($sz / 16)
    $pos = $pos + 8 + $sz + ($sz % 2)
    continue
  }
  $pos = $pos + 8 + $sz + ($sz % 2)
}

if ($null -eq $avih) { throw "找不到 avih" }
if ($moviStart -lt 0) { throw "找不到 movi" }

$microSec = U32 $avih
$flags    = U32 ($avih + 12)
$frames   = U32 ($avih + 16)
$streams  = U32 ($avih + 24)
$width    = U32 ($avih + 32)
$height   = U32 ($avih + 36)

Write-Host ("width x height : {0} x {1}" -f $width, $height)
Write-Host ("frames (avih)  : {0}" -f $frames)
Write-Host ("streams        : {0}" -f $streams)
Write-Host ("flags          : 0x{0:X}  (index={1}, interleaved={2})" -f $flags, [bool]($flags -band 0x10), [bool]($flags -band 0x100))
if ($microSec -gt 0) { Write-Host ("fps (avih)     : {0:N2}" -f (1000000 / $microSec)) }

if ($null -ne $strh) {
  $scale = U32 ($strh + 20)
  $rate  = U32 ($strh + 24)
  $len   = U32 ($strh + 32)
  Write-Host ("strh handler   : {0} / {1}" -f (CC $strh), (CC ($strh + 4)))
  Write-Host ("strh scale/rate: {0}/{1} -> {2:N2} fps, dwLength={3}" -f $scale, $rate, $(if ($scale) { $rate / $scale } else { 0 }), $len)
}
if ($null -ne $strf) {
  Write-Host ("strf           : {0} x {1}, bitcount={2}, fourcc={3}" -f (U32 ($strf + 4)), (U32 ($strf + 8)), (U16 ($strf + 14)), (CC ($strf + 16)))
}

# ---- 数 movi 里的帧 chunk ----
$chunks = New-Object 'System.Collections.Generic.List[object]'
$p = $moviStart
while ($p -lt $moviEnd - 8) {
  $cid = CC $p
  $csz = [int](U32 ($p + 4))
  if ($cid -eq '00dc' -or $cid -eq '00db') {
    $chunks.Add([pscustomobject]@{ Id = $cid; Pos = $p; Size = $csz; DataPos = $p + 8; Offset = $p - ($moviStart - 4) })
  }
  $p += 8 + $csz + ($csz % 2)
}

Write-Host ("movi chunks    : {0}  (movi data {1} .. {2})" -f $chunks.Count, $moviStart, $moviEnd)
if ($chunks.Count -ne $frames) { Write-Host ("警告: chunk 数 {0} != avih 帧数 {1}" -f $chunks.Count, $frames) -ForegroundColor Yellow }

# ---- 索引校验 ----
if ($idxStart -ge 0) {
  $bad = 0
  for ($i = 0; $i -lt $idxCount; $i++) {
    $o = $idxStart + $i * 16
    $ckid = CC $o
    $off  = [int](U32 ($o + 8))
    $sz   = [int](U32 ($o + 12))
    if ($i -lt $chunks.Count) {
      if ($ckid -ne $chunks[$i].Id -or $off -ne $chunks[$i].Offset -or $sz -ne $chunks[$i].Size) { $bad++ }
    }
  }
  Write-Host ("idx1 entries   : {0}, 不一致 {1}" -f $idxCount, $bad)
} else {
  Write-Host "idx1           : 缺失"
}

# ---- 抽帧看内容是否合法 JPEG ----
$soi = 0
foreach ($c in $chunks) { if ($bytes[$c.DataPos] -eq 0xFF -and $bytes[$c.DataPos + 1] -eq 0xD8) { $soi++ } }
Write-Host ("JPEG(SOI) OK    : {0} / {1}" -f $soi, $chunks.Count)

if ($Extract -ne "") {
  $want = @()
  foreach ($s in ($Extract -split "[,; ]+")) { if ($s -match '^-?\d+$') { $want += [int]$s } }
  if ($want.Count -eq 0) { throw "Extract 参数没有解析出帧号" }
  if (-not $OutDir) { $OutDir = Join-Path (Split-Path -Parent $Path) "avi_frames" }
  $null = New-Item -ItemType Directory -Force -Path $OutDir
  foreach ($n in $want) {
    $idx = if ($n -lt 0) { $chunks.Count - 1 } else { $n - 1 }
    if ($idx -lt 0 -or $idx -ge $chunks.Count) { Write-Host ("  帧 {0} 超出范围" -f $n) -ForegroundColor Yellow; continue }
    $c = $chunks[$idx]
    $dst = Join-Path $OutDir ("f{0:D5}.jpg" -f ($idx + 1))
    $buf = New-Object byte[] $c.Size
    [Array]::Copy($bytes, $c.DataPos, $buf, 0, $c.Size)
    [System.IO.File]::WriteAllBytes($dst, $buf)
    Write-Host ("  frame {0}: {1} bytes -> {2}" -f ($idx + 1), $c.Size, $dst)
  }
}
