[CmdletBinding(DefaultParameterSetName = "Replay")]
param(
    [Parameter(ParameterSetName = "Replay", Mandatory = $true)]
    [string]$LogPath,

    [Parameter(ParameterSetName = "Live", Mandatory = $true)]
    [string]$Port,

    [Parameter(Mandatory = $true)]
    [ValidateRange(0, 100000000)]
    [int]$ExpectedDistanceMm,

    [Parameter(Mandatory = $true)]
    [ValidateRange(0, 100000000)]
    [int]$MaxErrorMm,

    [ValidateRange(1, 100)]
    [int]$Repeats = 20,

    [ValidateRange(0.0, 1.0)]
    [double]$MinSuccessRate = 0.90,

    [ValidateRange(0, 1000)]
    [int]$MinConfidence = 500,

    [ValidateRange(-1, 100000000)]
    [int]$MaxStdDevMm = -1,

    [ValidateRange(1, 3600)]
    [int]$TimeoutSeconds = 180,

    [string]$OutputDir = "artifacts\nrf-cs-accuracy-hil",

    [switch]$FixtureConfirmed,
    [switch]$Flash,
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..")).Path
$project = Join-Path $repo "tests\target\nrf_cs_accuracy_hil"
$resolvedOutputDir = if ([IO.Path]::IsPathRooted($OutputDir)) {
    [IO.Path]::GetFullPath($OutputDir)
} else {
    [IO.Path]::GetFullPath((Join-Path $repo $OutputDir))
}
$buildDir = Join-Path $resolvedOutputDir "build"

New-Item -ItemType Directory -Force -Path $resolvedOutputDir | Out-Null

function Invoke-PowerShellChecked([string[]]$Arguments) {
    Write-Host ("> powershell.exe {0}" -f ($Arguments -join " "))
    & powershell.exe @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "PowerShell child command failed with exit code $LASTEXITCODE"
    }
}

function Resolve-InputLog([string]$Path) {
    $candidate = if ([IO.Path]::IsPathRooted($Path)) {
        $Path
    } else {
        Join-Path $repo $Path
    }
    if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) {
        throw "Channel Sounding HIL log not found: $candidate"
    }
    return [IO.Path]::GetFullPath($candidate)
}

function Capture-LiveLog([string]$SerialPortName, [string]$CapturePath) {
    $serial = [System.IO.Ports.SerialPort]::new(
        $SerialPortName,
        115200,
        [System.IO.Ports.Parity]::None,
        8,
        [System.IO.Ports.StopBits]::One
    )
    $serial.ReadTimeout = 250
    $serial.DtrEnable = $true
    $lines = [System.Collections.Generic.List[string]]::new()
    $watch = [Diagnostics.Stopwatch]::StartNew()

    Write-Host "Opening ESP32 HIL capture port $SerialPortName @ 115200..." -ForegroundColor Cyan
    try {
        $serial.Open()
        while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
            try {
                $line = $serial.ReadLine()
                $lines.Add($line)
                Write-Host $line
                if ($line -match '^NRF_CS_ACCURACY_HIL_END\s*$') {
                    break
                }
            }
            catch [System.TimeoutException] {
                # Keep polling so the timeout and Ctrl+C behavior remain bounded.
            }
        }
    }
    finally {
        if ($serial.IsOpen) {
            $serial.Close()
        }
        $serial.Dispose()
        [IO.File]::WriteAllLines($CapturePath, $lines)
    }

    return $CapturePath
}

