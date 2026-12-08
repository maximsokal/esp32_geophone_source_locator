[CmdletBinding()]
param(
    [string]$Port = $env:PB2_UART_PORT,
    [ValidateRange(1200, 3000000)][int]$Baud = 115200,
    [string]$LogDirectory,
    [switch]$LinuxRunning,
    [switch]$LibraryOnly
)

$ErrorActionPreference = "Stop"
$runPb2Monitor = -not $LibraryOnly
. (Join-Path $PSScriptRoot "monitor_esp32_logs.ps1") -LibraryOnly

function New-Pb2MonitorState {
    @{
        Phase = "Login"
        Stage = "No boot stage observed"
        Generation = 0
        LoginAttempts = 0
        Sensitive = $false
        Buffer = ""
        Marker = "PB2_DIAG_" + [guid]::NewGuid().ToString("N")
    }
}

function Receive-Pb2MonitorText {
    param([hashtable]$State, [AllowEmptyString()][string]$Text)

    if (-not $Text) { return }
    $login = '(?m)^BeagleBone login:[ \t]*(?:\n)?\z'
    $shell = '(?m)^debian@BeagleBone:[^\n]*\$[ \t]*\z'
    $boot = 'U-Boot SPL\b|U-Boot 20|Starting kernel\b'
    if ($State.Phase -eq "Login") {
        # An authenticated shell can replay this line in a dmesg snapshot.
        $boot += '|\[[ \t]*[0-9.]+\][ \t]+Linux version\b'
    }
    $previous = $State.Buffer.Length
    $State.Buffer += $Text.Replace("`r", "")
    $observed = [regex]::Matches($State.Buffer, "(?m)^($boot)[^\n]*\n") |
        Where-Object { $_.Index + $_.Length -gt $previous } | Select-Object -Last 1
    if ($observed) {
        if ($State.Sensitive) {
            # The matching line can be password echo. Resume after its newline.
            $Text = $State.Buffer.Substring($observed.Index + $observed.Length)
            $State.Sensitive = $false
        }
        $State.Phase = "Login"
        $State.Generation++
        $State.LoginAttempts = 0
        $State.Stage = switch -Regex ($observed.Value) {
            '^U-Boot SPL' { 'U-Boot SPL'; break }
            '^U-Boot' { 'U-Boot'; break }
            '^Starting kernel' { 'Kernel handoff'; break }
            default { 'Linux kernel' }
        }
    }
    if (-not $State.Sensitive -and $Text) {
        [pscustomobject]@{ Kind = "Log"; Text = $Text }
    }

    if ($State.Buffer.Length -gt 8192) { $State.Buffer = $State.Buffer.Substring($State.Buffer.Length - 8192) }
    $prompt = (Remove-AnsiSequences $State.Buffer) -replace '\x1B\][^\x07\x1B]*(?:\x07|\x1B\\)', ''
    $event = $null
    if ($State.Phase -in @("Shell", "Quarantine") -and $prompt -match '(?m)^Login incorrect\b') {
        $State.Phase = "Rejected"
        [pscustomobject]@{ Kind = "Rejected"; Text = "" }
    }
    if ($State.Phase -in @("Login", "Monitor", "Marker", "Rejected", "Quarantine") -and
        $State.LoginAttempts -lt 2 -and $prompt -match $login) {
        $State.Stage = "Linux login"
        $State.Phase = "Password"
        $State.LoginAttempts++
        $event = "User"
    } elseif ($State.Phase -eq "Password" -and $prompt -match '(?mi)^Password:[ \t]*\z') {
        $State.Phase = "Shell"
        $State.Sensitive = $true
        $event = "Password"
    } elseif ($State.Phase -in @("Login", "Shell", "Quarantine") -and $prompt -match $shell) {
        $State.Phase = "Marker"
        $State.Marker = "PB2_DIAG_" + [guid]::NewGuid().ToString("N")
        $event = "Start"
    } elseif ($State.Phase -eq "Marker") {
        $confirmation = [regex]::Match($State.Buffer, '(?m)^' + $State.Marker + '\n')
        if ($confirmation.Success) {
            if ($State.Sensitive) {
                $diagnostics = $State.Buffer.Substring($confirmation.Index + $confirmation.Length)
                if ($diagnostics) { [pscustomobject]@{ Kind = "Log"; Text = $diagnostics } }
                $State.Sensitive = $false
            }
            $State.Phase = "Monitor"
            $State.Stage = "Linux shell confirmed"
            $State.LoginAttempts = 0
            $event = "Ready"
        }
    }

    if ($event) {
        $State.Buffer = ""
        [pscustomobject]@{ Kind = $event; Text = "" }
    }
}

