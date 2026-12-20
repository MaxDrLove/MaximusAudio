# Images 16 to 128 px are 32-bit BMP + mask (read by every Windows API); the 256 px image is PNG.
[CmdletBinding(DefaultParameterSetName = 'Icon')]
param(
    [Parameter(ParameterSetName = 'Icon')]
    [string]$OutputPath,
    [Parameter(ParameterSetName = 'Icon')]
    [int[]]$Sizes = @(16, 20, 24, 32, 40, 48, 64, 128, 256),
    [Parameter(Mandatory = $true, ParameterSetName = 'Store')]
    [string]$StoreAssets
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'UiLanguage.ps1')
Add-Type -AssemblyName System.Drawing
$artDirectory = Join-Path (Split-Path -Parent $PSScriptRoot) 'resources'
if (-not $OutputPath) {
    $OutputPath = Join-Path $artDirectory 'MaximusAudio.ico'
}
$OutputPath = [System.IO.Path]::GetFullPath($OutputPath)

Add-Type -AssemblyName PresentationCore
[xml]$art = Get-Content -Raw -LiteralPath (Join-Path $artDirectory 'MaximusAudio.svg')

# Draws the 64 x 64 SVG art at $size px, centered on a transparent $width x $height px image.
function New-ArtFrame([int]$width, [int]$height, [int]$size) {
    $visual = [Windows.Media.DrawingVisual]::new()
    $dc = $visual.RenderOpen()
    $dc.PushTransform([Windows.Media.TranslateTransform]::new([Math]::Floor(($width - $size) / 2), [Math]::Floor(($height - $size) / 2)))
    $dc.PushTransform([Windows.Media.ScaleTransform]::new($size / 64.0, $size / 64.0))
    foreach ($path in $art.svg.path) {
        $fill = $null; $pen = $null
        if ($path.fill -ne 'none') { $fill = [Windows.Media.SolidColorBrush]::new([Windows.Media.ColorConverter]::ConvertFromString($path.fill)) }
        if ($path.HasAttribute('stroke')) {
            $thickness = [double]::Parse($path.'stroke-width', [Globalization.CultureInfo]::InvariantCulture)
            if ($size -le 24) { $thickness *= 1.18 }
            $pen = [Windows.Media.Pen]::new([Windows.Media.SolidColorBrush]::new(
                [Windows.Media.ColorConverter]::ConvertFromString($path.stroke)), $thickness)
            $pen.StartLineCap = $pen.EndLineCap = 'Round'
            $pen.LineJoin = 'Round'
        }
        $dc.DrawGeometry($fill, $pen, [Windows.Media.Geometry]::Parse($path.d))
    }
    $dc.Pop(); $dc.Pop(); $dc.Close()
    $render = [Windows.Media.Imaging.RenderTargetBitmap]::new($width, $height, 96, 96, [Windows.Media.PixelFormats]::Pbgra32)
    $render.Render($visual)
    $encoder = [Windows.Media.Imaging.PngBitmapEncoder]::new()
    $encoder.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($render))
    return $encoder
}

function New-IconBitmap([int]$size) {
    $encoder = New-ArtFrame $size $size $size
    $stream = [IO.MemoryStream]::new()
    try {
        $encoder.Save($stream); $stream.Position = 0
        $decoded = [Drawing.Bitmap]::new($stream)
        try { return $decoded.Clone() } finally { $decoded.Dispose() }
    } finally { $stream.Dispose() }
}

