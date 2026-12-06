# Step 1 of the asset pipeline: resize the source images to raw BGR files.
#   powershell -File tools\convert_textures.ps1 -Src <folder with images> -Out <work folder>
# Step 2 is tools\gen_assets.js, which turns the raw files into C arrays.
#
# Source images (all NASA except the cloud map, see README for credits):
#   day.jpg     world.topo.bathy.200408.3x5400x2700.jpg   (Blue Marble Next Generation)
#   night.jpg   dnb_land_ocean_ice.2012.3600x1800.jpg     (Black Marble 2012)
#   clouds.png  earth_clouds_1024.png                     (three.js examples)
#   moon.jpg    lroc_color_poles_1k.jpg                   (NASA SVS CGI Moon Kit)
param(
    [Parameter(Mandatory = $true)][string]$Src,
    [Parameter(Mandatory = $true)][string]$Out
)

Add-Type -AssemblyName System.Drawing
New-Item -ItemType Directory -Force $Out | Out-Null

function Convert-Texture([string]$name, [string]$file, [int]$w, [int]$h)
{
    $img = [System.Drawing.Image]::FromFile((Join-Path $Src $file))
    $bmp = New-Object System.Drawing.Bitmap $w, $h, ([System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::Black)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $attr = New-Object System.Drawing.Imaging.ImageAttributes
    $attr.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
    $dest = New-Object System.Drawing.Rectangle 0, 0, $w, $h
    $g.DrawImage($img, $dest, 0, 0, $img.Width, $img.Height, [System.Drawing.GraphicsUnit]::Pixel, $attr)
    $g.Dispose()

    $data = $bmp.LockBits($dest, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $bmp.PixelFormat)
    if ($data.Stride -ne $w * 3) { throw "unexpected stride for $name" }
    $bytes = New-Object byte[] ($w * $h * 3)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($data)
    $bmp.Dispose(); $img.Dispose()

    $path = Join-Path $Out "$name.${w}x${h}.bgr"
    [System.IO.File]::WriteAllBytes($path, $bytes)
    Write-Output "$name -> $path"
}

Convert-Texture "day"    "day.jpg"    768 384
Convert-Texture "night"  "night.jpg"  768 384
Convert-Texture "clouds" "clouds.png" 512 256
Convert-Texture "moon"   "moon.jpg"   768 384