function Get-Pb2DiagnosticCommand {
    param([string]$Marker)

    $prefix = "printf '\n%s%s\n' 'PB2_DIAG_' '$($Marker.Substring(9))'"
    $checks = @'
        pb2_journal_since=$(date +%s);
        printf '\n--- console and getty ---\n'; tty; cat /proc/cmdline; tr -d '\000' </proc/device-tree/chosen/stdout-path; echo; systemctl --no-pager status "serial-getty@$(basename "$(tty)").service";
        printf '\n--- kernel ---\n'; (dmesg --color=never || sudo -n dmesg --color=never);
        printf '\n--- current boot ---\n'; journalctl -b --no-pager;
        printf '\n--- previous boot ---\n'; journalctl -b -1 --no-pager;
        printf '\n--- system services ---\n'; systemctl --no-pager --failed; systemctl list-units --all --type=service --no-legend --plain 'pb2*' 'geophone*' 'pru*' | awk '{print $1}' | xargs -r systemctl --no-pager --full status;
        printf '\n--- PRU, AD7606 and measurement UART ---\n';
        for r in /sys/class/remoteproc/remoteproc*; do if test -d "$r"; then printf '%s\n' "$r"; cat "$r/name" "$r/state" "$r/firmware"; fi; done;
        ls -l /dev/ttyS* /dev/uio*; cat /sys/class/tty/ttyS*/device/of_node/compatible 2>/dev/null | tr '\000' '\n';
        cat /proc/tty/driver/serial 2>/dev/null || sudo -n cat /proc/tty/driver/serial;
        for d in /sys/bus/iio/devices/iio:device*/name /sys/class/uio/uio*/name; do if test -r "$d"; then printf '%s ' "$d"; cat "$d"; fi; done;
        journalctl -b --no-pager -g 'ad7606|remoteproc|PRU|uart|ttyS|regulator|under.?voltage|I/O error|EXT4|FAT-fs|mmc' --case-sensitive=no;
        printf '\n--- resources ---\n'; uptime; free -h; df -h; ps -eo pid,comm,%cpu,%mem --sort=-%cpu | head -n 16;
        printf '\n--- diagnostics complete ---\n';
        journalctl -b --follow --no-tail --since "@$pb2_journal_since" --no-pager --output=short-iso
'@
    return "if [ `"`$(id -un)`" = debian ]; then $prefix; " +
        (($checks -split '[\r\n]+' | ForEach-Object { $_.Trim() }) -join " ") + "; fi`r"
}


