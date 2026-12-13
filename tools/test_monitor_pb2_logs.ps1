[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "monitor_pb2_logs.ps1") -LibraryOnly

function Assert-Event {
    param([object[]]$Events, [string]$Kind, [string]$Text = "")
    if ($Kind -ne "Log") { $Events = @($Events | Where-Object Kind -ne Log) }
    if ($Events.Count -ne 1 -or $Events[0].Kind -cne $Kind -or $Events[0].Text -cne $Text) {
        throw "Expected one $Kind event with the requested text."
    }
}

$state = New-Pb2MonitorState
if (@(Receive-Pb2MonitorText $state "OtherBoard login: " | Where-Object Kind -ne Log).Count) { throw "Unexpected login device accepted." }
if (@(Receive-Pb2MonitorText $state "`r`nBeagleBone log" | Where-Object Kind -ne Log).Count) { throw "Incomplete login prompt accepted." }
Assert-Event @(Receive-Pb2MonitorText $state "in: ") "User"
if (@(Receive-Pb2MonitorText $state "debian`r`nPass" | Where-Object Kind -ne Log).Count) { throw "Incomplete password prompt accepted." }
Assert-Event @(Receive-Pb2MonitorText $state "word: ") "Password"
if (@(Receive-Pb2MonitorText $state "test-secret-must-not-leak`r`n").Count) { throw "Authentication output leaked." }
$esc = [string][char]27
Assert-Event @(Receive-Pb2MonitorText $state "${esc}[01;32mdebian@BeagleBone${esc}[00m:~`$ ") "Start"
if (@(Receive-Pb2MonitorText $state "printf '$($state.Marker)'`r`n" | Where-Object Kind -ne Log).Count) { throw "Command echo confirmed the shell." }
$mark = $state.Marker
if (@(Receive-Pb2MonitorText $state ($mark.Substring(0, 9)) | Where-Object Kind -ne Log).Count) { throw "Incomplete journal marker accepted." }
Assert-Event @(Receive-Pb2MonitorText $state ($mark.Substring(9) + "`r`n")) "Ready"
Assert-Event @(Receive-Pb2MonitorText $state "2026-02-13 kernel: par") "Log" "2026-02-13 kernel: par"
Assert-Event @(Receive-Pb2MonitorText $state "tial`r`n") "Log" "tial`r`n"
Assert-Event @(Receive-Pb2MonitorText $state "U-Boot SPL 2026.01`r`n") "Log" "U-Boot SPL 2026.01`r`n"
Assert-Event @(Receive-Pb2MonitorText $state "BeagleBone login: ") "User"
Assert-Event @(Receive-Pb2MonitorText $state "`r`nPassword: ") "Password"
$events = @(Receive-Pb2MonitorText $state "`r`nLogin incorrect`r`nBeagleBone login: ")
if (($events.Kind -join ",") -cne "Rejected,User") { throw "A fresh prompt after rejection did not retry." }
Assert-Event @(Receive-Pb2MonitorText $state "Password: ") "Password"
Assert-Event @(Receive-Pb2MonitorText $state "Login incorrect`r`nBeagleBone login: ") "Rejected"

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

$state = New-Pb2MonitorState
$boot = @(Receive-Pb2MonitorText $state "U-Boot SPL 2026.01`r`nHit any key to stop autoboot:  2`r`n")
if (@($boot | Where-Object Kind -ne Log).Count -or ($boot.Text -join "") -notmatch "U-Boot SPL") {
    throw "Bridge mode must record the bootloader and remain passive."
}
$kernel = @(Receive-Pb2MonitorText $state "Starting kernel ...`r`nBeagleBone login: ")
if ($kernel[-1].Kind -cne "User") { throw "Bridge did not accept the Linux login prompt." }
if (@(Receive-Pb2MonitorText $state "Pass" | Where-Object Kind -ne Log).Count) {
    throw "Bridge acted on an incomplete password prompt."
}
Assert-Event @(Receive-Pb2MonitorText $state "word: ") "Password"
$reboot = @(Receive-Pb2MonitorText $state "do-not-log-this`r`nU-Boot SPL 2026.01`r`nHit any key`r`n")
Assert-Event $reboot "Log" "Hit any key`n"
if ($state.Phase -ne "Login") { throw "Reboot did not reset the login state." }
$command = Get-Pb2DiagnosticCommand $state.Marker
foreach ($required in @("id -un", "dmesg", "journalctl -b -1", "systemctl --no-pager --failed", "remoteproc", "diagnostics complete")) {
    if (-not $command.Contains($required)) { throw "Missing diagnostic $required." }
}
if ($command.Contains($state.Marker)) { throw "Echo could include the full confirmation marker." }
if ($command -notmatch 'diagnostics complete.*journalctl -b --follow --no-tail --since ' -or
    $command -match '\bexec\s+journalctl') {
    throw "The journal must follow diagnostics in the foreground without replacing the shell."
}

