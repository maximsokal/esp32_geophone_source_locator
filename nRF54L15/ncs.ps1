[CmdletBinding()]
param(
    [ValidateSet("build", "flash", "monitor", "cs-proof", "compare", "probe", "native-test", "ncs-test-build", "ncs-cs-test-build", "clean")]
    [string]$Action = "build",

    [string]$Port,

    [switch]$ForceRebuild,

    [ValidateRange(1200, 3000000)]
    [int]$Baud = 115200
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "..\tools\tool_encoding.ps1")
$NcsVersion = "v3.4.0"

$project = $PSScriptRoot
$app = Join-Path $project "zephyr"
$csConf = Join-Path $project "ncs\channel_sounding.conf"
$productionConf = Join-Path $project "zephyr\prj.conf"
$csTestConf = Join-Path $project "tests\ncs_native\prj.cs.conf"
$board = "xiao_nrf54l15/nrf54l15/cpuapp"
$buildRoot = Join-Path $env:USERPROFILE ".ncs-workspaces\esp32_geophone_source_locator"
$productionBuild = Join-Path $buildRoot "nrf54l15-production-v3.4.0"
$csProofBuild = Join-Path $buildRoot "nrf54l15-cs-proof-v3.4.0"
$legacyBaseBuild = Join-Path $buildRoot "nrf54l15-base-v3.4.0"
$legacyCsBuild = Join-Path $buildRoot "nrf54l15-cs-v3.4.0"
$nativeTestBuild = Join-Path $buildRoot "nrf54l15-ncs-native-v3.4.0"
$targetTestBuild = Join-Path $buildRoot "nrf54l15-ncs-target-v3.4.0"
$targetCsTestBuild = Join-Path $buildRoot "nrf54l15-ncs-cs-target-v3.4.0"

function Require-Command([string]$Name, [string]$Hint) {
    if (Get-Command $Name -ErrorAction SilentlyContinue) {
        return
    }

    if ($Name -eq "nrfutil") {
        $knownUserBin = Join-Path $env:USERPROFILE ".nrfutil\bin"
        $knownUserPath = Join-Path $knownUserBin "nrfutil.exe"
        if (Test-Path -LiteralPath $knownUserPath -PathType Leaf) {
            # VS Code tasks often start with a stale process PATH. Keep the
            # installation user-scoped and make it available only to this
            # script process and its pinned-toolchain children.
            $env:PATH = "$knownUserBin;$env:PATH"
            if (Get-Command $Name -ErrorAction SilentlyContinue) {
                return
            }
        }
    }

    throw "$Name not found. $Hint"
}

function Invoke-InPinnedToolchain {
    Require-Command "nrfutil" "Install nRF Util and NCS $NcsVersion with sdk-manager first."

    $childArgs = @(
        "sdk-manager", "toolchain", "launch",
        "--ncs-version", $NcsVersion,
        "--",
        "powershell.exe",
        "-NoLogo",
        "-NoProfile",
        "-ExecutionPolicy", "Bypass",
        "-File", $PSCommandPath,
        "-Action", $Action
    )

    if ($ForceRebuild) { $childArgs += "-ForceRebuild" }
    if ($Port) {
        $childArgs += @("-Port", $Port)
    }
    if ($Baud -ne 115200) {
        $childArgs += @("-Baud", [string]$Baud)
    }

    Write-Host "Launching pinned Nordic toolchain $NcsVersion..." -ForegroundColor Cyan
    # Native stderr may be redirected by a calling PowerShell script.
    $ErrorActionPreference = "Continue"
    & nrfutil @childArgs
    $exitCode = $LASTEXITCODE
    if ($null -eq $exitCode) {
        $exitCode = 0
    }
    exit $exitCode
}

function Test-IsWindows {
    return [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform(
        [System.Runtime.InteropServices.OSPlatform]::Windows
    )
}

function New-NoSpaceProjectAlias([string]$ProjectPath) {
    if (-not (Test-IsWindows) -or $ProjectPath -notmatch '\s') {
        return $null
    }

    Require-Command "cmd.exe" "Windows command processor is required for SUBST."

    $drive = $null
    foreach ($letter in @("P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z")) {
        if (-not (Get-PSDrive -Name $letter -ErrorAction SilentlyContinue)) {
            $drive = "${letter}:"
            break
        }
    }

    if (-not $drive) {
        throw "No free drive letter P:..Z: for the NCS no-space source alias."
    }

    & cmd.exe /d /c ('subst {0} "{1}"' -f $drive, $ProjectPath) | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "subst failed for NCS project alias: $drive -> $ProjectPath"
    }

    return $drive
}