function Read-HilSamples([string]$Path) {
    $samples = [System.Collections.Generic.List[object]]::new()
    $parseErrors = [System.Collections.Generic.List[string]]::new()
    $topologyReady = $false

    $cycles = [System.Collections.Generic.HashSet[long]]::new()
    $phase = 'ready'
    $declared = 0
    foreach ($line in Get-Content -LiteralPath $Path) {
        if ($line -notmatch '^NRF_CS_ACCURACY_HIL_') { continue }
        if ($phase -eq 'ready' -and $line -cmatch '^NRF_CS_ACCURACY_HIL_READY version=1 repeats=(\d+)\s*$') {
            $declared = [int]$matches[1]
            $phase = 'topology'
        } elseif ($phase -eq 'topology' -and $line -cmatch '^NRF_CS_ACCURACY_HIL_TOPOLOGY main=(\d+) remote=(\d+) assigned=2\s*$') {
            $main = [int]$matches[1]
            $remote = [int]$matches[2]
            $topologyReady = $main -ne $remote
            $phase = 'samples'
        } elseif ($phase -eq 'samples' -and $line -cmatch '^NRF_CS_ACCURACY_HIL_END\s*$') {
            $phase = 'done'
        } elseif ($phase -eq 'samples' -and $line -cmatch '^NRF_CS_ACCURACY_HIL_SAMPLE\s+(\{.*\})\s*$') {
            try {
                $row = $matches[1] | ConvertFrom-Json
                foreach ($field in 'cycle_id','node_a','node_b','pair_count','pair_index','state','distance_mm','confidence',
                                   'scheduler_quality_flags','provider_quality_flags','attempts','valid_samples','last_failure','error_code') {
                    if ($row.$field -isnot [long] -and $row.$field -isnot [int]) { throw "Invalid $field" }
                }
                if ($row.cycle_id -le 0 -or $row.cycle_id -gt 4294967295 -or !$cycles.Add($row.cycle_id)) {
                    throw "Invalid or duplicate cycle $($row.cycle_id)"
                }
                if ($row.pair_count -ne 1 -or $row.pair_index -ne 0 -or
                    !(($row.node_a -eq $main -and $row.node_b -eq $remote) -or
                      ($row.node_a -eq $remote -and $row.node_b -eq $main))) { throw 'Unexpected pair' }
                # v1 runs both directions even without full_rotation (nrf_cs_scheduler.c).
                # Each direction stops at the first success or its third failure.
                # UNKNOWN/PENDING are not completed pairs (nrf_cs_scheduler.h).
                if ($row.state -notin 2,3,4,5,6 -or $row.last_failure -notin 0,1,2,3,4) {
                    throw "Invalid terminal state or failure in cycle $($row.cycle_id)"
                }
                if ($row.valid_samples -lt 0 -or $row.valid_samples -gt $row.attempts -or $row.valid_samples -gt 2 -or
                    $row.attempts -lt 1 -or $row.attempts -gt 6) {
                    throw "Impossible counters in cycle $($row.cycle_id)"
                }
                if ($row.state -eq 2 -and ($row.distance_mm -lt 0 -or $row.valid_samples -lt 1)) {
                    throw "Invalid distance result in cycle $($row.cycle_id)"
                }
                if ($row.provider_quality_flags -lt 0 -or $row.provider_quality_flags -gt 65535 -or
                    $row.distance_mm -lt -2147483648 -or $row.distance_mm -gt 2147483647 -or
                    $row.error_code -ne 0 -or $row.confidence -lt 0 -or $row.confidence -gt 1000 -or
                    $row.scheduler_quality_flags -lt 0 -or $row.scheduler_quality_flags -gt 65535) { throw 'Invalid measurement' }
                $samples.Add($row)
            } catch {
                $parseErrors.Add($_.Exception.Message)
            }
        } else {
            $parseErrors.Add("Unexpected HIL record during $phase")
        }
    }
    if ($phase -ne 'done') { $parseErrors.Add('Missing END or incomplete run') }
    if ($samples.Count -ne $declared) { $parseErrors.Add('Declared cycle count mismatch') }

    return [pscustomobject]@{
        Samples = $samples.ToArray()
        ParseErrors = $parseErrors.ToArray()
        TopologyReady = $topologyReady
    }
}

function Get-Percentile([double[]]$Values, [double]$Fraction) {
    if ($Values.Count -eq 0) {
        return $null
    }
    $sorted = @($Values | Sort-Object)
    $index = [int][Math]::Ceiling($sorted.Count * $Fraction) - 1
    $index = [Math]::Max(0, [Math]::Min($sorted.Count - 1, $index))
    return [double]$sorted[$index]
}

function Get-StandardDeviation([double[]]$Values) {
    if ($Values.Count -lt 2) {
        return 0.0
    }
    $mean = ($Values | Measure-Object -Average).Average
    $sum = 0.0
    foreach ($value in $Values) {
        $delta = $value - $mean
        $sum += $delta * $delta
    }
    return [Math]::Sqrt($sum / ($Values.Count - 1))
}

