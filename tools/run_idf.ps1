[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet("build", "flash", "monitor", "size", "size-components")]
    [string]$Action,

    [string]$ProjectPath = ".",
    [string]$BuildDir,
    [string]$Sdkconfig,
    [string]$Port,
    [switch]$NoReset,
    [switch]$AutoBuild,
    [switch]$ForceRebuild,
    [string]$Target,
    [ValidateSet("default", "debug", "performance", "emulator", "emulator-wdt", "emulator-rec", "pb2-split", "pb2-split-bench")]
    [string]$Profile = "default",
    [ValidateSet("legacy", "pb2-split")]
    [string]$HardwareRevision,

    [ValidateRange(1, 32)]
    [int]$Jobs = 2
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "tool_encoding.ps1")

function Resolve-ProjectPath([string]$InputPath) {
    $candidate = if ([IO.Path]::IsPathRooted($InputPath)) {
        $InputPath
    } else {
        Join-Path $PSScriptRoot (Join-Path ".." $InputPath)
    }
    return (Resolve-Path -LiteralPath $candidate).Path
}

function Invoke-Checked([string]$FilePath, [object[]]$Arguments, [string]$LogPath = $null) {
    Write-Host ("> {0} {1}" -f $FilePath, ($Arguments -join " "))
    $previousErrorActionPreference = $ErrorActionPreference
    $log = $null
    try {
        if ($LogPath) {
            $log = [IO.StreamWriter]::new($LogPath, $false, [Text.UTF8Encoding]::new($true))
        }
        # Windows PowerShell can wrap native stderr in ErrorRecord objects.
        # Keep those diagnostics visible and decide success from the native exit code.
        $ErrorActionPreference = 'Continue'
        if ($log) {
            & $FilePath @Arguments 2>&1 | ForEach-Object {
                $line = "$_"
                $log.WriteLine($line)
                $line
            } -ErrorAction Stop
        } else {
            & $FilePath @Arguments
        }
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorActionPreference
        if ($log) { $log.Dispose() }
    }
    if ($exitCode -ne 0) {
        $failure = [InvalidOperationException]::new("Command failed with exit code ${exitCode}: $FilePath")
        $failure.Data["ToolExitCode"] = $exitCode
        throw $failure
    }
}

function Write-IdfSizeReport([string]$BuildPath, [string]$Report, [string]$LogPath) {
    $description = Get-Content -LiteralPath (Join-Path $BuildPath "project_description.json") -Raw -Encoding UTF8 |
        ConvertFrom-Json
    if (-not $description.app_elf) {
        throw "No application ELF is named in project_description.json for $BuildPath."
    }
    $elf = Join-Path $BuildPath $description.app_elf
    $map = [IO.Path]::ChangeExtension($elf, ".map")
    foreach ($artifact in @($elf, $map)) {
        if (-not (Test-Path -LiteralPath $artifact -PathType Leaf)) {
            throw "Existing ESP-IDF build artifact is missing: $artifact"
        }
    }
    # Match the IDF 5.5 report options while avoiding the idf.py build target.
    $arguments = @("-m", "esp_idf_size", "--ng", "--unify", "--no-color")
    if ($Report -eq "size-components") { $arguments += "--archives" }
    Invoke-Checked $pythonPath ($arguments + $map) $LogPath
}