function Remove-NoSpaceProjectAlias([string]$Drive) {
    if (-not $Drive) {
        return
    }

    & cmd.exe /d /c "subst $Drive /D" | Out-Null
}

function Test-NcsWorkspace([string]$Candidate) {
    if (-not $Candidate) {
        return $false
    }

    return (
        (Test-Path -LiteralPath (Join-Path $Candidate ".west") -PathType Container) -and
        (Test-Path -LiteralPath (Join-Path $Candidate "nrf\VERSION") -PathType Leaf)
    )
}

function Get-NcsVersionFromWorkspace([string]$TopDir) {
    $versionFile = Join-Path $TopDir "nrf\VERSION"
    if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) {
        throw "NCS VERSION file not found: $versionFile"
    }

    $parts = @{}
    foreach ($line in Get-Content -LiteralPath $versionFile) {
        if ($line -match '^\s*(VERSION_MAJOR|VERSION_MINOR|PATCHLEVEL)\s*=\s*(\d+)\s*$') {
            $parts[$matches[1]] = [int]$matches[2]
        }
    }
    foreach ($key in @("VERSION_MAJOR", "VERSION_MINOR", "PATCHLEVEL")) {
        if (-not $parts.ContainsKey($key)) {
            throw "Unable to parse $key from $versionFile"
        }
    }
    return "v$($parts.VERSION_MAJOR).$($parts.VERSION_MINOR).$($parts.PATCHLEVEL)"
}

function Get-SdkManagerDefaultInstallRoot {
    if (Test-IsWindows) {
        $systemDrive = if ($env:SystemDrive) { $env:SystemDrive } else { "C:" }
        return Join-Path $systemDrive "ncs"
    }

    if ($IsMacOS) {
        return "/opt/nordic/ncs"
    }

    return Join-Path $HOME "ncs"
}

function Invoke-SdkManager([string[]]$SdkManagerArgs) {
    Require-Command "nrfutil" "Install nRF Util and its sdk-manager command first."

    $originalHome = $env:NRFUTIL_HOME
    $redirectHome = $false

    # A launched Nordic toolchain can point NRFUTIL_HOME at a locked command
    # set. sdk-manager metadata is user-scoped, so temporarily use the normal
    # user nrfutil home without mutating the toolchain lock.
    if ($originalHome) {
        $lockPath = Join-Path $originalHome "locked"
        if (Test-Path -LiteralPath $lockPath -PathType Leaf) {
            $userHome = Join-Path $env:USERPROFILE ".nrfutil"
            New-Item -ItemType Directory -Force -Path $userHome | Out-Null
            $env:NRFUTIL_HOME = $userHome
            $redirectHome = $true
        }
    }

    $previousErrorActionPreference = $ErrorActionPreference
    try {
        $ErrorActionPreference = "Continue"
        $output = @(& nrfutil sdk-manager @SdkManagerArgs 2>&1)
        $exitCode = $LASTEXITCODE
        $ErrorActionPreference = $previousErrorActionPreference
        if ($exitCode -ne 0) {
            $details = ($output | Out-String).Trim()
            Exit-ToolFailure $exitCode "nrfutil sdk-manager $($SdkManagerArgs -join ' ') failed with exit code $exitCode. $details"
        }
        foreach ($line in $output) {
            if ($line -is [System.Management.Automation.ErrorRecord]) {
                [Console]::Error.WriteLine([string]$line)
            } else {
                $line
            }
        }
    }
    finally {
        $ErrorActionPreference = $previousErrorActionPreference
        if ($redirectHome) {
            $env:NRFUTIL_HOME = $originalHome
        }
    }
}

function Get-SdkManagerInstallRoot {
    $configOutput = @(Invoke-SdkManager @("config", "show"))

    foreach ($line in $configOutput) {
        if ($line -match '^\s*install-dir:\s*(.+?)\s*$') {
            $configured = $matches[1].Trim().Trim('"').Trim("'")
            if ($configured -and $configured -ne "unset") {
                return $configured
            }
            break
        }
    }

    return Get-SdkManagerDefaultInstallRoot
}

