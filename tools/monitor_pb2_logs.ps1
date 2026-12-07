[CmdletBinding()]
param(
    [string]$Port = $env:PB2_UART_PORT,
    [ValidateRange(1200, 3000000)][int]$Baud = 9600,
    [string]$LogDirectory,
    [switch]$LibraryOnly
)

$ErrorActionPreference = "Stop"
$runPb2Monitor = -not $LibraryOnly
. (Join-Path $PSScriptRoot "monitor_esp32_logs.ps1") -LibraryOnly

function New-Pb2MonitorState {
    return @{
        Phase = "Login"
        Buffer = ""
        Marker = "PB2_JOURNAL_" + [guid]::NewGuid().ToString("N")
    }
}

function Receive-Pb2MonitorText {
    param([hashtable]$State, [AllowEmptyString()][string]$Text)

    $State.Buffer += $Text.Replace("`r", "")
    $loginPattern = '(?m)^BeagleBone login:[ \t]*(?:\n)?\z'
    if ($State.Phase -eq "Marker") {
        $marker = [regex]::Match($State.Buffer, '(?m)^' + $State.Marker + '\n')
        if ($marker.Success) {
            $State.Buffer = $State.Buffer.Substring($marker.Index + $marker.Length)
            $State.Phase = "Journal"
            [pscustomobject]@{ Kind = "Ready"; Text = "" }
        }
    }
    if ($State.Phase -eq "Journal") {
        $login = [regex]::Match($State.Buffer, $loginPattern)
        if ($login.Success) { $State.Buffer = $State.Buffer.Substring(0, $login.Index) }
        $end = $State.Buffer.LastIndexOf("`n")
        if ($end -ge 0) {
            foreach ($line in $State.Buffer.Substring(0, $end).Split([char]10)) {
                [pscustomobject]@{ Kind = "Log"; Text = (Remove-AnsiSequences $line) }
            }
            $State.Buffer = $State.Buffer.Substring($end + 1)
        }
        if ($login.Success) {
            $State.Buffer = ""
            $State.Phase = "Password"
            [pscustomobject]@{ Kind = "User"; Text = "" }
        } elseif ($State.Buffer.Length -gt 262144) {
            throw "PocketBeagle UART sent more than 256 KiB without a line ending."
        }
        return
    }

    # Suppress authentication traffic, including any unexpected password echo.
    if ($State.Buffer.Length -gt 8192) { $State.Buffer = $State.Buffer.Substring($State.Buffer.Length - 8192) }
    $prompt = (Remove-AnsiSequences $State.Buffer) -replace '\x1B\][^\x07\x1B]*(?:\x07|\x1B\\)', ''
    $event = $null
    if ($State.Phase -eq "Shell" -and ($prompt -match '(?m)^Login incorrect\b' -or $prompt -match $loginPattern)) {
        $State.Phase = "Rejected"
        $event = "Rejected"
    } elseif ($State.Phase -eq "Login" -and $prompt -match $loginPattern) {
        $State.Phase = "Password"
        $event = "User"
    } elseif ($State.Phase -eq "Password" -and $prompt -match '(?mi)^Password:[ \t]*\z') {
        $State.Phase = "Shell"
        $event = "Password"
    } elseif ($State.Phase -in @("Login", "Shell") -and $prompt -match '(?m)^debian@BeagleBone:[^\n]*\$[ \t]*\z') {
        $State.Phase = "Marker"
        $event = "Start"
    }
    if ($event) {
        $State.Buffer = ""
        [pscustomobject]@{ Kind = $event; Text = "" }
    }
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

function Assert-Pb2Adapter {
    param([string]$Port)

    $device = Get-PortInventory -PortNames @($Port)
    if ($device.VID -eq "1D6B" -and $device.PID -eq "0104") {
        throw "$Port is the PocketBeagle's built-in USB serial port. Select the separate USB-UART adapter wired to P1.30/P1.32."
    }
    if ($device.IsEspressif) { throw "$Port belongs to Espressif. Select the PocketBeagle USB-UART adapter." }
}

function Invoke-Pb2MonitorSession {
    param(
        [string]$Port,
        [int]$Baud,
        [string]$LogDirectory
    )

    $log = Open-UniqueMonitorLog -LogDirectory $LogDirectory -Port $Port -Prefix pb2
    try {
        Write-MonitorNote $log.Writer "PocketBeagle 2 UART: $Port at $Baud baud | File: $($log.Path) | Ctrl+C to stop." -ShowOutput
        $failedOpens = 0
        while ($true) {
            Assert-Pb2Adapter $Port
            $serial = [IO.Ports.SerialPort]::new($Port, $Baud, [IO.Ports.Parity]::None, 8, [IO.Ports.StopBits]::One)
            $serial.Encoding = [Text.UTF8Encoding]::new($false)
            $serial.WriteTimeout = 2000
            $state = New-Pb2MonitorState
            try {
                try {
                    $serial.Open()
                } catch [IO.IOException], [UnauthorizedAccessException], [InvalidOperationException] {
                    $failedOpens++
                    if ($failedOpens -eq 1 -or $failedOpens % 30 -eq 0) {
                        Write-MonitorNote $log.Writer "Waiting for $Port ($($_.Exception.Message))." -ShowOutput
                    }
                    Start-Sleep -Seconds 1
                    continue
                }
                $failedOpens = 0
                Write-MonitorNote $log.Writer "Connected to $Port. Waiting for the BeagleBone login prompt." -ShowOutput
                # Interrupt a journal left running when the adapter was unplugged.
                $serial.Write(([string][char]3) + "`r")
                $clock = [Diagnostics.Stopwatch]::StartNew()
                $nextPrompt = 4
                while ($true) {
                    $priorPhase = $state.Phase
                    foreach ($event in @(Receive-Pb2MonitorText $state ($serial.ReadExisting()))) {
                        switch ($event.Kind) {
                            "User" { $serial.Write("debian`r") }
                            "Password" {
                                $passwordLine = Get-Pb2PasswordLine
                                try { $serial.Write($passwordLine, 0, $passwordLine.Length) }
                                finally { [Array]::Clear($passwordLine, 0, $passwordLine.Length) }
                            }
                            "Start" {
                                $serial.Write("printf '\n%s\n' '$($state.Marker)'; exec journalctl --boot --lines=50 --follow --no-pager --output=short-iso`r")
                            }
                            "Ready" { Write-MonitorNote $log.Writer "Journal capture active." -ShowOutput }
                            "Log" { Write-MonitorOutputLine $log.Writer $event.Text -ShowOutput }
                            "Rejected" { throw "Debian rejected the Generic Windows credential PocketBeagle2-sudo." }
                        }
                    }
                    if ($state.Phase -ne $priorPhase) { $clock.Restart() }
                    if ($state.Phase -eq "Login") {
                        if ($clock.Elapsed.TotalSeconds -ge 90) {
                            throw "No BeagleBone login on $Port at $Baud baud. Check the adapter, wiring and ttyS7 service."
                        }
                        if ($clock.Elapsed.TotalSeconds -ge $nextPrompt) {
                            $serial.Write("`r")
                            $nextPrompt += 4
                        }
                    } elseif ($state.Phase -ne "Journal" -and $clock.Elapsed.TotalSeconds -ge 25) {
                        throw "PocketBeagle UART did not complete the $($state.Phase) step. Check the baud rate and Debian login."
                    }
                    Start-Sleep -Milliseconds 80
                }
            } catch [IO.IOException], [UnauthorizedAccessException], [TimeoutException] {
                Write-MonitorNote $log.Writer "UART connection lost ($($_.Exception.Message)); reconnecting to $Port." -ShowOutput
                Start-Sleep -Seconds 1
            } finally {
                if ($serial.IsOpen -and $state.Phase -in @("Marker", "Journal")) {
                    try { $serial.Write([string][char]3) } catch {}
                }
                try { $serial.Dispose() } catch {}
            }
        }
    } finally {
        Write-MonitorNote $log.Writer "PocketBeagle 2 capture saved: $($log.Path)" -ShowOutput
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
        Show-PortPicker -Title "POCKETBEAGLE 2 UART JOURNAL (select the external P1 adapter)"
    }
    if ($selectedPort) {
        Assert-Pb2Adapter $selectedPort
        if (-not $LogDirectory) { $LogDirectory = Join-Path $PSScriptRoot "..\logs\pb2" }
        Invoke-Pb2MonitorSession -Port $selectedPort -Baud $Baud -LogDirectory $LogDirectory
    }
}