$state = New-Pb2MonitorState
Assert-Event @(Receive-Pb2MonitorText $state "BeagleBone login: ") "User"
Assert-Event @(Receive-Pb2MonitorText $state "Password: ") "Password"
if (@(Receive-Pb2MonitorText $state "U-Boot SPL").Count -or
    @(Receive-Pb2MonitorText $state " this-fragment-must-stay-secret`r`n").Count) {
    throw "A boot-like split password echo leaked into the log."
}

$serial = [pscustomobject]@{ Writes = [Collections.Generic.List[string]]::new() }
$serial | Add-Member ScriptMethod Write {
    if ($args.Count -eq 1) { $this.Writes.Add([string]$args[0]) }
    else { $this.Writes.Add([Text.Encoding]::UTF8.GetString($args[0], $args[1], $args[2])) }
}
$state = New-Pb2MonitorState
$dummyPassword = [Text.Encoding]::UTF8.GetBytes("test-sentinel`r")
function Get-Pb2PasswordLine { return ,$dummyPassword }
foreach ($chunk in @("U-Boot SPL 2026.01`r`n", "Starting kernel ...`r`n", "BeagleBone login: ", "Password: ")) {
    foreach ($event in @(Receive-Pb2MonitorText $state $chunk | Where-Object Kind -in @("User", "Password", "Start"))) {
        Send-Pb2ConsoleAction $serial $state $event.Kind
    }
}
if ($serial.Writes.Count -ne 2 -or $serial.Writes[0] -cne "debian`r" -or
    $serial.Writes[1] -cne "test-sentinel`r" -or @($dummyPassword | Where-Object { $_ -ne 0 }).Count) {
    throw "Unexpected automatic serial write order or credential buffer was not cleared."
}

$serial.Writes.Clear()
Reset-Pb2MonitorTransport $state
if (@(Receive-Pb2MonitorText $state "Hit any key to stop autoboot`r`n" | Where-Object Kind -ne Log).Count) {
    throw "Reconnect transmitted during boot."
}
Assert-Event @(Receive-Pb2MonitorText $state "BeagleBone login: ") "User"
$state = New-Pb2MonitorState
Assert-Event @(Receive-Pb2MonitorText $state "debian@BeagleBone:~`$ ") "Start"
Assert-Event @(Receive-Pb2MonitorText $state ($state.Marker + "`r`n")) "Ready"
Send-Pb2TerminalInput $serial $state ([string][char]3)
if ($serial.Writes.Count -ne 1 -or $serial.Writes[0] -cne [string][char]3 -or $state.Phase -ne "Monitor") {
    throw "Ctrl+C did not interrupt the Linux foreground command without ending capture."
}
Send-Pb2TerminalInput $serial $state ([ConsoleKey]::F12)
if ($serial.Writes.Count -ne 2 -or $serial.Writes[1] -cne (([string][char]3) + "`r") -or
    $state.Phase -ne "Login" -or $state.LoginAttempts -ne 0) {
    throw "Explicit Linux reconnect did not reopen login detection."
}

$serial.Writes.Clear()
$state = New-Pb2MonitorState
$dummyPassword = [Text.Encoding]::UTF8.GetBytes("test-sentinel`r")
foreach ($chunk in @("BeagleBone login: ", "Password: ", "debian@BeagleBone:~`$ ")) {
    foreach ($event in @(Receive-Pb2MonitorText $state $chunk | Where-Object Kind -ne Log)) {
        Send-Pb2ConsoleAction $serial $state $event.Kind
    }
}
if ($serial.Writes.Count -ne 3 -or $serial.Writes[2] -notmatch 'journalctl -b --follow') {
    throw "Login did not launch the diagnostics and journal follower."
}
$generation = $state.Generation
Assert-Event @(Receive-Pb2MonitorText $state ($state.Marker + "`r`n")) "Ready"
$snapshot = "--- kernel ---`r`n[    0.000000] Linux version 6.12.57-ti-arm64-r59`r`n--- diagnostics complete ---`r`n"
Assert-Event @(Receive-Pb2MonitorText $state $snapshot) "Log" $snapshot
$journalLine = "2026-12-08T09:00:00+00:00 BeagleBone systemd[1]: Started example.service.`r`n"
Assert-Event @(Receive-Pb2MonitorText $state $journalLine) "Log" $journalLine
Send-Pb2TerminalInput $serial $state ([string][char]3)
$null = Receive-Pb2MonitorText $state "^C`r`ndebian@BeagleBone:~`$ "
Send-Pb2TerminalInput $serial $state "echo console-resumed`r"
if ($state.Phase -ne "Monitor" -or $state.Generation -ne $generation -or $serial.Writes.Count -ne 5 -or
    $serial.Writes[3] -cne [string][char]3 -or $serial.Writes[4] -cne "echo console-resumed`r") {
    throw "dmesg stopped Ctrl+C or the following shell command from reaching Linux."
}
$null = Receive-Pb2MonitorText $state "`r`nU-Boot SP"
$null = Receive-Pb2MonitorText $state "L 2026.01`r`nStarting kernel ...`r`n"
if ($state.Phase -ne "Login" -or $state.Generation -ne ($generation + 1)) {
    throw "Live bootloader output did not reset the confirmed console state."
}
Assert-Event @(Receive-Pb2MonitorText $state "BeagleBone login: ") "User"