function Sync-RequiredSdkconfig([string]$ConfigPath) {
    if ([string]::IsNullOrWhiteSpace($ConfigPath) -or
        -not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) {
        return
    }

    $content = [IO.File]::ReadAllText($ConfigPath)
    # Existing sdkconfig overrides sdkconfig.tls.defaults on incremental builds.
    $softwareSha = [regex]::Replace($content, '(?m)^CONFIG_MBEDTLS_HARDWARE_SHA=y(?=\r?$)', '# CONFIG_MBEDTLS_HARDWARE_SHA is not set')
    if ($softwareSha -ne $content) {
        [IO.File]::WriteAllText($ConfigPath, $softwareSha)
        $content = $softwareSha
        Write-Host "Migrated local sdkconfig to software SHA for TLS DMA headroom."
    }
    $pattern = '(?m)^CONFIG_FATFS_FS_LOCK=\d+[ \t]*\r?\n?'
    $required = 'CONFIG_FATFS_FS_LOCK=7'
    $matches = [regex]::Matches($content, $pattern)
    if ($matches.Count -eq 1 -and $matches[0].Value.Trim() -eq $required) {
        return
    }

    $withoutStaleValues = [regex]::Replace($content, $pattern, '')
    $updated = $withoutStaleValues.TrimEnd() + [Environment]::NewLine + $required + [Environment]::NewLine
    if ($updated -ne $content) {
        [IO.File]::WriteAllText($ConfigPath, $updated)
        Write-Host ("Migrated local sdkconfig requirement: {0}" -f $required)
    }
}

# The static Wi-Fi buffers use internal DMA-capable RAM that the SD driver needs (board log 2026-11-14). A local
# sdkconfig keeps the values it was generated with, so the budget is migrated like CONFIG_FATFS_FS_LOCK.
function Sync-WifiBufferBudget([string]$ConfigPath) {
    if ([string]::IsNullOrWhiteSpace($ConfigPath) -or
        -not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) {
        return
    }
    $content = [IO.File]::ReadAllText($ConfigPath)
    $updated = $content
    foreach ($entry in @(
        @{ Key = "CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM"; Value = 4 },
        @{ Key = "CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM"; Value = 4 },
        @{ Key = "CONFIG_ESP32_WIFI_STATIC_RX_BUFFER_NUM"; Value = 4 },
        @{ Key = "CONFIG_ESP32_WIFI_STATIC_TX_BUFFER_NUM"; Value = 4 }
    )) {
        $updated = [regex]::Replace(
            $updated,
            ('(?m)^' + $entry.Key + '=\d+'),
            ($entry.Key + '=' + $entry.Value))
    }
    # Wi-Fi code in IRAM takes ~18 KB of the internal RAM that TLS, SDSPI and task creation need (ESP-EMU 2026-11-16).
    foreach ($key in @("CONFIG_ESP_WIFI_IRAM_OPT", "CONFIG_ESP_WIFI_RX_IRAM_OPT", "CONFIG_ESP32_WIFI_IRAM_OPT", "CONFIG_ESP32_WIFI_RX_IRAM_OPT")) {
        $updated = [regex]::Replace($updated, ('(?m)^' + $key + '=y\s*$'), ('# ' + $key + ' is not set'))
    }
    if ($updated -ne $content) {
        [IO.File]::WriteAllText($ConfigPath, $updated)
        Write-Host "Migrated local sdkconfig Wi-Fi static buffer budget (RX 4, TX 4, IRAM optimisation off)."
    }
}

# The CPU runs at its maximum, 240 MHz. A local sdkconfig keeps the 160 MHz it was generated with.
function Sync-CpuFrequency([string]$ConfigPath) {
    if ([string]::IsNullOrWhiteSpace($ConfigPath) -or
        -not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) {
        return
    }
    $content = [IO.File]::ReadAllText($ConfigPath)
    $updated = $content
    foreach ($prefix in @("CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ", "CONFIG_ESP32S3_DEFAULT_CPU_FREQ")) {
        $updated = [regex]::Replace($updated, ('(?m)^' + $prefix + '_160=y\s*$'), ('# ' + $prefix + '_160 is not set'))
        $updated = [regex]::Replace($updated, ('(?m)^# ' + $prefix + '_240 is not set\s*$'), ($prefix + '_240=y'))
    }
    $updated = [regex]::Replace($updated, '(?m)^CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=160\s*$', 'CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240')
    $updated = [regex]::Replace($updated, '(?m)^CONFIG_ESP32S3_DEFAULT_CPU_FREQ_MHZ=160\s*$', 'CONFIG_ESP32S3_DEFAULT_CPU_FREQ_MHZ=240')
    if ($updated -ne $content) {
        [IO.File]::WriteAllText($ConfigPath, $updated)
        Write-Host "Migrated local sdkconfig CPU frequency to 240 MHz."
    }
}