function Get-SdkManagerSdkDirectory {
    $listOutput = @(Invoke-SdkManager @("list", "--all-fields"))
    $versionPattern = [regex]::Escape($NcsVersion)

    foreach ($line in $listOutput) {
        # sdk-manager 1.16.x columns are:
        # SDK Type | SDK Version | SDK Status | SDK Directory | Toolchain Status
        if (
            $line -match
                "^\s*nrf\s+$versionPattern\s+Installed\s+(.+?)\s+(Installed|Not\s+Installed)\s*$"
        ) {
            return $matches[1].Trim()
        }
    }

    throw "NCS $NcsVersion SDK is not installed according to 'nrfutil sdk-manager list --all-fields'."
}

function Get-NcsTopDirFromSdkManager {
    $installRoot = Get-SdkManagerInstallRoot
    $sdkDirectory = Get-SdkManagerSdkDirectory
    $candidate = if ([System.IO.Path]::IsPathRooted($sdkDirectory)) {
        $sdkDirectory
    }
    else {
        Join-Path $installRoot $sdkDirectory
    }

    if (-not (Test-NcsWorkspace $candidate)) {
        throw "nrfutil reports NCS $NcsVersion at '$candidate', but that directory is not a west workspace with nrf\VERSION."
    }
    return $candidate
}

function Get-NcsTopDir {
    Require-Command "west" "The pinned Nordic toolchain did not expose west."

    foreach ($base in @($env:NRF_BASE, $env:ZEPHYR_BASE)) {
        if ($base) {
            $candidate = Split-Path -Parent $base
            if (Test-NcsWorkspace $candidate) {
                return $candidate
            }
        }
    }

    $topDir = $null
    try {
        $topDirOutput = @(& west topdir 2>$null)
        if ($LASTEXITCODE -eq 0 -and $topDirOutput.Count -gt 0) {
            $topDir = $topDirOutput[0]
        }
    }
    catch {
        $topDir = $null
    }

    if ($topDir) {
        $topDir = $topDir.Trim()
        if (Test-NcsWorkspace $topDir) {
            return $topDir
        }
    }

    return Get-NcsTopDirFromSdkManager
}

function Assert-NcsBaseline([string]$TopDir) {
    $actual = Get-NcsVersionFromWorkspace $TopDir
    if ($actual -ne $NcsVersion) {
        throw "nRF54L15 production is pinned to $NcsVersion, but active west workspace is $actual ($TopDir)."
    }

    $boardDir = Join-Path $TopDir "zephyr\boards\seeed\xiao_nrf54l15"
    if (-not (Test-Path -LiteralPath $boardDir -PathType Container)) {
        throw "Pinned NCS $NcsVersion does not expose the expected upstream XIAO board: $boardDir"
    }
}

function Invoke-WestBuild([string]$BuildDir, [bool]$WithChannelSoundingProof) {
    $args = @(
        "build",
        "-p", "always",
        "-d", $BuildDir,
        "-b", $board,
        $app
    )
    if ($WithChannelSoundingProof) {
        $args += @("--", "-DEXTRA_CONF_FILE=$csConf")
    }

    Write-Host ""
    Write-Host "west $($args -join ' ')"
    & west @args
    if ($LASTEXITCODE -ne 0) {
        Exit-ToolFailure $LASTEXITCODE "west build failed: $LASTEXITCODE"
    }
}

$cachePath = Join-Path $productionBuild "production-cache.json"
$header = "zephyr/nrf_build_info/nrf_build_info.h"
$requiredFiles = @(
    "domains.yaml", "CMakeCache.txt", "zephyr/CMakeCache.txt", $header,
    "zephyr/zephyr/runners.yaml", "zephyr/zephyr/.config",
    "zephyr/zephyr/zephyr.hex", "zephyr/zephyr/zephyr.bin", "zephyr/zephyr/zephyr.elf"
)

function Get-ProductionGitState {
    # The temporary drive exposes only nRF54L15, not the repository root.
    try {
        $status = @(& git -C $project status --porcelain=v2 --branch --no-ahead-behind --untracked-files=all --ignore-submodules=none 2>$null)
        if ($LASTEXITCODE -ne 0 -or $status[0] -cnotmatch '^# branch\.oid ([0-9a-f]{40})$') {
            return $null
        }
        $sha = $Matches[1]
        return @{ commit = $sha; clean = -not ($status -cnotmatch '^# ') }
    } catch {
        return $null
    }
}

