<#
.SYNOPSIS
    Makes the exe's icon (src\rally.ico) from a PNG picture.

.DESCRIPTION
    Writes a Windows .ico with 16, 24, 32, 48 and 64 pixel entries stored as
    32-bit BMP (DIB) entries with alpha and an AND mask, and a 256 pixel entry
    stored as PNG (the resource compiler accepts PNG-compressed entries only at
    256). Every size is resampled from the source with high quality bicubic
    filtering; a source of the same size is copied as it is.

    The source is only read, never changed. Uses System.Drawing only.

.EXAMPLE
    .\scripts\make_icon.ps1 -Source extracted\Resources\DATA\Rally\gameicon.PNG
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Source,
    [string]$Out
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$Root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $Root 'src\rally.ico' }
$Source = (Resolve-Path $Source).Path
$Out = [System.IO.Path]::GetFullPath($Out)

$bmpSizes = @(16, 24, 32, 48, 64)
$pngSize = 256

# Load the picture through a copy of its bytes, so the file is not held open.
$srcBytes = [System.IO.File]::ReadAllBytes($Source)
$srcStream = New-Object System.IO.MemoryStream(, $srcBytes)
$srcImage = [System.Drawing.Image]::FromStream($srcStream)
$src = New-Object System.Drawing.Bitmap($srcImage.Width, $srcImage.Height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($src)
$g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
$g.DrawImage($srcImage, 0, 0, $srcImage.Width, $srcImage.Height)
$g.Dispose()
$srcImage.Dispose()
Write-Host "source: $($src.Width)x$($src.Height)"

function Get-Resized([System.Drawing.Bitmap]$bmp, [int]$size) {
    $dst = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $gr = [System.Drawing.Graphics]::FromImage($dst)
    if ($bmp.Width -eq $size -and $bmp.Height -eq $size) {
        $gr.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
        $gr.DrawImageUnscaled($bmp, 0, 0)
    } else {
        $gr.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
        $gr.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
        $gr.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $gr.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
        $gr.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
        # TileFlipXY keeps the edges from fading into the transparent outside.
        $attr = New-Object System.Drawing.Imaging.ImageAttributes
        $attr.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
        $rect = New-Object System.Drawing.Rectangle(0, 0, $size, $size)
        $gr.DrawImage($bmp, $rect, 0, 0, $bmp.Width, $bmp.Height, [System.Drawing.GraphicsUnit]::Pixel, $attr)
        $attr.Dispose()
    }
    $gr.Dispose()
    return $dst
}

# A 32-bit DIB icon entry: BITMAPINFOHEADER (height doubled), BGRA rows
# bottom-up, then the 1-bit AND mask rows bottom-up (1 = transparent).
function Get-DibEntry([System.Drawing.Bitmap]$bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    $rect = New-Object System.Drawing.Rectangle(0, 0, $w, $h)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $stride = $data.Stride
    $pixels = New-Object byte[] ($stride * $h)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $pixels, 0, $pixels.Length)
    $bmp.UnlockBits($data)

    $maskStride = [int]([Math]::Floor(($w + 31) / 32) * 4)
    $xorSize = $w * 4 * $h
    $andSize = $maskStride * $h
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([int32]40)
    $bw.Write([int32]$w)
    $bw.Write([int32]($h * 2))
    $bw.Write([int16]1)
    $bw.Write([int16]32)
    $bw.Write([int32]0)
    $bw.Write([int32]($xorSize + $andSize))
    $bw.Write([int32]0)
    $bw.Write([int32]0)
    $bw.Write([int32]0)
    $bw.Write([int32]0)
    for ($y = $h - 1; $y -ge 0; $y--) {
        $bw.Write($pixels, $y * $stride, $w * 4)
    }
    for ($y = $h - 1; $y -ge 0; $y--) {
        $row = New-Object byte[] $maskStride
        for ($x = 0; $x -lt $w; $x++) {
            if ($pixels[$y * $stride + $x * 4 + 3] -eq 0) {
                $row[[int][Math]::Floor($x / 8)] = $row[[int][Math]::Floor($x / 8)] -bor (0x80 -shr ($x % 8))
            }
        }
        $bw.Write($row)
    }
    $bw.Flush()
    return , $ms.ToArray()
}

function Get-PngEntry([System.Drawing.Bitmap]$bmp) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    return , $ms.ToArray()
}

$entries = @()
foreach ($s in $bmpSizes) {
    $r = Get-Resized $src $s
    $entries += , @{ Size = $s; Bytes = (Get-DibEntry $r) }
    $r.Dispose()
}
$r = Get-Resized $src $pngSize
$entries += , @{ Size = $pngSize; Bytes = (Get-PngEntry $r) }
$r.Dispose()
$src.Dispose()

$ms = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter($ms)
$bw.Write([int16]0)
$bw.Write([int16]1)
$bw.Write([int16]$entries.Count)
$offset = 6 + 16 * $entries.Count
foreach ($e in $entries) {
    $dim = if ($e.Size -ge 256) { 0 } else { $e.Size }
    $bw.Write([byte]$dim)
    $bw.Write([byte]$dim)
    $bw.Write([byte]0)
    $bw.Write([byte]0)
    $bw.Write([int16]1)
    $bw.Write([int16]32)
    $bw.Write([int32]$e.Bytes.Length)
    $bw.Write([int32]$offset)
    $offset += $e.Bytes.Length
}
foreach ($e in $entries) { $bw.Write([byte[]]$e.Bytes) }
$bw.Flush()
[System.IO.File]::WriteAllBytes($Out, $ms.ToArray())
Write-Host "wrote $Out ($($ms.Length) bytes, $($entries.Count) entries)"
