function Invoke-Pb2SshInput {
    param([string[]]$Arguments, [byte[]]$InputLine)

    $ErrorActionPreference = "Stop"
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = (Get-Command ssh.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
    # ProcessStartInfo.ArgumentList is unavailable in Windows PowerShell 5.1.
    $start.Arguments = (($Arguments | ForEach-Object {
        '"' + (($_ -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1') + '"'
    }) -join ' ')
    $start.UseShellExecute = $false
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.StandardOutputEncoding = [Text.Encoding]::UTF8
    $process = [Diagnostics.Process]::Start($start)
    try {
        try {
            $process.StandardInput.BaseStream.Write($InputLine, 0, $InputLine.Length)
        } finally {
            $process.StandardInput.Close()
        }
        while ($null -ne ($line = $process.StandardOutput.ReadLine())) {
            Write-Host $line
        }
        $process.WaitForExit()
        return $process.ExitCode
    } finally {
        $process.Dispose()
    }
}