function Evaluate-HilSamples(
    [object[]]$Samples,
    [bool]$TopologyReady,
    [int]$ParseErrorCount)
{
    $all = @($Samples | Where-Object {
        $_.pair_count -eq 1 -and $_.pair_index -eq 0
    })
    $fatalSchedulerQuality = 2 + 4 + 8 + 16 + 32
    $accepted = @($all | Where-Object {
        $_.state -eq 2 -and
        $_.distance_mm -ge 0 -and
        $_.confidence -ge $MinConfidence -and
        (($_.scheduler_quality_flags -band $fatalSchedulerQuality) -eq 0)
    })
    $qualityRejected = @($all | Where-Object {
        $_.state -eq 2 -and
        (($_.scheduler_quality_flags -band $fatalSchedulerQuality) -ne 0 -or
         $_.confidence -lt $MinConfidence)
    })

    $distances = @($accepted | ForEach-Object { [double]$_.distance_mm })
    $errors = @($accepted | ForEach-Object {
        [Math]::Abs([double]$_.distance_mm - $ExpectedDistanceMm)
    })
    $successRate = if ($all.Count -gt 0) {
        [double]$accepted.Count / [double]$all.Count
    } else {
        0.0
    }
    $mean = if ($distances.Count -gt 0) {
        [double](($distances | Measure-Object -Average).Average)
    } else {
        $null
    }
    $bias = if ($null -ne $mean) { $mean - $ExpectedDistanceMm } else { $null }
    $p95 = Get-Percentile $errors 0.95
    $maxError = if ($errors.Count -gt 0) { [double](($errors | Measure-Object -Maximum).Maximum) } else { $null }
    $stddev = Get-StandardDeviation $distances
    $stddevLimit = if ($MaxStdDevMm -lt 0) { [double]$MaxErrorMm } else { [double]$MaxStdDevMm }

    $reasons = [System.Collections.Generic.List[string]]::new()
    if (-not $TopologyReady) { $reasons.Add("missing two-node topology marker") }
    if ($ParseErrorCount -gt 0) { $reasons.Add("invalid HIL evidence") }
    if ($all.Count -lt $Repeats) { $reasons.Add("sample count $($all.Count) is below requested $Repeats") }
    if ($successRate -lt $MinSuccessRate) { $reasons.Add("success rate $successRate is below $MinSuccessRate") }
    if ($accepted.Count -eq 0) { $reasons.Add("no quality-approved valid pair samples") }
    if ($null -ne $p95 -and $p95 -gt $MaxErrorMm) { $reasons.Add("p95 error $p95 mm exceeds $MaxErrorMm mm") }
    if ($null -ne $maxError -and $maxError -gt $MaxErrorMm) { $reasons.Add("maximum error $maxError mm exceeds $MaxErrorMm mm") }
    if ($null -ne $bias -and [Math]::Abs($bias) -gt $MaxErrorMm) { $reasons.Add("absolute bias $([Math]::Abs($bias)) mm exceeds $MaxErrorMm mm") }
    if ($stddev -gt $stddevLimit) { $reasons.Add("repeatability standard deviation $stddev mm exceeds $stddevLimit mm") }

    $evidenceComplete =
        $TopologyReady -and $ParseErrorCount -eq 0 -and
        $all.Count -ge $Repeats
    $metricsPass =
        $evidenceComplete -and $accepted.Count -gt 0 -and
        $successRate -ge $MinSuccessRate -and
        $null -ne $p95 -and $p95 -le $MaxErrorMm -and
        $null -ne $maxError -and $maxError -le $MaxErrorMm -and
        $null -ne $bias -and [Math]::Abs($bias) -le $MaxErrorMm -and
        $stddev -le $stddevLimit

    if (-not $FixtureConfirmed) { $reasons.Add("fixture confirmation was not supplied") }
    $status = if (-not $evidenceComplete -or -not $FixtureConfirmed) {
        "BLOCKED"
    } elseif (-not $metricsPass) {
        "FAIL"
    } else {
        "PASS"
    }

    return [pscustomobject][ordered]@{
        status = $status
        expected_distance_mm = $ExpectedDistanceMm
        max_error_mm = $MaxErrorMm
        max_stddev_mm = $stddevLimit
        requested_repeats = $Repeats
        sample_count = $all.Count
        accepted_sample_count = $accepted.Count
        quality_rejected_count = $qualityRejected.Count
        success_rate = [Math]::Round($successRate, 6)
        mean_distance_mm = if ($null -ne $mean) { [Math]::Round($mean, 3) } else { $null }
        bias_mm = if ($null -ne $bias) { [Math]::Round($bias, 3) } else { $null }
        p95_abs_error_mm = if ($null -ne $p95) { [Math]::Round($p95, 3) } else { $null }
        max_abs_error_mm = if ($null -ne $maxError) { [Math]::Round($maxError, 3) } else { $null }
        repeatability_stddev_mm = if ($accepted.Count -gt 0) { [Math]::Round($stddev, 3) } else { $null }
        topology_ready = $TopologyReady
        fixture_confirmed = [bool]$FixtureConfirmed
        parse_error_count = $ParseErrorCount
        failure_reasons = @($reasons)
    }
}

