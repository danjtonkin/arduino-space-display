# Compile and upload with the Arduino IDE's bundled arduino-cli.
#   powershell -File tools\build.ps1 [-Port COM3] [-NoUpload]
param([string]$Port = "COM3", [switch]$NoUpload)

$cli = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
if (-not (Test-Path $cli)) { $cli = "arduino-cli" }
$fqbn = "esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app"
$sketch = Split-Path $PSScriptRoot -Parent
$build = Join-Path $env:TEMP "porthole-build"

$out = & $cli compile --fqbn $fqbn --build-path $build $sketch 2>&1
$out | Select-String -Pattern "error|Sketch uses|Global variables" | ForEach-Object { $_.Line }
if ($LASTEXITCODE -ne 0) { $out | Select-Object -Last 30; exit 1 }
if (-not $NoUpload)
{
    & $cli upload -p $Port --fqbn $fqbn --input-dir $build $sketch 2>&1 | Select-Object -Last 2
}
