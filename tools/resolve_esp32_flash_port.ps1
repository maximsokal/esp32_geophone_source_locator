# The programming adapter is a CH343. COM numbers can change after reconnect.
$ErrorActionPreference = "Stop"
$ports = @(Get-PnpDevice -Class Ports -PresentOnly | ForEach-Object {
    if ($_.Status -eq "OK" -and $_.InstanceId -match '^USB\\VID_1A86&PID_55D3[\\&]' -and
        $_.FriendlyName -match '\((COM[1-9]\d*)\)$') {
        $Matches[1].ToUpperInvariant()
    }
} | Sort-Object -Unique)

if ($ports.Count -eq 0) {
    throw "ESP32-S3 programming adapter CH343 (1A86:55D3) not found. Connect the programming USB cable."
}
if ($ports.Count -gt 1) {
    throw "Multiple CH343 adapters found ($($ports -join ', ')). Disconnect the others or specify -Port explicitly."
}
$ports[0]