function Get-ProductionInputs {
    $compiler = Get-Command arm-zephyr-eabi-gcc -CommandType Application -ErrorAction SilentlyContinue
    if (-not $compiler) { return $null }
    # Hash environment overrides rather than writing arbitrary flag values to disk.
    $settings = Get-ChildItem Env: | Where-Object {
        $_.Name -match '^(BOARD.*|CMAKE_.*|WEST_CONFIG_.*|.*CONF_FILE|.*DTC_OVERLAY_FILE|CFLAGS|CXXFLAGS|LDFLAGS|ZEPHYR_(EXTRA_)?MODULES|SHIELD|SNIPPET|FILE_SUFFIX)$'
    } | Sort-Object Name | Select-Object Name, Value
    $bytes = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json -InputObject @($settings) -Compress))
    $digest = [Security.Cryptography.SHA256]::Create()
    try { $overrides = [Convert]::ToBase64String($digest.ComputeHash($bytes)) }
    finally { $digest.Dispose() }
    $sdkManifest = Join-Path $topDir "nrf\west.yml"
    $sdkVersion = if ($env:ZEPHYR_SDK_INSTALL_DIR) { Join-Path $env:ZEPHYR_SDK_INSTALL_DIR "sdk_version" }
    return [ordered]@{
        checkout = $project
        application = $app
        board = $board
        ncs = $NcsVersion
        sdk = $topDir
        sdkVersionHash = (Get-FileHash -LiteralPath (Join-Path $topDir "nrf\VERSION") -Algorithm SHA256).Hash
        toolchain = $env:ZEPHYR_SDK_INSTALL_DIR
        variant = $env:ZEPHYR_TOOLCHAIN_VARIANT
        compiler = $compiler.Source
        compilerHash = (Get-FileHash -LiteralPath $compiler.Source -Algorithm SHA256).Hash
        west = (Get-Command west -CommandType Application).Source
        overrides = $overrides
        sdkManifest = $(if (Test-Path -LiteralPath $sdkManifest) { (Get-FileHash -LiteralPath $sdkManifest).Hash })
        sdkRelease = $(if ($sdkVersion -and (Test-Path -LiteralPath $sdkVersion)) { (Get-FileHash -LiteralPath $sdkVersion).Hash })
    }
}

function Get-ProductionHashes {
    $hashes = [ordered]@{}
    foreach ($name in $requiredFiles) {
        $path = Join-Path $productionBuild $name
        $hashes[$name] = (Get-FileHash -LiteralPath $path -Algorithm SHA256 -ErrorAction Stop).Hash
        if (-not $hashes[$name]) { throw "Missing production artifact: $path" }
    }
    return $hashes
}