function Get-DibBytes([System.Drawing.Bitmap]$bitmap) {
    $size = $bitmap.Width
    $rect = New-Object System.Drawing.Rectangle(0, 0, $size, $size)
    $data = $bitmap.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
        [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $pixels = New-Object byte[] ($size * $size * 4)
        for ($y = 0; $y -lt $size; $y++) {
            [System.Runtime.InteropServices.Marshal]::Copy(
                [IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $pixels, $y * $size * 4, $size * 4)
        }
    }
    finally {
        $bitmap.UnlockBits($data)
    }

    $maskStride = [int]([Math]::Ceiling($size / 32.0) * 4)
    $stream = New-Object System.IO.MemoryStream
    $writer = New-Object System.IO.BinaryWriter($stream)
    $writer.Write([int]40); $writer.Write([int]$size); $writer.Write([int]($size * 2))
    $writer.Write([int16]1); $writer.Write([int16]32); $writer.Write([int]0)
    $writer.Write([int]($size * $size * 4 + $maskStride * $size))
    $writer.Write([int]0); $writer.Write([int]0); $writer.Write([int]0); $writer.Write([int]0)
    for ($y = $size - 1; $y -ge 0; $y--) { $writer.Write($pixels, $y * $size * 4, $size * 4) }
    for ($y = $size - 1; $y -ge 0; $y--) {
        $row = New-Object byte[] $maskStride
        for ($x = 0; $x -lt $size; $x++) {
            if ($pixels[($y * $size + $x) * 4 + 3] -eq 0) { $row[$x -shr 3] = $row[$x -shr 3] -bor (0x80 -shr ($x -band 7)) }
        }
        $writer.Write($row)
    }
    $writer.Flush()
    return ,$stream.ToArray()
}

if ($PSCmdlet.ParameterSetName -eq 'Store') {
    $StoreAssets = [System.IO.Path]::GetFullPath($StoreAssets)
    [void](New-Item -ItemType Directory -Force -Path $StoreAssets)
    # Name, width and height at scale 100, share of the smallest dimension filled by the art.
    $logos = @(
        @('StoreLogo', 50, 50, 1.0),
        @('Square44x44Logo', 44, 44, 1.0),
        @('Square71x71Logo', 71, 71, 0.72),
        @('Square150x150Logo', 150, 150, 0.6),
        @('Wide310x150Logo', 310, 150, 0.6),
        @('Square310x310Logo', 310, 310, 0.5),
        @('SplashScreen', 620, 300, 0.5)
    )
    $files = @()
    foreach ($logo in $logos) {
        foreach ($scale in 100, 200) {
            $width = [int]($logo[1] * $scale / 100); $height = [int]($logo[2] * $scale / 100)
            $files += [pscustomobject]@{
                Name = '{0}.scale-{1}.png' -f $logo[0], $scale
                Width = $width; Height = $height; Art = [int][Math]::Round([Math]::Min($width, $height) * $logo[3])
            }
        }
    }
    foreach ($target in 16, 24, 32, 48, 256) {
        foreach ($suffix in '', '_altform-unplated') {
            $files += [pscustomobject]@{ Name = "Square44x44Logo.targetsize-$target$suffix.png"; Width = $target; Height = $target; Art = $target }
        }
    }
    foreach ($file in $files) {
        $encoder = New-ArtFrame $file.Width $file.Height $file.Art
        $stream = [IO.File]::Create((Join-Path $StoreAssets $file.Name))
        try { $encoder.Save($stream) } finally { $stream.Dispose() }
    }
    Write-Host ((Get-Text 'Store logos generated: {0} ({1} images)') -f $StoreAssets, $files.Count)
    return
}

$images = @()
foreach ($size in ($Sizes | Sort-Object -Unique)) {
    $bitmap = New-IconBitmap $size
    try {
        if ($size -ge 256) {
            $png = New-Object System.IO.MemoryStream
            $bitmap.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
            $bytes = $png.ToArray()
        }
        else {
            $bytes = Get-DibBytes $bitmap
        }
    }
    finally {
        $bitmap.Dispose()
    }
    $images += [pscustomobject]@{ Size = $size; Bytes = [byte[]]$bytes }
}

$output = New-Object System.IO.MemoryStream
$writer = New-Object System.IO.BinaryWriter($output)
$writer.Write([int16]0); $writer.Write([int16]1); $writer.Write([int16]$images.Count)
$offset = 6 + 16 * $images.Count
foreach ($image in $images) {
    $dimension = if ($image.Size -ge 256) { 0 } else { $image.Size }
    $writer.Write([byte]$dimension); $writer.Write([byte]$dimension); $writer.Write([byte]0); $writer.Write([byte]0)
    $writer.Write([int16]1); $writer.Write([int16]32)
    $writer.Write([int]$image.Bytes.Length); $writer.Write([int]$offset)
    $offset += $image.Bytes.Length
}
foreach ($image in $images) { $writer.Write([byte[]]$image.Bytes) }
$writer.Flush()
[System.IO.File]::WriteAllBytes($OutputPath, $output.ToArray())
Write-Host ((Get-Text 'Icon generated: {0} ({1} images, {2} bytes)') -f $OutputPath, $images.Count, $output.Length)