try {
    if ($PSCmdlet.ParameterSetName -eq "Replay" -and $Flash) {
        throw "-Flash is only valid with a live -Port capture."
    }
    if ($PSCmdlet.ParameterSetName -eq "Live" -and $Flash -and $SkipBuild) {
        Write-Host "Live flash requested with -SkipBuild; using the existing HIL build." -ForegroundColor Yellow
    }

    if ($PSCmdlet.ParameterSetName -eq "Live") {
        $runIdf = Join-Path $repo "tools\run_idf.ps1"
        if (-not $SkipBuild) {
            Invoke-PowerShellChecked @(
                "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass",
                "-File", $runIdf,
                "-Action", "build",
                "-ProjectPath", $project,
                "-BuildDir", $buildDir,
                "-Target", "esp32s3",
                "-Jobs", "2"
            )
        }
        if ($Flash) {
            Invoke-PowerShellChecked @(
                "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass",
                "-File", $runIdf,
                "-Action", "flash",
                "-ProjectPath", $project,
                "-BuildDir", $buildDir,
                "-Port", $Port
            )
        }
        $capturePath = Join-Path $resolvedOutputDir ("capture-{0}.log" -f (Get-Date -Format "yyyyMMdd-HHmmss"))
        $inputLog = Capture-LiveLog $Port $capturePath
    } else {
        $inputLog = Resolve-InputLog $LogPath
    }

    $parsed = Read-HilSamples $inputLog
    $summary = Evaluate-HilSamples $parsed.Samples $parsed.TopologyReady $parsed.ParseErrors.Count
    $summary | Add-Member -NotePropertyName mode -NotePropertyValue $PSCmdlet.ParameterSetName
    $summary | Add-Member -NotePropertyName evidence_errors -NotePropertyValue $parsed.ParseErrors
    $summary | Add-Member -NotePropertyName input_log -NotePropertyValue $inputLog
    $summaryPath = Join-Path $resolvedOutputDir "summary.json"
    [IO.File]::WriteAllText($summaryPath, ($summary | ConvertTo-Json -Depth 6))

    Write-Host ""
    Write-Host ("[{0}] NRF_CS_ACCURACY_HIL_RESULT: {1}" -f $summary.mode, $summary.status) -ForegroundColor $(
        if ($summary.status -eq "PASS") { "Green" } elseif ($summary.status -eq "FAIL") { "Red" } else { "Yellow" }
    )
    Write-Host ($summary | ConvertTo-Json -Depth 6)
    Write-Host "Summary: $summaryPath"

    if ($summary.status -eq "PASS") { exit 0 }
    if ($summary.status -eq "FAIL") { exit 1 }
    exit 2
}
catch {
    Write-Host "[$($PSCmdlet.ParameterSetName)] NRF_CS_ACCURACY_HIL_RESULT: BLOCKED" -ForegroundColor Yellow
    Write-Host ("reason={0}" -f $_.Exception.Message)
    exit 2
}
