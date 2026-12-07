[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "monitor_pb2_logs.ps1") -LibraryOnly

function Assert-Event {
    param([object[]]$Events, [string]$Kind, [string]$Text = "")
    if ($Events.Count -ne 1 -or $Events[0].Kind -cne $Kind -or $Events[0].Text -cne $Text) {
        throw "Expected one $Kind event with the requested text."
    }
}

$state = New-Pb2MonitorState
if (@(Receive-Pb2MonitorText $state "OtherBoard login: ").Count) { throw "Unexpected login device accepted." }
if (@(Receive-Pb2MonitorText $state "`r`nBeagleBone log").Count) { throw "Incomplete login prompt accepted." }
Assert-Event @(Receive-Pb2MonitorText $state "in: ") "User"
if (@(Receive-Pb2MonitorText $state "debian`r`nPass").Count) { throw "Incomplete password prompt accepted." }
Assert-Event @(Receive-Pb2MonitorText $state "word: ") "Password"
if (@(Receive-Pb2MonitorText $state "test-secret-must-not-leak`r`n").Count) { throw "Authentication output leaked." }
$esc = [string][char]27
Assert-Event @(Receive-Pb2MonitorText $state "${esc}[01;32mdebian@BeagleBone${esc}[00m:~`$ ") "Start"
if (@(Receive-Pb2MonitorText $state "printf '$($state.Marker)'`r`n").Count) { throw "Command echo started capture." }
$mark = $state.Marker
if (@(Receive-Pb2MonitorText $state ($mark.Substring(0, 9))).Count) { throw "Incomplete journal marker accepted." }
Assert-Event @(Receive-Pb2MonitorText $state ($mark.Substring(9) + "`r`n")) "Ready"
if (@(Receive-Pb2MonitorText $state "2026-02-13 kernel: par").Count) { throw "Partial journal line emitted." }
Assert-Event @(Receive-Pb2MonitorText $state "tial`r`n") "Log" "2026-02-13 kernel: partial"
Assert-Event @(Receive-Pb2MonitorText $state "BeagleBone login: ") "User"
Assert-Event @(Receive-Pb2MonitorText $state "`r`nPassword: ") "Password"
Assert-Event @(Receive-Pb2MonitorText $state "`r`nLogin incorrect`r`nBeagleBone login: ") "Rejected"

$folder = Join-Path ([IO.Path]::GetTempPath()) ("pb2-monitor-test-" + [guid]::NewGuid().ToString("N"))
$one = $two = $null
try {
    $started = Get-Date
    $one = Open-UniqueMonitorLog -LogDirectory $folder -Port COM9 -StartedAt $started -Prefix pb2
    $two = Open-UniqueMonitorLog -LogDirectory $folder -Port COM9 -StartedAt $started -Prefix pb2
    if ($one.Path -eq $two.Path -or [IO.Path]::GetFileName($one.Path) -notlike "pb2_COM9_*.log") {
        throw "PB2 captures did not get unique names."
    }
    $text = "Journal " + [char]0x0436
    Write-MonitorOutputLine $one.Writer $text
    $reader = [IO.StreamReader]::new([IO.File]::Open($one.Path, 'Open', 'Read', 'ReadWrite'), [Text.Encoding]::UTF8)
    try {
        if ($reader.ReadLine() -cne $text) { throw "Journal data was not immediately available as UTF-8 in the capture." }
    } finally {
        $reader.Dispose()
    }
} finally {
    if ($one) { $one.Writer.Dispose() }
    if ($two) { $two.Writer.Dispose() }
    if (Test-Path -LiteralPath $folder) { [IO.Directory]::Delete($folder, $true) }
}

Write-Host "PASS PB2 UART login, rejection, recovery and UTF-8 capture"