# Exercise the task's actual arguments, with only Windows port discovery replaced.
$task = (Get-Content (Join-Path $PSScriptRoot "../.vscode/tasks.json") -Raw -Encoding UTF8 |
    ConvertFrom-Json).tasks | Where-Object label -eq "PB2: Monitor + Save Logs"
$index = [array]::IndexOf($task.args, '-File')
if ($index -lt 0 -or $task.args[$index + 1] -notlike '*/tools/monitor_pb2_logs.ps1') {
    throw "PB2 monitor task entrypoint missing."
}
$options = @($task.args | Select-Object -Skip ($index + 2))
$p1 = $options -contains '-P1Uart'
function Get-SerialPortNames { 'COM3','COM6','COM8','COM12','COM14' }
function Get-PortInventory {
    param($PortNames)
    $id = @{COM3='1A86:7523'; COM6='1A86:7523'; COM8='1A86:55D3'; COM12='1D6B:0104'; COM14='303A:1001'}[$PortNames[0]]
    [pscustomobject]@{Port=$PortNames[0]; VID=$id.Split(':')[0]; PID=$id.Split(':')[1]}
}
foreach ($portName in 'COM3','COM6') {
    if ((Get-Pb2BridgePort $portName -P1Uart:$p1).Port -ne $portName) { throw "Lost P1 adapter." }
}
if (!$p1 -or ($options -join ' ') -notmatch '(^| )-Baud 9600( |$)') { throw "P1 task must select 9600 baud." }
foreach ($portName in 'COM8','COM12','COM14') {
    $rejected = $false
    try { $null = Get-Pb2BridgePort $portName -P1Uart } catch { $rejected = $true }
    if (!$rejected) { throw "P1 accepted wrong device $portName." }
}
if ((Get-Pb2BridgePort COM14).Port -ne "COM14") { throw "Native bridge lost." }
$state = New-Pb2MonitorState
$serial.Writes.Clear()
$dummyPassword = [Text.Encoding]::UTF8.GetBytes("test-sentinel`r")
foreach ($chunk in @("I (1400) PB2_BRIDGE: Native USB data bridge ready`r`n", "Password: ")) {
    if (@(Receive-Pb2MonitorText $state $chunk | Where-Object Kind -ne Log).Count) {
        throw "ESP32 output or a bare password prompt must not start P1 login."
    }
}
foreach ($chunk in @("`r`nBeagleBone log","in: ","Password: ","debian@BeagleBone:~`$ ")) {
    foreach ($event in @(Receive-Pb2MonitorText $state $chunk | Where-Object Kind -ne Log)) {
        Send-Pb2ConsoleAction $serial $state $event.Kind -P1Uart:$p1
    }
}
if ($serial.Writes.Count -ne 3) { throw "P1 login sequence failed." }
$cmd = $serial.Writes[2]
if ($cmd -notmatch 'journalctl -b .*--follow' -or $cmd -notmatch 'ttyS7' -or $cmd -match 'sudo|journalctl -b -1') {
    throw "P1 should collect this boot on ttyS7 without a slow full dump."
}
Assert-Event @(Receive-Pb2MonitorText $state ($state.Marker + "`r`n")) "Ready"
$peer = "[   11.137713] BeagleBone pb2_node[413]: ESP32 USB peer connected`r`n"
Assert-Event @(Receive-Pb2MonitorText $state $peer) "Log" $peer
$sshCommands = & {
    # Exercise the monitor action without opening a connection to a physical PB2.
    function ssh {
        Set-Variable -Scope 1 -Name LASTEXITCODE -Value 0
        $args[-1]
    }
    & (Join-Path $PSScriptRoot '../PocketBeagle2/scripts/pb2.ps1') -Action monitor -Pb2Host 'offline.invalid'
}
if ($sshCommands.Count -ne 2 -or $sshCommands[0] -ne 'true' -or
    $sshCommands[1] -notmatch '^journalctl -b .*--follow' -or $sshCommands[1] -match ' -u |--unit') {
    throw "SSH monitor must include kernel USB and mmc messages as well as pb2-storage."
}
Write-Host "PASS PB2 P1 task, SSH boot journal, native bridge, login, rejection, reboot, shell proof, journal control and UTF-8 capture"