function Sync-LvglSdkconfigMigration([string]$ConfigPath) {
    if ([string]::IsNullOrWhiteSpace($ConfigPath) -or
        -not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) {
        return
    }

    $content = [IO.File]::ReadAllText($ConfigPath)
    $updated = $content

    # LVGL 9.6 still accepts these LVGL 9.5 sdkconfig entries for
    # compatibility, but emits compiler warnings when they are non-empty.
    # Remove only obsolete non-default values; keep the generated =0/=""
    # entries so a normal subsequent build does not trigger another reconfigure.
    foreach ($pattern in @(
        '(?m)^CONFIG_LV_MEM_SIZE_KILOBYTES=(?!0(?:\r?$)).*(?:\r?\n|$)',
        '(?m)^CONFIG_LV_MEM_POOL_EXPAND_SIZE_KILOBYTES=(?!0(?:\r?$)).*(?:\r?\n|$)',
        '(?m)^CONFIG_LV_ASSERT_HANDLER_INCLUDE="[^\"]+"(?:\r?\n|$)',
        '(?m)^CONFIG_LV_ASSERT_HANDLER_INCLUDE_IS_NON_EMPTY=y(?:\r?\n|$)'
    )) {
        $updated = [regex]::Replace($updated, $pattern, '')
    }

    if ($updated -ne $content) {
        [IO.File]::WriteAllText($ConfigPath, $updated)
        Write-Host "Migrated stale LVGL 9.5 compatibility settings from sdkconfig."
    }
}

$idfPath = "C:\Espressif\frameworks\esp-idf-v5.5.4"
$pythonPath = "C:\Espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe"
$idfPyPath = Join-Path $idfPath "tools\idf.py"
$ninjaPath = "C:\Espressif\tools\ninja\1.12.1\ninja.exe"
$checkPortsPath = Join-Path $PSScriptRoot "check_serial_ports.ps1"