function Test-ProductionIdentity([string]$Commit) {
    $lines = Get-Content -LiteralPath (Join-Path $productionBuild $header)
    $source = Get-Content -LiteralPath (Join-Path $productionBuild "zephyr/CMakeCache.txt")
    return (
        ($lines -ccontains ('#define NRF_BUILD_GIT_COMMIT "{0}"' -f $Commit)) -and
        ($lines -ccontains '#define NRF_BUILD_GIT_DIRTY 0') -and
        ($source -contains ("APPLICATION_SOURCE_DIR:PATH=" + $app.Replace('\', '/')))
    )
}

function Get-ProductionMissReason($State, $Inputs) {
    if ($ForceRebuild) { return "forced rebuild" }
    if (-not $State) { return "Git state unavailable" }
    if (-not $State.clean) { return "dirty checkout" }
    if (-not $Inputs) { return "toolchain unavailable" }
    if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) { return "no manifest" }
    try {
        $manifest = Get-Content -LiteralPath $cachePath -Raw -Encoding UTF8 | ConvertFrom-Json
        if (($manifest.schema -isnot [int] -and $manifest.schema -isnot [long]) -or $manifest.schema -ne 1 -or $manifest.clean -isnot [bool] -or -not $manifest.clean) {
            return "invalid manifest"
        }
        if ($State.commit -cne $manifest.commit) { return "new commit" }
        if (($Inputs | ConvertTo-Json -Compress) -cne ($manifest.inputs | ConvertTo-Json -Compress)) {
            return "build environment or source path changed"
        }
        $actual = Get-ProductionHashes
        foreach ($name in $requiredFiles) {
            if ($actual[$name] -cne $manifest.hashes.$name) { return "artifact checksum mismatch" }
        }
        if (-not (Test-ProductionIdentity $manifest.commit)) { return "build identity mismatch" }
    } catch {
        return "invalid manifest or missing artifact"
    }
}

function Invoke-ProductionBuild([switch]$AllowReuse) {
    $before = Get-ProductionGitState
    $inputs = Get-ProductionInputs
    if ($AllowReuse) {
        $reason = Get-ProductionMissReason $before $inputs
        if (-not $reason) {
            Probe-ProductionBuild
            Write-Host "NRF BUILD CACHE: HIT $([char]0x2014) commit and artifacts verified"
            return
        }
        Write-Host "NRF BUILD CACHE: MISS $([char]0x2014) $reason"
    }

    # Invalidate before west can truncate anything, even if the process is killed.
    if (Test-Path -LiteralPath $cachePath) { [IO.File]::Delete($cachePath) }
    Invoke-WestBuild $productionBuild $false
    Probe-ProductionBuild
    $after = Get-ProductionGitState
    if (-not ($before.clean -and $after.clean -and $before.commit -ceq $after.commit -and $inputs)) {
        Write-Host "NRF BUILD CACHE: not published (dirty, changed or unknown inputs)"
        return
    }
    if (-not (Test-ProductionIdentity $after.commit)) {
        Write-Warning "NRF BUILD CACHE: not published (build identity mismatch)"
        return
    }
    $manifest = [ordered]@{
        schema = 1
        commit = $after.commit
        clean = $true
        inputs = $inputs
        hashes = Get-ProductionHashes
    }
    $temp = "$cachePath.tmp"
    try {
        $manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $temp -Encoding UTF8
        [IO.File]::Move($temp, $cachePath)
    } finally {
        [IO.File]::Delete($temp)
    }
}

function Invoke-WestFlash([string]$BuildDir) {
    $appArtifactDir = Get-ZephyrAppArtifactDir $BuildDir
    $hexPath = Join-Path $appArtifactDir "zephyr.hex"
    if (-not (Test-Path -LiteralPath $hexPath -PathType Leaf)) {
        throw "Production zephyr.hex not found: $hexPath. Run .\nRF54L15\ncs.ps1 build first."
    }

    $padScript = Join-Path $project "pad_hex_rram_line.ps1"
    if (-not (Test-Path -LiteralPath $padScript -PathType Leaf)) {
        throw "Intel HEX RRAM padding script not found: $padScript"
    }
    $paddedHex = Join-Path (Split-Path -Parent $hexPath) "zephyr.padded.hex"
    $integrityScript = Join-Path $project "scripts\nrf_image_integrity.py"
    if (-not (Test-Path -LiteralPath $integrityScript -PathType Leaf)) {
        throw "Image integrity script not found: $integrityScript"
    }
    $integrityManifest = Join-Path (Split-Path -Parent $hexPath) "zephyr.padded.integrity.json"
    $expectedBin = Join-Path $appArtifactDir "zephyr.bin"
    $verifyScript = Join-Path $project "verify_rram_tail.ps1"
    if (-not (Test-Path -LiteralPath $verifyScript -PathType Leaf)) {
        throw "RRAM tail readback verification script not found: $verifyScript"
    }
    $rramScript = Join-Path $project "scripts\nrf54l_rram_commit.tcl"
    if (-not (Test-Path -LiteralPath $rramScript -PathType Leaf)) {
        throw "RRAM commit script not found: $rramScript"
    }
    $rramScriptTcl = $rramScript.Replace([string][char]92, "/")
    if ($rramScriptTcl.Contains("{") -or $rramScriptTcl.Contains("}")) {
        throw "RRAM commit script path contains unsupported Tcl brace characters."
    }
    $preLoadCommand = "source {$rramScriptTcl}"

    Write-Host ""
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $padScript -InputHex $hexPath -OutputHex $paddedHex
    $padExitCode = $LASTEXITCODE
    if ($padExitCode -ne 0) {
        throw "Intel HEX RRAM padding failed: $padExitCode"
    }

    Require-Command "python" "Python 3 is required to verify the padded image digest."
    & python $integrityScript prepare --input-hex $hexPath --padded-hex $paddedHex --expected-bin $expectedBin --manifest $integrityManifest
    $integrityExitCode = $LASTEXITCODE
    if ($integrityExitCode -eq 4) {
        [Console]::Error.WriteLine("nRF54L15 flash blocked: input Intel HEX is shorter than the ELF image (exit 4).")
        exit 4
    }
    if ($integrityExitCode -ne 0) {
        throw "Padded image integrity preparation failed: $integrityExitCode"
    }

    Write-Host "west flash -d $BuildDir --skip-rebuild -f $paddedHex --runner openocd -- --verify --cmd-pre-load=`"$preLoadCommand`" --cmd-load=nrf54l-load-committed" -ForegroundColor Cyan
    & west flash -d $BuildDir --skip-rebuild -f $paddedHex --runner openocd -- --verify "--cmd-pre-load=$preLoadCommand" --cmd-load=nrf54l-load-committed
    if ($LASTEXITCODE -ne 0) {
        throw "west flash failed: $LASTEXITCODE"
    }

    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $verifyScript -Hex $paddedHex -BuildAppDir $appArtifactDir -ImageManifest $integrityManifest
    $verifyExitCode = $LASTEXITCODE
    if ($verifyExitCode -eq 1) {
        throw "RRAM readback verification failed (exit 1); see diagnostics above."
    }
    if ($verifyExitCode -eq 3) {
        throw "Firmware locked up after flashing (exit 3); flash content was verified by readback."
    }
    if ($verifyExitCode -ne 0) {
        throw "RRAM tail readback check failed: $verifyExitCode; flash content was not verified."
    }
}

function Invoke-WestNativeTestBuild {
    $args = @(
        "build",
        "-p", "always",
        "-d", $nativeTestBuild,
        "-b", "native_sim",
        $nativeTestApp
    )

    Write-Host ""
    Write-Host "west $($args -join ' ')"
    & west @args
    if ($LASTEXITCODE -ne 0) {
        Exit-ToolFailure $LASTEXITCODE "west native test build failed: $LASTEXITCODE"
    }
}

function Invoke-WestNativeTestRun {
    Write-Host ""
    Write-Host "west build -d $nativeTestBuild -t run" -ForegroundColor Cyan
    & west build -d $nativeTestBuild -t run
    if ($LASTEXITCODE -ne 0) {
        Exit-ToolFailure $LASTEXITCODE "west native test run failed: $LASTEXITCODE"
    }
}

function Invoke-WestTargetTestBuild([bool]$WithChannelSounding) {
    $args = @(
        "build",
        "-p", "always",
        "-d", $targetTestBuild,
        "-b", $board,
        $nativeTestApp
    )
    if ($WithChannelSounding) {
        $productionConfCmake = $productionConf.Replace('\', '/')
        $productionOverlay = Join-Path (Split-Path -Parent $productionConf) "app.overlay"
        $productionOverlayCmake = $productionOverlay.Replace('\', '/')
        $csTestConfCmake = $csTestConf.Replace('\', '/')
        $args += @(
            "--",
            "-DCONF_FILE=$productionConfCmake",
            "-DEXTRA_CONF_FILE=$csTestConfCmake",
            "-DEXTRA_DTC_OVERLAY_FILE=$productionOverlayCmake"
        )
    }

    Write-Host ""
    Write-Host "west $($args -join ' ')"
    & west @args
    if ($LASTEXITCODE -ne 0) {
        Exit-ToolFailure $LASTEXITCODE "west NCS target test build failed: $LASTEXITCODE"
    }
}

function Assert-ConfigLine([string[]]$Config, [string]$Line) {
    if ($Config -notcontains $Line) {
        throw "Resolved Kconfig missing: $Line"
    }
}

function Get-ZephyrAppArtifactDir([string]$BuildDir) {
    # NCS v3.4.0 runs this application through sysbuild. The outer
    # <build>/zephyr directory belongs to sysbuild itself; the actual app
    # writes .config and zephyr.elf under <build>/zephyr/zephyr.
    $sysbuildAppDir = Join-Path $BuildDir "zephyr\zephyr"
    if (Test-Path -LiteralPath $sysbuildAppDir -PathType Container) {
        return $sysbuildAppDir
    }

    return Join-Path $BuildDir "zephyr"
}

function Probe-ProductionBuild {
    $appZephyrDir = Get-ZephyrAppArtifactDir $productionBuild
    $configPath = Join-Path $appZephyrDir ".config"
    if (-not (Test-Path -LiteralPath $configPath -PathType Leaf)) {
        throw "Production build config not found: $configPath. Run .\nRF54L15\ncs.ps1 build first."
    }

    $config = Get-Content -LiteralPath $configPath
    foreach ($line in @(
        "CONFIG_GPIO=y",
        "CONFIG_I2C=y",
        "CONFIG_I2C_TARGET=y",
        "CONFIG_I2C_NRFX_TWIS_BUF_SIZE=144",
        "CONFIG_HWINFO=y"
    )) {
        Assert-ConfigLine $config $line
    }

    $elf = Join-Path $appZephyrDir "zephyr.elf"
    if (-not (Test-Path -LiteralPath $elf -PathType Leaf)) {
        throw "Production ELF not found after build: $elf"
    }

    Write-Host "nRF54L15 PRODUCTION_PROBE: PASS" -ForegroundColor Green
}

function Probe-CsBuild {
    $appZephyrDir = Get-ZephyrAppArtifactDir $csProofBuild
    $configPath = Join-Path $appZephyrDir ".config"
    if (-not (Test-Path -LiteralPath $configPath -PathType Leaf)) {
        throw "CS proof config not found: $configPath. Run .\nRF54L15\ncs.ps1 cs-proof first."
    }

    $config = Get-Content -LiteralPath $configPath
    foreach ($line in @(
        "CONFIG_BT=y",
        "CONFIG_BT_CENTRAL=y",
        "CONFIG_BT_PERIPHERAL=y",
        "CONFIG_BT_MAX_CONN=1",
        "CONFIG_BT_LL_SOFTDEVICE=y",
        "CONFIG_BT_LL_SOFTDEVICE_MULTIROLE=y",
        "CONFIG_BT_CHANNEL_SOUNDING=y",
        "CONFIG_BT_CTLR_CHANNEL_SOUNDING=y",
        "CONFIG_BT_CTLR_SDC_PERIPHERAL_COUNT=1",
        "CONFIG_BT_CTLR_SDC_CS_ROLE_BOTH=y",
        "CONFIG_BT_CTLR_SDC_CS_COUNT=1",
        "CONFIG_BT_CTLR_SDC_CS_MAX_ANTENNA_PATHS=1",
        "CONFIG_BT_CTLR_SDC_CS_NUM_ANTENNAS=1",
        "CONFIG_I2C_NRFX_TWIS_BUF_SIZE=144"
    )) {
        Assert-ConfigLine $config $line
    }

    foreach ($line in @(
        "# CONFIG_BT_CTLR_CHANNEL_SOUNDING_TEST is not set",
        "# CONFIG_BT_CTLR_SDC_CS_STEP_MODE3 is not set"
    )) {
        Assert-ConfigLine $config $line
    }

    $elf = Join-Path $appZephyrDir "zephyr.elf"
    if (-not (Test-Path -LiteralPath $elf -PathType Leaf)) {
        throw "CS proof ELF not found after build: $elf"
    }

    Write-Host "MAX-45 KCONFIG_PROBE: PASS" -ForegroundColor Green
}

function Show-Size([string]$Label, [string]$BuildDir) {
    Require-Command "arm-zephyr-eabi-size" "The active NCS toolchain does not expose arm-zephyr-eabi-size."
    $appZephyrDir = Get-ZephyrAppArtifactDir $BuildDir
    $elf = Join-Path $appZephyrDir "zephyr.elf"
    if (-not (Test-Path -LiteralPath $elf -PathType Leaf)) {
        throw "$Label ELF missing: $elf"
    }
    Write-Host ""
    Write-Host "===== $Label ====="
    & arm-zephyr-eabi-size $elf
    if ($LASTEXITCODE -ne 0) {
        Exit-ToolFailure $LASTEXITCODE "arm-zephyr-eabi-size failed for $Label (exit $LASTEXITCODE)"
    }
}

function Invoke-SerialMonitor {
    if ([string]::IsNullOrWhiteSpace($Port)) {
        throw "monitor requires -Port, for example: .\nRF54L15\ncs.ps1 monitor -Port COM7"
    }

    $serial = [System.IO.Ports.SerialPort]::new(
        $Port,
        $Baud,
        [System.IO.Ports.Parity]::None,
        8,
        [System.IO.Ports.StopBits]::One
    )
    $serial.ReadTimeout = 250
    $serial.DtrEnable = $true

    Write-Host "nRF54L15 serial monitor: $Port @ $Baud baud (Ctrl+C to stop)" -ForegroundColor Cyan
    try {
        $serial.Open()
        while ($true) {
            try {
                $line = $serial.ReadLine()
                Write-Host $line
            }
            catch [System.TimeoutException] {
                # Periodic timeout keeps Ctrl+C responsive without busy looping.
            }
        }
    }
    finally {
        if ($serial.IsOpen) {
            $serial.Close()
        }
        $serial.Dispose()
    }
}

$buildLock = $null
$previousEncoding = Get-ToolEncoding
try {
    . Set-ToolUtf8
    # Only the pinned child takes the lock. clean must work without west.
    if ($Action -notin @("clean", "monitor")) {
        if (-not (Get-Command "west" -ErrorAction SilentlyContinue)) {
            Invoke-InPinnedToolchain
        }
    }
    if ($Action -ne "monitor") {
        New-Item -ItemType Directory -Force -Path $buildRoot | Out-Null
        $lockPath = Join-Path $buildRoot "ncs.lock"
        try {
            $buildLock = [IO.File]::Open($lockPath, 'OpenOrCreate', 'ReadWrite', 'None')
        } catch [IO.IOException] {
            throw "Cannot acquire exclusive NCS build lock at $lockPath. $($_.Exception.Message)"
        }
    }
    if ($Action -eq "clean") {
        if (Test-Path -LiteralPath $cachePath) { [IO.File]::Delete($cachePath) }
        foreach ($path in @($productionBuild, $csProofBuild, $legacyBaseBuild, $legacyCsBuild, $nativeTestBuild, $targetTestBuild, $targetCsTestBuild)) {
            if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
        }
        Write-Host "nRF54L15 clean: PASS" -ForegroundColor Green
        exit 0
    }

    if ($Action -eq "monitor") {
        Invoke-SerialMonitor
        exit 0
    }

    $topDir = Get-NcsTopDir
    Assert-NcsBaseline $topDir

    # Zephyr does not support application/source paths containing spaces reliably.
    # Keep the checkout untouched and expose nRF54L15 through a temporary SUBST
    # drive on Windows. Build output itself stays outside the repository.
    $sourceAliasDrive = New-NoSpaceProjectAlias $project
    $buildProject = $project
    $nativeTestApp = Join-Path $buildProject "tests\ncs_native"
    if ($sourceAliasDrive) {
        $buildProject = "$sourceAliasDrive\"
        $app = Join-Path $buildProject "zephyr"
        $csConf = Join-Path $buildProject "ncs\channel_sounding.conf"
        $productionConf = Join-Path $buildProject "zephyr\prj.conf"
        $csTestConf = Join-Path $buildProject "tests\ncs_native\prj.cs.conf"
        $nativeTestApp = Join-Path $buildProject "tests\ncs_native"
        Write-Host "NCS source alias: $buildProject -> $project"
    }

    $zephyrBase = Join-Path $topDir "zephyr"
    $originalZephyrBase = $env:ZEPHYR_BASE
    $env:ZEPHYR_BASE = $zephyrBase

    Push-Location $buildProject
    try {
        switch ($Action) {
            "build" {
                Invoke-ProductionBuild
                Write-Host "nRF54L15 production build: PASS" -ForegroundColor Green
            }
            "flash" {
                Invoke-ProductionBuild -AllowReuse
                Write-Host "NRF FLASH: using verified production image"
                Invoke-WestFlash $productionBuild
                Write-Host "nRF54L15 production flash: PASS" -ForegroundColor Green
            }
            "cs-proof" {
                Invoke-WestBuild $csProofBuild $true
                Probe-CsBuild
                Write-Host "MAX-45 cs-proof: PASS" -ForegroundColor Green
            }
            "compare" {
                Invoke-ProductionBuild
                Invoke-WestBuild $csProofBuild $true
                Probe-CsBuild
                Show-Size "PRODUCTION" $productionBuild
                Show-Size "CHANNEL_SOUNDING_PROOF" $csProofBuild
                Write-Host "MAX-45 compare: PASS" -ForegroundColor Green
            }
            "probe" {
                Probe-CsBuild
                Show-Size "CHANNEL_SOUNDING_PROOF" $csProofBuild
                Write-Host "MAX-45 probe: PASS" -ForegroundColor Green
            }
            "native-test" {
                Invoke-WestNativeTestBuild
                Invoke-WestNativeTestRun
                Write-Host "nRF54L15 NCS native tests: PASS" -ForegroundColor Green
            }
            "ncs-test-build" {
                Invoke-WestTargetTestBuild $false
                Write-Host "nRF54L15 NCS target test build: PASS" -ForegroundColor Green
            }
            "ncs-cs-test-build" {
                $targetTestBuild = $targetCsTestBuild
                Invoke-WestTargetTestBuild $true
                Write-Host "nRF54L15 NCS Channel Sounding test build: PASS" -ForegroundColor Green
            }
        }
    }
    finally {
        Pop-Location
        Remove-NoSpaceProjectAlias $sourceAliasDrive
        if ($null -eq $originalZephyrBase) {
            Remove-Item Env:ZEPHYR_BASE -ErrorAction SilentlyContinue
        }
        else {
            $env:ZEPHYR_BASE = $originalZephyrBase
        }
    }
} finally {
    if ($buildLock) { $buildLock.Dispose() }
    . Restore-ToolEncoding $previousEncoding
}
