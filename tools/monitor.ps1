# Serial monitor for the ESP32-S3 that never toggles DTR/RTS (so it doesn't reset the board)
# and reconnects automatically when the USB port drops during a reboot.
# Usage: powershell -ExecutionPolicy Bypass -File monitor.ps1 [-Port COM17]
# Press a command key to send it (s c t m x d w r - see the firmware's printStatus). Ctrl+C to quit.
param([string]$Port = "COM17", [int]$Baud = 115200)

Write-Host "Serial monitor on $Port @ $Baud (auto-reconnect). Press s c t m x d w r to send a command" -ForegroundColor Cyan
while ($true) {
    $sp = New-Object System.IO.Ports.SerialPort $Port, $Baud
    $sp.DtrEnable = $false
    $sp.RtsEnable = $false
    $sp.ReadTimeout = 200
    try {
        $sp.Open()
        Write-Host "[connected to $Port]" -ForegroundColor DarkGray
        while ($sp.IsOpen) {
            try { $txt = $sp.ReadExisting(); if ($txt) { Write-Host -NoNewline $txt } } catch { break }
            # non-blocking: each key typed is sent straight to the board (no Enter needed)
            while ([Console]::KeyAvailable) {
                $k = [Console]::ReadKey($true)
                if ($k.KeyChar -match '[sctmxdwr]') { $sp.Write([string]$k.KeyChar); Write-Host "[sent $($k.KeyChar)]" -ForegroundColor DarkGray }
            }
            Start-Sleep -Milliseconds 50
        }
    } catch {
        Write-Host -NoNewline "."
    } finally {
        if ($sp.IsOpen) { try { $sp.Close() } catch {} }
        $sp.Dispose()
    }
    Start-Sleep -Milliseconds 500
}