$previousEncoding = Get-ToolEncoding
try {
    . Set-ToolUtf8

    $project = Resolve-ProjectPath $ProjectPath
    $profileResolution = $null
    $profileHelperPath = Join-Path $PSScriptRoot "idf_profile.py"
    $profileInheritedDefaults = $env:SDKCONFIG_DEFAULTS
    $profileCmakeInclude = $null
    if ([string]::IsNullOrWhiteSpace($BuildDir)) {
        $BuildDir = if ($Profile -eq "default") {
            "build"
        } elseif ($Profile -eq "emulator") {
            ".test-build/idf-emulator"
        } elseif ($Profile -eq "emulator-wdt") {
            ".test-build/idf-emulator-wdt"
        } elseif ($Profile -eq "emulator-rec") {
            ".test-build/idf-emulator-rec"
        } elseif ($Profile -in @("pb2-split", "pb2-split-bench")) {
            ".test-build/idf-$Profile"
        } else {
            "build-profile-$Profile"
        }
    }
    $build = if ([IO.Path]::IsPathRooted($BuildDir)) {
        (Resolve-Path -LiteralPath $BuildDir -ErrorAction SilentlyContinue).Path
    } else {
        Join-Path $project $BuildDir
    }
    if ([string]::IsNullOrWhiteSpace($build)) {
        $build = if ([IO.Path]::IsPathRooted($BuildDir)) {
            [IO.Path]::GetFullPath($BuildDir)
        } else {
            Join-Path $project $BuildDir
        }
    }
    if ($Action -in @("size", "size-components")) {
        Write-IdfSizeReport $build $Action (Join-Path $build "idf-$Action.txt")
        return
    }

    foreach ($required in @($pythonPath, $idfPyPath, $ninjaPath, $checkPortsPath)) {
        if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
            throw "Required ESP-IDF tool is missing: $required"
        }
    }

    $sdkconfigPath = $null
    if (-not [string]::IsNullOrWhiteSpace($Sdkconfig)) {
        $sdkconfigPath = if ([IO.Path]::IsPathRooted($Sdkconfig)) {
            [IO.Path]::GetFullPath($Sdkconfig)
        } else {
            [IO.Path]::GetFullPath((Join-Path $project $Sdkconfig))
        }
    }
    if ($Profile -ne "default") {
        if ($Action -ne "build" -and -not ($Action -eq "flash" -and $Profile -in @("pb2-split", "pb2-split-bench"))) {
            throw "Only the pb2-split profile may be selected when flashing."
        }
        if (-not (Test-Path -LiteralPath $profileHelperPath -PathType Leaf)) {
            throw "Required ESP-IDF profile resolver is missing: $profileHelperPath"
        }

        $resolveArgs = @(
            $profileHelperPath,
            "resolve",
            "--profile",
            $Profile.ToLowerInvariant(),
            "--project",
            $project
        )
        if (-not [string]::IsNullOrWhiteSpace($profileInheritedDefaults)) {
            $resolveArgs += @("--inherited-defaults", $profileInheritedDefaults)
        }
        $resolutionJson = & $pythonPath @resolveArgs
        if ($LASTEXITCODE -ne 0) {
            Exit-ToolFailure $LASTEXITCODE "ESP-IDF profile resolution failed with exit code $LASTEXITCODE."
        }
        $profileResolution = ($resolutionJson -join [Environment]::NewLine) | ConvertFrom-Json

        $expectedBuild = [IO.Path]::GetFullPath([string]$profileResolution.build_dir)
        if ($PSBoundParameters.ContainsKey("BuildDir") -and
            [IO.Path]::GetFullPath($build) -ne $expectedBuild) {
            throw "-Profile $Profile uses its isolated build directory: $expectedBuild"
        }
        if ($PSBoundParameters.ContainsKey("Sdkconfig") -and
            [IO.Path]::GetFullPath($sdkconfigPath) -ne [IO.Path]::GetFullPath([string]$profileResolution.sdkconfig)) {
            throw "-Profile $Profile uses its isolated sdkconfig: $($profileResolution.sdkconfig)"
        }
        $build = $expectedBuild
        $sdkconfigPath = [string]$profileResolution.sdkconfig
    }

    $env:IDF_PATH = $idfPath
    $env:IDF_TOOLS_PATH = "C:\Espressif"
    $env:IDF_PYTHON_ENV_PATH = "C:\Espressif\python_env\idf5.5_py3.11_env"
    $env:ESP_ROM_ELF_DIR = "C:\Espressif\tools\esp-rom-elfs\20241011"
    $toolBins = @(
        "C:\Espressif\tools\xtensa-esp-elf\esp-14.2.0_20260121\xtensa-esp-elf\bin",
        "C:\Espressif\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin",
        "C:\Espressif\tools\xtensa-esp-elf-gdb\14.2_20240122\bin",
        "C:\Espressif\tools\riscv32-esp-elf-gdb\14.2_20240122\bin",
        "C:\Espressif\tools\cmake\3.30.2\bin",
        "C:\Espressif\tools\ninja\1.12.1",
        "C:\Espressif\python_env\idf5.5_py3.11_env\Scripts"
    )
    $env:Path = (($toolBins -join ";") + ";" + [Environment]::GetEnvironmentVariable("Path", "Process"))

    Push-Location $project
    try {
        Write-Host ("ESP-IDF 5.5.4 | Python: {0}" -f $pythonPath)
        Write-Host ("Project: {0} | Build: {1}" -f $project, $build)

        $steps = @($Action)
        if ($AutoBuild -or $ForceRebuild) {
            if ($Action -ne "flash" -or $Profile -ne "pb2-split" -or $HardwareRevision -ne "pb2-split") {
                throw "Automatic build requires production flash with the pb2-split harness."
            }
            $rebuild = $ForceRebuild.IsPresent
            if (-not $rebuild) {
                $checkArgs = @($resolveArgs)
                $checkArgs[1] = "verify-flash"
                & $pythonPath @checkArgs --check-inputs
                $rebuild = $LASTEXITCODE -ne 0
            }
            if ($rebuild) {
                Write-Host "ESP32: building pb2-split before flash."
                $steps = @("build", "flash")
            } else {
                Write-Host "ESP32: reusing verified pb2-split image. Skipping build."
            }
        }
        switch ($steps) {
            "build" {
                $previousSdkconfig = $env:SDKCONFIG
                try {
                    if ($profileResolution) {
                        if ($Profile -eq "pb2-split") {
                            $inputArgs = @($resolveArgs)
                            $inputArgs[1] = "inputs"
                            $beforeBuild = & $pythonPath @inputArgs
                            if ($LASTEXITCODE -ne 0) { throw "Could not fingerprint ESP32 inputs." }
                            $proof = $profileResolution.evidence_json
                            if (Test-Path -LiteralPath $proof) { Remove-Item -LiteralPath $proof }
                        }
                        $prepareArgs = @(
                            $profileHelperPath,
                            "prepare-cmake",
                            "--profile",
                            $Profile.ToLowerInvariant(),
                            "--project",
                            $project
                        )
                        if (-not [string]::IsNullOrWhiteSpace($profileInheritedDefaults)) {
                            $prepareArgs += @("--inherited-defaults", $profileInheritedDefaults)
                        }
                        $profileCmakeInclude = & $pythonPath @prepareArgs
                        if ($LASTEXITCODE -ne 0) {
                            Exit-ToolFailure $LASTEXITCODE "ESP-IDF profile CMake preparation failed with exit code $LASTEXITCODE."
                        }
                        $profileCmakeInclude = [string]$profileCmakeInclude
                        $env:SDKCONFIG = $sdkconfigPath
                    }

                    if (-not (Test-Path -LiteralPath $build -PathType Container)) {
                        New-Item -ItemType Directory -Path $build -Force | Out-Null
                    }
                    if (-not [string]::IsNullOrWhiteSpace($Target)) {
                        $targetArgs = @($idfPyPath, "-B", $build)
                        if ($profileResolution) {
                            $targetArgs += @("-D", "SDKCONFIG=$sdkconfigPath")
                            $targetArgs += @("-D", "CMAKE_PROJECT_INCLUDE_BEFORE=$profileCmakeInclude")
                        }
                        $targetArgs += @("set-target", $Target)
                        Invoke-Checked $pythonPath $targetArgs
                    }
                    $effectiveSdkconfig = if ($sdkconfigPath) {
                        $sdkconfigPath
                    } else {
                        Join-Path $project "sdkconfig"
                    }
                    Sync-RequiredSdkconfig $effectiveSdkconfig
                    Sync-WifiBufferBudget $effectiveSdkconfig
                    Sync-CpuFrequency $effectiveSdkconfig
                    Sync-LvglSdkconfigMigration $effectiveSdkconfig

                    $reconfigureArgs = @($idfPyPath, "-B", $build)
                    if ($sdkconfigPath) {
                        $reconfigureArgs += @("-D", "SDKCONFIG=$sdkconfigPath")
                    }
                    if ($profileResolution) {
                        $reconfigureArgs += @(
                            "-D",
                            "CMAKE_PROJECT_INCLUDE_BEFORE=$profileCmakeInclude"
                        )
                    }
                    $reconfigureArgs += "reconfigure"
                    Invoke-Checked $pythonPath $reconfigureArgs
                    Invoke-Checked $ninjaPath @("-C", $build, "-j", $Jobs)

                    if ($profileResolution) {
                        Write-IdfSizeReport $build "size" ([string]$profileResolution.size_report)
                        Write-IdfSizeReport $build "size-components" ([string]$profileResolution.size_components_report)

                        $evidenceArgs = @(
                            $profileHelperPath,
                            "record-evidence",
                            "--profile",
                            $Profile.ToLowerInvariant(),
                            "--project",
                            $project
                        )
                        if (-not [string]::IsNullOrWhiteSpace($profileInheritedDefaults)) {
                            $evidenceArgs += @("--inherited-defaults", $profileInheritedDefaults)
                        }
                        if ($Profile -eq "pb2-split") {
                            $evidenceArgs += @("--expected-inputs", $beforeBuild)
                        }
                        $evidencePath = & $pythonPath @evidenceArgs
                        if ($LASTEXITCODE -ne 0) {
                            Exit-ToolFailure $LASTEXITCODE "ESP-IDF build evidence generation failed with exit code $LASTEXITCODE."
                        }
                        Write-Host ("PROFILE_BUILD_EVIDENCE: {0}" -f $evidencePath)
                    }
                } finally {
                    if ($null -eq $previousSdkconfig) {
                        Remove-Item Env:SDKCONFIG -ErrorAction SilentlyContinue
                    } else {
                        $env:SDKCONFIG = $previousSdkconfig
                    }
                }
            }
            "flash" {
                if ($Profile -in @("pb2-split", "pb2-split-bench")) {
                    if ($HardwareRevision -and $HardwareRevision -ne "pb2-split") {
                        throw "The pb2-split image requires the pb2-split harness."
                    }
                    Invoke-Checked $pythonPath @($profileHelperPath, "verify-flash", "--profile", $Profile, "--project", $project)
                } elseif ($project -eq (Resolve-ProjectPath ".")) {
                    if ($HardwareRevision -ne "legacy") {
                        throw "Select -Profile pb2-split for the rewired instrument. Legacy wiring requires explicit -HardwareRevision legacy."
                    }
                    $compiledConfig = Join-Path $build "config/sdkconfig.h"
                    if (-not (Test-Path -LiteralPath $compiledConfig -PathType Leaf) -or
                        (Select-String -LiteralPath $compiledConfig -Pattern '^#define CONFIG_APP_SPLIT_SENSOR_I2C 1$' -Quiet)) {
                        throw "A verified legacy build configuration is required for this flash path."
                    }
                }
                if ($Port -eq "auto") {
                    $Port = & (Join-Path $PSScriptRoot "resolve_esp32_flash_port.ps1")
                    Write-Host "ESP32-S3 programming adapter: CH343 on $Port"
                }
                if ([string]::IsNullOrWhiteSpace($Port)) {
                    throw "-Port is required for flash."
                }
                & $checkPortsPath -Ports $Port
                if (-not $?) {
                    throw "Serial port check failed."
                }
                if ($Profile -in @("pb2-split", "pb2-split-bench")) {
                    # idf.py flash can rebuild its prerequisites after verification.
                    # Write exactly the image approved by preflight, using IDF's flash arguments.
                    $flashConfig = Get-Content -LiteralPath (Join-Path $build "flasher_args.json") -Raw | ConvertFrom-Json
                    $esptool = $flashConfig.extra_esptool_args
                    $flashCommand = @("-m", "esptool", "--chip", $esptool.chip, "--port", $Port,
                                      "--before", $esptool.before, "--after", $esptool.after)
                    if (-not $esptool.stub) { $flashCommand += "--no-stub" }
                    $flashCommand += @("write_flash", "@flash_args")
                    Push-Location -LiteralPath $build
                    try {
                        Invoke-Checked $pythonPath $flashCommand
                    } finally {
                        Pop-Location
                    }
                } else {
                    Invoke-Checked $pythonPath @($idfPyPath, "-B", $build, "-p", $Port, "flash")
                }
            }
            "monitor" {
                if ([string]::IsNullOrWhiteSpace($Port)) {
                    throw "-Port is required for monitor."
                }
                & $checkPortsPath -Ports $Port
                if (-not $?) {
                    throw "Serial port check failed."
                }
                $monitorArgs = @($idfPyPath, "-B", $build, "-p", $Port, "monitor")
                if ($NoReset) { $monitorArgs += "--no-reset" }
                Invoke-Checked $pythonPath $monitorArgs
            }
        }
    } finally {
        Pop-Location
    }
} catch {
    if ($_.Exception.Data.Contains("ToolExitCode")) {
        Exit-ToolFailure $_.Exception.Data["ToolExitCode"] $_.Exception.Message
    }
    throw
} finally {
    . Restore-ToolEncoding $previousEncoding
}
