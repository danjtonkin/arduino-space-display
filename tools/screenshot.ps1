# Talks to the sketch over USB serial: sends test commands and saves
# screenshots of the frame buffer as PNG (masked to the round screen).
#
#   powershell -File tools\screenshot.ps1 -Port COM3 -Steps "0","wait:3000","shot:earth.png","i"
#
# Steps:  wait:<ms>   shot:<file.png>   listen:<ms> (print serial output)
#         anything else is sent to the board as-is (see handleSerial in the sketch)
param(
    [string]$Port = "COM3",
    [string]$OutDir = ".",
    [string[]]$Steps = @("shot:screenshot.png")
)

Add-Type -AssemblyName System.Drawing
$Steps = @($Steps | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$sp = New-Object System.IO.Ports.SerialPort $Port, 115200
$sp.DtrEnable = $true
$sp.RtsEnable = $false
$sp.ReadTimeout = 8000
$sp.NewLine = "`n"
$sp.Open()
Start-Sleep -Milliseconds 300

function Read-Pending
{
    $text = $sp.ReadExisting()
    if ($text) { Write-Output ($text.TrimEnd()) }
}

foreach ($step in $Steps)
{
    if ($step -like "wait:*") { Start-Sleep -Milliseconds ([int]$step.Substring(5)); continue }
    if ($step -like "listen:*")
    {
        $until = (Get-Date).AddMilliseconds([int]$step.Substring(7))
        while ((Get-Date) -lt $until) { Read-Pending; Start-Sleep -Milliseconds 200 }
        continue
    }
    if ($step -like "shot:*")
    {
        $file = Join-Path $OutDir $step.Substring(5)
        Read-Pending
        $sp.Write("s")
        do { $line = $sp.ReadLine().Trim() } until ($line -like "SHOT*")
        $bmp = New-Object System.Drawing.Bitmap 240, 240
        for ($y = 0; $y -lt 240; $y++)
        {
            $line = $sp.ReadLine().Trim()
            for ($x = 0; $x -lt 240; $x++)
            {
                $dx = $x - 119.5; $dy = $y - 119.5
                if ($dx * $dx + $dy * $dy -gt 120 * 120) { $bmp.SetPixel($x, $y, [System.Drawing.Color]::FromArgb(24, 24, 24)); continue }
                $c = [Convert]::ToInt32($line.Substring($x * 4, 4), 16)
                $r = ($c -shr 11) * 255 / 31; $g = (($c -shr 5) -band 63) * 255 / 63; $b = ($c -band 31) * 255 / 31
                $bmp.SetPixel($x, $y, [System.Drawing.Color]::FromArgb([int]$r, [int]$g, [int]$b))
            }
        }
        $null = $sp.ReadLine()
        $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        Write-Output "saved $file"
        continue
    }
    $sp.Write($step)
    Start-Sleep -Milliseconds 300
    Read-Pending
}
Read-Pending
$sp.Close()
