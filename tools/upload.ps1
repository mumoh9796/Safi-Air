# Waits for the ESP32-S3 to enter download mode, uploads the firmware, then opens the serial monitor.
# Usage (from the repo root): powershell -ExecutionPolicy Bypass -File tools\upload.ps1   [-Port COM17] [-Compile]
param([string]$Port = "", [switch]$Compile)

$cli    = 'C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe'
$fqbn   = 'esp32:esp32:esp32s3:CDCOnBoot=cdc,PartitionScheme=huge_app'
$sketch = Join-Path $PSScriptRoot '..\safi_air_detector'
$build  = Join-Path $sketch 'build\out'   # git-ignored
$dhtLib = Join-Path $env:USERPROFILE 'Documents\Arduino\libraries\DHT_sensor_library'

if ($Compile -or -not (Test-Path (Join-Path $build 'safi_air_detector.ino.bin'))) {
    Write-Host "== Compiling firmware ==" -ForegroundColor Cyan
    & $cli compile --fqbn $fqbn --library $dhtLib --output-dir $build $sketch
    if ($LASTEXITCODE -ne 0) { Write-Host "Compile failed" -ForegroundColor Red; exit 1 }
}

function Find-Bootloader {
    # PID 1001 = ESP32-S3 built-in USB-Serial/JTAG (ROM bootloader / hwcdc firmware)
    $d = Get-CimInstance Win32_PnPEntity | Where-Object { $_.DeviceID -match 'VID_303A&PID_1001' -and $_.Name -match 'COM\d+' }
    if ($d) { return [regex]::Match(@($d)[0].Name, 'COM\d+').Value }
    return $null
}

if (-not $Port) {
    Write-Host ""
    Write-Host "== Put the ESP32-S3 in download mode ==" -ForegroundColor Yellow
    Write-Host "   1. Hold BOOT   2. Press and release RST   3. Release BOOT" -ForegroundColor Yellow
    Write-Host -NoNewline "Waiting for the bootloader port"
    for ($i = 0; $i -lt 180 -and -not $Port; $i++) {
        $Port = Find-Bootloader
        if (-not $Port) { Write-Host -NoNewline "."; Start-Sleep -Seconds 1 }
    }
    Write-Host ""
    if (-not $Port) { Write-Host "No bootloader port after 3 minutes. Check the cable (must be a data cable) and try again." -ForegroundColor Red; exit 1 }
}

Write-Host "== Uploading to $Port ==" -ForegroundColor Green
& $cli upload --fqbn $fqbn --input-dir $build -p $Port $sketch
if ($LASTEXITCODE -ne 0) { Write-Host "Upload failed" -ForegroundColor Red; exit 1 }

Write-Host "== Upload OK. Waiting for the board to reboot... ==" -ForegroundColor Green
Start-Sleep -Seconds 3
$mon = Find-Bootloader
if (-not $mon) { $mon = $Port }
# monitor.ps1 doesn't toggle DTR/RTS (arduino-cli monitor can hold the S3 in reset) and auto-reconnects
& (Join-Path $PSScriptRoot 'monitor.ps1') -Port $mon