function Get-Pb2PasswordLine {
    if (-not ("Pb2MonitorCredential" -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class Pb2MonitorCredential
{
    [StructLayout(LayoutKind.Sequential)]
    private struct Credential
    {
        public uint Flags, Type;
        public IntPtr Target, Comment;
        public System.Runtime.InteropServices.ComTypes.FILETIME LastWritten;
        public uint SecretSize;
        public IntPtr Secret;
        public uint Persist, AttributeCount;
        public IntPtr Attributes, Alias, User;
    }

    [DllImport("advapi32.dll", EntryPoint = "CredReadW", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CredRead(string target, uint type, uint flags, out IntPtr credential);

    [DllImport("advapi32.dll")]
    private static extern void CredFree(IntPtr credential);

    public static byte[] Read()
    {
        IntPtr pointer;
        if (!CredRead("PocketBeagle2-sudo", 1, 0, out pointer))
        {
            int error = Marshal.GetLastWin32Error();
            if (error == 1168)
                throw new InvalidOperationException("Add the Generic Windows credential PocketBeagle2-sudo for debian.");
            throw new Win32Exception(error, "Could not read PocketBeagle2-sudo from Windows Credential Manager.");
        }

        try
        {
            var entry = (Credential)Marshal.PtrToStructure(pointer, typeof(Credential));
            if (Marshal.PtrToStringUni(entry.User) != "debian" ||
                entry.Secret == IntPtr.Zero || entry.SecretSize == 0 || entry.SecretSize % 2 != 0)
                throw new InvalidOperationException("PocketBeagle2-sudo must contain the debian password.");

            var chars = new char[entry.SecretSize / 2];
            try
            {
                Marshal.Copy(entry.Secret, chars, 0, chars.Length);
                int length = chars.Length;
                while (length > 0 && chars[length - 1] == '\0')
                    length--;
                if (length == 0)
                    throw new InvalidOperationException("PocketBeagle2-sudo contains an empty password.");
                for (int index = 0; index < length; index++)
                {
                    if (char.IsControl(chars[index]))
                        throw new InvalidOperationException("The PocketBeagle password contains a serial control character.");
                }
                var passwordLine = new byte[Encoding.UTF8.GetByteCount(chars, 0, length) + 1];
                Encoding.UTF8.GetBytes(chars, 0, length, passwordLine, 0);
                passwordLine[passwordLine.Length - 1] = 13;
                return passwordLine;
            }
            finally
            {
                Array.Clear(chars, 0, chars.Length);
                Marshal.Copy(new byte[entry.SecretSize], 0, entry.Secret, (int)entry.SecretSize);
            }
        }
        finally
        {
            CredFree(pointer);
        }
    }
}
'@
    }
    return ,([Pb2MonitorCredential]::Read())
}


function Get-Pb2BridgePort {
    param([string]$Port)

    if ($Port -notin @(Get-SerialPortNames)) { return $null }
    $device = Get-PortInventory -PortNames @($Port)
    if ($device -and ($device.VID -ne "303A" -or $device.PID -ne "1001")) {
        if ($device.VID) { throw "$Port is not the ESP32-S3 native USB Serial/JTAG port (303A:1001)." }
        return $null
    }
    return $device
}

function Get-Pb2TerminalInput {
    $key = [Console]::ReadKey($true)
    if ($key.KeyChar -ne [char]0) { return [string]$key.KeyChar }
    $escape = [string][char]27
    switch ($key.Key) {
        F12 { if ($key.Modifiers -band [ConsoleModifiers]::Control) { [ConsoleKey]::F12 } }
        UpArrow { "$escape[A" }
        DownArrow { "$escape[B" }
        RightArrow { "$escape[C" }
        LeftArrow { "$escape[D" }
        Delete { "$escape[3~" }
        Home { "$escape[H" }
        End { "$escape[F" }
    }
}

function Reset-Pb2MonitorTransport {
    param([hashtable]$State)

    $State.Buffer = ""
    $State.Generation++
    $State.LoginAttempts = 0
    $State.Phase = if ($State.Sensitive) { "Quarantine" } else { "Login" }
}

function Send-Pb2TerminalInput {
    param($Serial, [hashtable]$State, $Key)

    if ($Key -is [ConsoleKey] -and $Key -eq [ConsoleKey]::F12) {
        # An explicit operator request on a console already known to be in Linux.
        Reset-Pb2MonitorTransport $State
        $Serial.Write(([string][char]3) + "`r")
    } elseif ($Key -and $State.Phase -eq "Monitor") {
        $Serial.Write([string]$Key)
    }
}

function Send-Pb2ConsoleAction {
    param($Serial, [hashtable]$State, [string]$Action)

    switch ($Action) {
        "User" { $Serial.Write("debian`r") }
        "Password" {
            try { $passwordLine = Get-Pb2PasswordLine }
            catch {
                $State.Phase = "Rejected"
                return "Linux password unavailable in Windows Credential Manager."
            }
            try { $Serial.Write($passwordLine, 0, $passwordLine.Length) }
            finally { [Array]::Clear($passwordLine, 0, $passwordLine.Length) }
        }
        "Start" { $Serial.Write((Get-Pb2DiagnosticCommand $State.Marker)) }
    }
}

function Invoke-Pb2MonitorSession {
    param([string]$Port, [int]$Baud, [string]$LogDirectory, [switch]$LinuxRunning)

    $log = Open-UniqueMonitorLog -LogDirectory $LogDirectory -Port $Port -Prefix pb2
    $state = New-Pb2MonitorState
    $online = $false
    $seenPort = $false
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $canReadKeys = -not [Console]::IsInputRedirected
    $originalCtrlC = [Console]::TreatControlCAsInput
    try {
        if ($canReadKeys) { [Console]::TreatControlCAsInput = $true }
        Write-MonitorNote $log.Writer "PocketBeagle capture $($log.Path). Ctrl+] ends capture. Ctrl+F12 reattaches to a known running Linux console." -ShowOutput
        while ($true) {
            if ($canReadKeys -and [Console]::KeyAvailable) {
                $key = Get-Pb2TerminalInput
                if ($key -is [string] -and $key -eq [string][char]29) { return }
            }
            $device = Get-Pb2BridgePort $Port
            if (-not $device) {
                if (-not $seenPort) { Write-MonitorNote $log.Writer "Waiting for native ESP32 USB on $Port." -ShowOutput }
                $seenPort = $true
                Start-Sleep -Milliseconds 500
                continue
            }
            $serial = [IO.Ports.SerialPort]::new($Port, $Baud, [IO.Ports.Parity]::None, 8, [IO.Ports.StopBits]::One)
            $serial.Encoding = [Text.UTF8Encoding]::new($false)
            $serial.Handshake = [IO.Ports.Handshake]::None
            $serial.DtrEnable = $false
            $serial.RtsEnable = $false
            $serial.WriteTimeout = 1000
            try {
                $serial.Open()
                Write-MonitorNote $log.Writer "Connected to $Port. Capturing PocketBeagle console." -ShowOutput
                $clock.Restart()
                $reportedIdle = $false
                $pending = $null
                if ($LinuxRunning -and -not $online) {
                    Send-Pb2TerminalInput $serial $state ([ConsoleKey]::F12)
                }
                $online = $true
                while ($true) {
                    $text = $serial.ReadExisting()
                    if ($text) {
                        $clock.Restart()
                        $reportedIdle = $false
                    }
                    foreach ($event in @(Receive-Pb2MonitorText $state $text)) {
                        switch ($event.Kind) {
                            "Log" {
                                $log.Writer.Write([string]$event.Text)
                                $log.Writer.Flush()
                                [Console]::Write([string]$event.Text)
                            }
                            { $_ -in @("User", "Password", "Start") } {
                                $pending = @{ Kind = $event.Kind; Phase = $state.Phase; Generation = $state.Generation }
                            }
                            "Ready" { Write-MonitorNote $log.Writer "Linux shell confirmed. Collecting diagnostics." -ShowOutput }
                            "Rejected" {
                                Write-MonitorNote $log.Writer "Linux rejected automatic login. After updating the credential, Ctrl+F12 reattaches to the running Linux console." -ShowOutput
                            }
                        }
                    }
                    # Drain backlogged output before acting on a prompt. A newer
                    # boot boundary or phase change can invalidate the prompt.
                    if ($pending -and ($pending.Generation -ne $state.Generation -or $pending.Phase -ne $state.Phase)) {
                        $pending = $null
                    }
                    if ($pending -and $clock.ElapsedMilliseconds -ge 150 -and $serial.BytesToRead -eq 0) {
                        $note = Send-Pb2ConsoleAction $serial $state $pending.Kind
                        if ($note) { Write-MonitorNote $log.Writer $note -ShowOutput }
                        $pending = $null
                    }
                    if (-not $reportedIdle -and $clock.Elapsed.TotalSeconds -ge 30 -and $state.Phase -ne "Monitor") {
                        Write-MonitorNote $log.Writer "Console silent. Last confirmed stage: $($state.Stage)." -ShowOutput
                        $reportedIdle = $true
                    }
                    if ($canReadKeys -and [Console]::KeyAvailable) {
                        $key = Get-Pb2TerminalInput
                        if ($key -is [string] -and $key -eq [string][char]29) { return }
                        Send-Pb2TerminalInput $serial $state $key
                    }
                    Start-Sleep -Milliseconds 15
                }
            } catch [IO.IOException], [UnauthorizedAccessException], [TimeoutException], [InvalidOperationException] {
                Write-MonitorNote $log.Writer "Console transport interrupted. Last confirmed stage: $($state.Stage)." -ShowOutput
                Reset-Pb2MonitorTransport $state
                Start-Sleep -Milliseconds 500
            } finally {
                $serial.Dispose()
            }
        }
    } finally {
        if ($canReadKeys) { [Console]::TreatControlCAsInput = $originalCtrlC }
        Write-MonitorNote $log.Writer "Capture saved. Last confirmed stage: $($state.Stage). $($log.Path)" -ShowOutput
        $log.Writer.Dispose()
    }
}

if ($runPb2Monitor) {
    [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
    $selectedPort = if ($Port) {
        $normalized = ConvertTo-ManualPort $Port
        if (-not $normalized) { throw "Invalid COM port: $Port" }
        $normalized
    } else {
        Show-PortPicker -Title "POCKETBEAGLE 2 UART6 (ESP32-S3 native USB Serial/JTAG)"
    }
    if ($selectedPort) {
        if (-not $LogDirectory) { $LogDirectory = Join-Path $PSScriptRoot "..\logs\pb2" }
        Invoke-Pb2MonitorSession -Port $selectedPort -Baud $Baud -LogDirectory $LogDirectory -LinuxRunning:$LinuxRunning
    }
}
