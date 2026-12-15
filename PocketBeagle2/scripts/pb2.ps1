param(
    [Parameter(Mandatory = $true)]
    [ValidateSet(
        "doctor",
        "build-host",
        "test-host",
        "test-board",
        "build-arm64",
        "deploy",
        "deploy-storage",
        "run",
        "stop",
        "monitor",
        "debug",
        "build-pru",
        "load-pru",
        "stop-pru",
        "install-overlay",
        "hil-uart",
        "hil-adc",
        "benchmark-adc",
        "benchmark-storage",
        "benchmark-transport",
        "pull-logs",
        "clean",
        "flash-sd",
        "test-virtual-pru",
        "test-virtual-record",
        "test-virtual-pipeline",
        "test-virtual-uart",
        "test-virtual-dual-board",
        "test-all-virtual"
    )]
    [string]$Action,

    [int]$DiskNumber = -1,

    [string]$Pb2Host = $(if ($env:PB2_HOST) { $env:PB2_HOST } else { "192.168.7.2" }),
    [string]$Pb2User = $(if ($env:PB2_USER) { $env:PB2_USER } else { "debian" }),
    [string]$RemoteDir = $(if ($env:PB2_REMOTE_DIR) { $env:PB2_REMOTE_DIR } else { "/home/debian/pb2_locator" }),
    [string]$EspTty = $env:PB2_ESP_TTY,
    [string]$WslDistro = $(if ($env:PB2_WSL_DISTRO) { $env:PB2_WSL_DISTRO } else { "Ubuntu" }),
    [string]$Preset = "host-debug",
    [ValidateSet("wait-for-shutdown", "standalone-reboot")]
    [string]$MaintenanceAction = "wait-for-shutdown",
    [switch]$VsCodeTask
)

$ErrorActionPreference = "Stop"

$pb2RootWin = Split-Path -Parent $PSScriptRoot
$repoRootWin = Split-Path -Parent $pb2RootWin

function Convert-ToWslPath([string]$WinPath) {
    $resolved = (Resolve-Path $WinPath).Path
    if ($resolved -match '^([A-Za-z]):\\(.*)$') {
        $drive = $matches[1].ToLowerInvariant()
        $rest = $matches[2] -replace '\\', '/'
        return "/mnt/$drive/$rest"
    }
    throw "Cannot convert path to WSL path: $WinPath"
}

function Invoke-WslBash([string]$Script) {
    $pb2Wsl = Convert-ToWslPath $pb2RootWin
    $cmd = "cd '$pb2Wsl' && $Script"
    & wsl -d $WslDistro -- bash -lc $cmd
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

function Test-Pb2SdRestore {
    # Use a separate build. ESP-EMU 0.49.0 stalls on the analog keypad ADC.
    $build = Join-Path $repoRootWin ".test-build/pb2-sd-emu"
    New-Item -ItemType Directory -Force -Path $build | Out-Null
    $config = Join-Path $build "sdkconfig"
    $defaults = Get-Content -LiteralPath (Join-Path $repoRootWin "sdkconfig.pb2-split.defaults")
    ($defaults + "# CONFIG_APP_KEYPAD_ENABLED is not set") | Set-Content -LiteralPath $config -Encoding ascii
    powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRootWin "tools/run_idf.ps1") `
        -Action build -BuildDir $build -Sdkconfig $config -Jobs 10
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Invoke-WslBash "cd .. && python3 tools/run_pb2_sd_emu.py .test-build/pb2-sd-emu"
}

function Assert-BoardReachable {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    & ssh -o BatchMode=yes -o ConnectTimeout=5 "$Pb2User@$Pb2Host" "true" 2>$null
    $rc = $LASTEXITCODE
    $ErrorActionPreference = $prev
    if ($rc -ne 0) {
        Write-Host "[pb2] SKIPPED / UNREACHABLE: Cannot reach $Pb2User@$Pb2Host via SSH." -ForegroundColor Yellow
        Write-Host "[pb2] Set PB2_HOST / PB2_USER or connect the PocketBeagle 2 A1 SSH link with the instrument on its normal supply. Avoid USB backfeed." -ForegroundColor Yellow
        exit 2
    }
}

function Wait-ProductionSsh([string[]]$SshOptions, [string]$Target) {
    # The USB network on a cold PB2 can come up after the first 5 s connect timeout.
    $startupWait = [Diagnostics.Stopwatch]::StartNew()
    $waiting = $false
    do {
        $probeOutput = & ssh @SshOptions "true" 2>&1
        $probeExit = $LASTEXITCODE
        if ($probeExit -eq 0) { return }

        $probeMessage = $probeOutput -join "`n"
        if ($probeExit -ne 255 -or $probeMessage -notmatch '(?m)^ssh: connect to host .+ port [0-9]+: (Connection timed out|Connection refused|Network is unreachable|No route to host)\s*$') {
            break
        }
        if (-not $waiting) {
            Write-Host "[pb2] Waiting for SSH on $Target (up to 30 seconds during boot)..."
            $waiting = $true
        }
        Start-Sleep -Seconds 1
    } while ($startupWait.Elapsed.TotalSeconds -lt 25)

    if ($probeMessage) { Write-Host $probeMessage }
    throw "SSH unavailable: $Target"
}

function Build-LocalPru {
    $cgt = Join-Path $repoRootWin ".tools\ti-cgt-pru-2.3.3\ti-cgt-pru_2.3.3"
    $clpru = Join-Path $cgt "bin\clpru.exe"
    if (-not (Test-Path $clpru)) {
        throw "TI PRU CGT not found at $clpru"
    }
    Push-Location $repoRootWin
    try {
        New-Item -ItemType Directory -Force "PocketBeagle2/pru/build" | Out-Null
        & $clpru -v3 -O2 --endian=little -I"$cgt/include" -IPocketBeagle2/pru/include --define=PB2_PRU_HOST_ADAPTER=0 PocketBeagle2/pru/acquisition/main_pru1.c PocketBeagle2/pru/acquisition/pru1_ad7606.c PocketBeagle2/pru/acquisition/pru1_ad7606_asm.asm -z -i"$cgt/lib" "-llibc.a" PocketBeagle2/pru/linker/AM62x_PRU1.cmd -o PocketBeagle2/pru/build/pb2_pru1_ad7606.out
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }
}

switch ($Action) {
    "build-host" {
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug"
    }
    "test-host" {
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug"
    }
    "test-board" {
        Assert-BoardReachable
        $protoDir = Join-Path $repoRootWin "components\pb2_protocol"
        $eventsDir = Join-Path $repoRootWin "components\geophone_events"
        $locDir = Join-Path $repoRootWin "components\localization"
        $pb2Src = Join-Path $pb2RootWin "src"
        $pb2Inc = Join-Path $pb2RootWin "include"
        $pb2PruInc = Join-Path $pb2RootWin "pru\include"
        $pb2Tests = Join-Path $pb2RootWin "tests"

        & ssh "$Pb2User@$Pb2Host" "mkdir -p '$RemoteDir/src_build/proto' '$RemoteDir/src_build/events' '$RemoteDir/src_build/loc/stubs' '$RemoteDir/src_build/pb2'"
        & scp -r "$protoDir\*" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/proto/"
        & scp -r "$eventsDir\*.c" "$eventsDir\include" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/events/"
        & scp "$locDir\localization.c" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/loc/"
        & scp -r "$locDir\include" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/loc/"
        & scp "$locDir\tests\stubs\esp_err.h" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/loc/stubs/"
        & scp -r "$pb2Inc" "$pb2Src" "$pb2Tests" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/pb2/"
        & scp -r "$pb2PruInc" "${Pb2User}@${Pb2Host}:$RemoteDir/src_build/pb2/pru_include"

        $buildAndRun = @'
set -e
cd ~/pb2_locator/src_build
mkdir -p bin
gcc -std=c11 -O2 -Wall -Wextra -Werror -Iproto/include -c proto/pb2_cobs.c -o bin/pb2_cobs.o
gcc -std=c11 -O2 -Wall -Wextra -Werror -Iproto/include -c proto/pb2_crc32c.c -o bin/pb2_crc32c.o
gcc -std=c11 -O2 -Wall -Wextra -Werror -Iproto/include -c proto/pb2_protocol.c -o bin/pb2_protocol.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include \
  pb2/src/acquisition/mock_source.cpp pb2/src/acquisition/pru_ring_consumer.cpp \
  pb2/src/diagnostics/runtime_info.cpp pb2/src/hardware/pinmap_a0.cpp \
  pb2/src/power/shutdown_fsm.cpp pb2/src/storage/geoseis_v2_writer.cpp \
  pb2/src/transport/uart_transport.cpp bin/pb2_cobs.o bin/pb2_crc32c.o bin/pb2_protocol.o \
  -c 2>/dev/null || true
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/acquisition/mock_source.cpp -c -o bin/mock_source.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/acquisition/pru_ring_consumer.cpp -c -o bin/pru_ring_consumer.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/diagnostics/runtime_info.cpp -c -o bin/runtime_info.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/hardware/pinmap_a0.cpp -c -o bin/pinmap_a0.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/power/shutdown_fsm.cpp -c -o bin/shutdown_fsm.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/storage/geoseis_v2_writer.cpp -c -o bin/geoseis_v2_writer.o
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/src/transport/uart_transport.cpp -c -o bin/uart_transport.o
CORE_OBJS="bin/mock_source.o bin/pru_ring_consumer.o bin/runtime_info.o bin/pinmap_a0.o bin/shutdown_fsm.o bin/geoseis_v2_writer.o bin/uart_transport.o bin/pb2_cobs.o bin/pb2_crc32c.o bin/pb2_protocol.o"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/tests/unit/test_mock_source.cpp $CORE_OBJS -o bin/pb2_unit_tests
gcc -std=c11 -O2 -Wall -Wextra -Werror -Iproto/include proto/tests/pb2_protocol_test.c bin/pb2_cobs.o bin/pb2_crc32c.o bin/pb2_protocol.o -lm -o bin/pb2_protocol_c_tests
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/tests/integration/test_pty_transport.cpp $CORE_OBJS -o bin/pb2_pty_tests
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/tests/unit/test_phase3_4.cpp $CORE_OBJS -o bin/pb2_phase3_4_tests
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ipb2/include -Ipb2/pru_include -Iproto/include pb2/tests/unit/test_geoseis_v2.cpp $CORE_OBJS -o bin/pb2_geoseis_v2_tests
gcc -std=c11 -O2 -Ievents/include -Iloc/include -Iloc/stubs -c events/*.c loc/localization.c
mv *.o bin/
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Ievents/include -Iloc/include -Iloc/stubs pb2/tests/unit/test_shared_math.cpp bin/geophone_event_*.o bin/localization.o -lm -o bin/pb2_shared_math_tests
for t in pb2_unit_tests pb2_protocol_c_tests pb2_pty_tests pb2_phase3_4_tests pb2_geoseis_v2_tests pb2_shared_math_tests; do
  echo "=== $t (on-board aarch64) ==="
  ./bin/$t
done
'@
        $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($buildAndRun))
        & ssh "$Pb2User@$Pb2Host" "echo '$b64' | base64 -d | bash"
        exit $LASTEXITCODE
    }
    "build-arm64" {
        Invoke-WslBash "cmake --preset arm64-release && cmake --build --preset arm64-release"
    }
    "clean" {
        $buildDir = Join-Path $pb2RootWin "build"
        if (Test-Path $buildDir) {
            Remove-Item -Recurse -Force $buildDir
            Write-Host "[pb2] Cleaned $buildDir"
        } else {
            Write-Host "[pb2] Nothing to clean ($buildDir absent)"
        }
    }
    "flash-sd" {
        if ($DiskNumber -lt 0) {
            Get-Disk | Where-Object { $_.BusType -eq "USB" -or $_.BusType -eq "SD" } | Format-Table Number,FriendlyName,BusType,@{N='SizeGB';E={[math]::Round($_.Size/1GB,2)}}
            throw "Specify -DiskNumber <N> (only USB/SD removable disks are allowed)."
        }
        $flashScript = Join-Path $PSScriptRoot "deploy\flash_sd.ps1"
        & $flashScript -DiskNumber $DiskNumber
        exit $LASTEXITCODE
    }
    "doctor" {
        Assert-BoardReachable
        $docPath = Join-Path $PSScriptRoot "doctor\pb2_doctor.sh"
        & scp $docPath "${Pb2User}@${Pb2Host}:/tmp/pb2_doctor.sh"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & ssh "$Pb2User@$Pb2Host" "sed -i 's/\r$//' /tmp/pb2_doctor.sh && bash /tmp/pb2_doctor.sh"
        exit $LASTEXITCODE
    }
    "deploy" {
        Invoke-WslBash "cmake --preset arm64-release && cmake --build --preset arm64-release"
        Assert-BoardReachable
        $bin = Join-Path $pb2RootWin "build\arm64-release\pb2_node"
        $cfg = Join-Path $pb2RootWin "config\board_a1.json"
        & ssh "$Pb2User@$Pb2Host" "mkdir -p '$RemoteDir/bin' '$RemoteDir/config'"
        & scp $bin "${Pb2User}@${Pb2Host}:$RemoteDir/bin/pb2_node"
        & scp $cfg "${Pb2User}@${Pb2Host}:$RemoteDir/config/board_a1.json"
        & ssh "$Pb2User@$Pb2Host" "chmod +x '$RemoteDir/bin/pb2_node'"
        Write-Host "[pb2] Deployed pb2_node to ${Pb2User}@${Pb2Host}:$RemoteDir"
    }
    "deploy-storage" {
        $logDir = Join-Path $pb2RootWin "logs"
        New-Item -ItemType Directory -Force $logDir | Out-Null
        $log = Join-Path $logDir ("production-{0}-{1}.log" -f (Get-Date -Format "yyyyMMdd-HHmmss"), $PID)
        Start-Transcript -Path $log | Out-Null
        $localStage = $null
        $remoteStage = $null
        $passwordLine = $null
        $target = "$Pb2User@$Pb2Host"
        $sshOptions = @("-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=3")
        $sudoSshOptions = $sshOptions + @("-o", "StrictHostKeyChecking=yes", "-T", $target)
        $readSshOptions = @("-n") + $sudoSshOptions
        try {
            $ErrorActionPreference = "Continue"
            Wait-ProductionSsh -SshOptions $readSshOptions -Target $target

            $script = Join-Path $PSScriptRoot "deploy/pb2-deploy-storage.sh"
            $encoded = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes(
                [IO.File]::ReadAllText($script).Replace("`r`n", "`n")))
            . (Join-Path $repoRootWin "tools/pb2_windows_credential.ps1")
            . (Join-Path $PSScriptRoot "deploy/pb2-ssh-input.ps1")
            $passwordLine = Get-Pb2PasswordLine -User $Pb2User
            $passwordLine[$passwordLine.Length - 1] = 10
            # sudo reads only the password from SSH stdin. The privileged shell
            # receives the script on a separate pipe, including with NOPASSWD.
            $run = 'sudo -S -k -p ' + "''" + ' -- bash -c ''printf %s "$1" | base64 -d | bash -s -- "${@:2}"'' pb2 ' + $encoded
            $rc = Invoke-Pb2SshInput -Arguments ($sudoSshOptions + "$run preflight 2>&1") -InputLine $passwordLine
            $needsReboot = $rc -eq 10
            if ($needsReboot -and $MaintenanceAction -ne "standalone-reboot") {
                Write-Host "[pb2] No reboot requested. Maintenance guard remains armed."
                if ($VsCodeTask) { exit 0 }
                exit 10
            }
            if ($rc -notin @(0, 10)) { throw "Board preflight failed (exit $rc)" }

            Invoke-WslBash "cmake --preset arm64-release -B build/arm64-storage -DPB2_STATIC_NODE=ON -DPB2_BUILD_TESTS=OFF && cmake --build build/arm64-storage --target pb2_node"
            Build-LocalPru
            $ErrorActionPreference = "Stop"
            $localStage = Join-Path ([IO.Path]::GetTempPath()) ("pb2-prod-" + [Guid]::NewGuid().ToString("N"))
            New-Item -ItemType Directory $localStage | Out-Null
            Copy-Item (Join-Path $pb2RootWin "build/arm64-storage/pb2_node") (Join-Path $localStage "pb2_node")
            Copy-Item (Join-Path $pb2RootWin "pru/build/pb2_pru1_ad7606.out") (Join-Path $localStage "pb2_pru1_ad7606_v4.out")
            $starter = [IO.File]::ReadAllText((Join-Path $PSScriptRoot "deploy/pb2-start-pru.sh"))
            $files = @("pb2_node", "pb2_pru1_ad7606_v4.out", "pb2-start-pru.sh")
            [IO.File]::WriteAllText((Join-Path $localStage $files[2]), $starter.Replace("`r`n", "`n"), [Text.Encoding]::ASCII)
            $sums = foreach ($name in $files) {
                $hash = (Get-FileHash -Algorithm SHA256 (Join-Path $localStage $name)).Hash.ToLowerInvariant()
                "$hash  $name"
            }
            $manifest = Join-Path $localStage "SHA256SUMS"
            [IO.File]::WriteAllText($manifest, (($sums -join "`n") + "`n"), [Text.Encoding]::ASCII)
            $manifestHash = (Get-FileHash -Algorithm SHA256 $manifest).Hash.ToLowerInvariant()
            $ErrorActionPreference = "Continue"
            $remoteStage = & ssh @sshOptions -T $target "mktemp -d /tmp/pb2-prod.XXXXXXXX"
            if ($LASTEXITCODE -ne 0 -or $remoteStage -notmatch '^/tmp/pb2-prod\.[a-zA-Z0-9]{8}$') {
                throw "Cannot create private transfer directory"
            }
            $paths = ($files + "SHA256SUMS") | ForEach-Object { Join-Path $localStage $_ }
            & scp @sshOptions -- @paths "${target}:$remoteStage/"
            if ($LASTEXITCODE -ne 0) { throw "Artifact transfer failed" }
            $apply = "apply '$remoteStage'"
            if ($needsReboot) {
                $oldBoot = & ssh @readSshOptions "cat /proc/sys/kernel/random/boot_id"
                $bootIdPattern = '^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$'
                if ($LASTEXITCODE -ne 0 -or $oldBoot -isnot [string] -or $oldBoot -notmatch $bootIdPattern) {
                    throw "Could not read the current PB2 boot ID"
                }
                $rebootRc = Invoke-Pb2SshInput -Arguments ($sudoSshOptions + "$run reboot-standalone '$oldBoot' '$remoteStage' 2>&1") -InputLine $passwordLine
                if ($rebootRc -notin @(0, 255)) {
                    throw "PB2 refused the maintenance reboot (exit $rebootRc)"
                }
                Write-Host "[pb2] Waiting for PB2 to boot into maintenance..."
                $deadline = [Diagnostics.Stopwatch]::StartNew()
                $newBoot = $null
                do {
                    Start-Sleep -Seconds 2
                    $candidate = & ssh @readSshOptions "cat /proc/sys/kernel/random/boot_id" 2>$null
                    if ($LASTEXITCODE -eq 0 -and $candidate -is [string] -and
                        $candidate -match $bootIdPattern -and $candidate -ne $oldBoot) {
                        $newBoot = $candidate
                        break
                    }
                } while ($deadline.Elapsed.TotalSeconds -lt 120)
                if (-not $newBoot) { throw "PB2 did not return with a new boot ID. Maintenance remains armed." }
                # The upload in /tmp may be gone. Apply the verified copy
                # persisted before the reboot, matched to this task's manifest.
                $apply = "apply-staged '$manifestHash'"
            }
            $rc = Invoke-Pb2SshInput -Arguments ($sudoSshOptions + "$run $apply 2>&1") -InputLine $passwordLine
            if ($VsCodeTask -and $rc -in @(10, 12)) { exit 0 }
            exit $rc
        } finally {
            if ($passwordLine) { [Array]::Clear($passwordLine, 0, $passwordLine.Length) }
            $ErrorActionPreference = "Continue"
            if ($remoteStage -match '^/tmp/pb2-prod\.[a-zA-Z0-9]{8}$') {
                $remoteFiles = "'$remoteStage/pb2_node' '$remoteStage/pb2_pru1_ad7606_v4.out' '$remoteStage/pb2-start-pru.sh' '$remoteStage/SHA256SUMS'"
                & ssh @sshOptions -T $target "if test -d '$remoteStage'; then rm -f $remoteFiles && rmdir '$remoteStage'; fi"
            }
            if ($localStage) {
                foreach ($name in @("pb2_node", "pb2_pru1_ad7606_v4.out", "pb2-start-pru.sh", "SHA256SUMS")) {
                    Remove-Item -LiteralPath (Join-Path $localStage $name) -ErrorAction SilentlyContinue
                }
                Remove-Item -LiteralPath $localStage -ErrorAction SilentlyContinue
            }
            Write-Host "[pb2] Production log: $log"
            Stop-Transcript | Out-Null
        }
    }
    "run" {
        Assert-BoardReachable
        & ssh "$Pb2User@$Pb2Host" "'$RemoteDir/bin/pb2_node' --doctor-info --mock-smoke"
        exit $LASTEXITCODE
    }
    "stop" {
        Assert-BoardReachable
        & ssh "$Pb2User@$Pb2Host" "pkill -TERM -x pb2_node || true"
    }
    "monitor" {
        Assert-BoardReachable
        & ssh "$Pb2User@$Pb2Host" "journalctl -b -n all --follow --no-pager -o short-monotonic"
    }
    "debug" {
        Invoke-WslBash "cmake --preset arm64-debug && cmake --build --preset arm64-debug"
        Assert-BoardReachable
        $bin = Join-Path $pb2RootWin "build\arm64-debug\pb2_node"
        & ssh "$Pb2User@$Pb2Host" "mkdir -p '$RemoteDir/bin'"
        & scp $bin "${Pb2User}@${Pb2Host}:$RemoteDir/bin/pb2_node"
        Write-Host "[pb2] Starting gdbserver on ${Pb2Host}:2345 (attach from WSL2 with gdb-multiarch)..."
        & ssh "$Pb2User@$Pb2Host" "gdbserver :2345 '$RemoteDir/bin/pb2_node' --doctor-info --mock-smoke"
    }
    "pull-logs" {
        Assert-BoardReachable
        $logOut = Join-Path $pb2RootWin "logs"
        New-Item -ItemType Directory -Force $logOut | Out-Null
        $ts = Get-Date -Format "yyyyMMdd-HHmmss"
        $dest = Join-Path $logOut "pb2_journal_$ts.log"
        & ssh "$Pb2User@$Pb2Host" "journalctl -b --no-pager" | Out-File -Encoding utf8 $dest
        Write-Host "[pb2] Saved $dest"
    }
    "build-pru" {
        Assert-BoardReachable
        $pruDir = Join-Path $pb2RootWin "pru"
        & ssh "$Pb2User@$Pb2Host" "mkdir -p '$RemoteDir/pru'"
        & scp -r "$pruDir\*" "${Pb2User}@${Pb2Host}:$RemoteDir/pru/"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & ssh "$Pb2User@$Pb2Host" "cd '$RemoteDir/pru' && make clean all"
        exit $LASTEXITCODE
    }
    "load-pru" {
        Assert-BoardReachable
        $remoteScript = @'
set -e
RP=""
for d in /sys/class/remoteproc/remoteproc*; do
  if [ "$(cat "$d/name" 2>/dev/null)" = "30078000.pru" ]; then
    RP="$d"
    break
  fi
done
[ -n "$RP" ] || { echo "30078000.pru not found"; exit 1; }
echo "Discovered PRU1 at $RP"
sudo cp /home/debian/pb2_locator/pru/build/pb2_pru1_ad7606.out /lib/firmware/pb2_pru1_ad7606.out
STATE="$(cat "$RP/state")"
if [ "$STATE" = "running" ]; then
  echo stop | sudo tee "$RP/state" >/dev/null
fi
echo pb2_pru1_ad7606.out | sudo tee "$RP/firmware" >/dev/null
echo start | sudo tee "$RP/state" >/dev/null
echo "PRU1 state: $(cat "$RP/state") firmware: $(cat "$RP/firmware")"
'@
        $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($remoteScript))
        & ssh -t "$Pb2User@$Pb2Host" "echo '$b64' | base64 -d | bash"
        exit $LASTEXITCODE
    }
    "stop-pru" {
        Assert-BoardReachable
        $remoteScript = @'
set -e
for d in /sys/class/remoteproc/remoteproc*; do
  if [ "$(cat "$d/name" 2>/dev/null)" = "30078000.pru" ]; then
    if [ "$(cat "$d/state")" = "running" ]; then
      echo stop | sudo tee "$d/state" >/dev/null
    fi
    echo "PRU1 state: $(cat "$d/state")"
  fi
done
'@
        $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($remoteScript))
        & ssh -t "$Pb2User@$Pb2Host" "echo '$b64' | base64 -d | bash"
        exit $LASTEXITCODE
    }
    "install-overlay" {
        Assert-BoardReachable
        $ovlSrc = Join-Path $pb2RootWin "overlays\a1\pb2-a1-ad7606-uart2.dtso"
        $pinctrlHdr = Join-Path $pb2RootWin "overlays\a1\k3-pinctrl.h"
        if (-not (Test-Path $ovlSrc)) { throw "Missing A1 overlay source: $ovlSrc" }
        if (-not (Test-Path $pinctrlHdr)) { throw "Missing k3-pinctrl.h: $pinctrlHdr" }
        & scp $ovlSrc $pinctrlHdr "${Pb2User}@${Pb2Host}:/tmp/"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        $remoteOvl = @'
set -e
command -v cpp >/dev/null 2>&1 || { echo "cpp missing on target"; exit 1; }
command -v dtc >/dev/null 2>&1 || { echo "dtc missing on target"; exit 1; }
cpp -nostdinc -I /tmp -undef -x assembler-with-cpp /tmp/pb2-a1-ad7606-uart2.dtso /tmp/pb2-a1-ad7606-uart2.dts.preprocessed
dtc -@ -I dts -O dtb -o /tmp/pb2-a1-ad7606-uart2.dtbo /tmp/pb2-a1-ad7606-uart2.dts.preprocessed
sudo mkdir -p /lib/firmware/overlays
sudo cp /tmp/pb2-a1-ad7606-uart2.dtbo /lib/firmware/overlays/pb2-a1-ad7606-uart2.dtbo
echo "Compiled & staged /lib/firmware/overlays/pb2-a1-ad7606-uart2.dtbo (requires CONFIG_UIO, CONFIG_UIO_PDRV_GENIRQ, uio_pdrv_genirq.of_id=generic-uio)."
'@
        $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($remoteOvl))
        & ssh -t "$Pb2User@$Pb2Host" "echo '$b64' | base64 -d | bash"
        exit $LASTEXITCODE
    }
    { $_ -in @("hil-uart", "hil-adc", "benchmark-adc", "benchmark-storage", "benchmark-transport") } {
        Write-Host "[pb2] Action '$Action' is reserved for Phase 2-5 (gated by plan approval and hardware)." -ForegroundColor Yellow
        exit 0
    }
    "test-virtual-pru" {
        Build-LocalPru
        Push-Location $repoRootWin
        try {
            python -m pytest tests/python/test_pru_ad7606_sim.py -v
            exit $LASTEXITCODE
        } finally {
            Pop-Location
        }
    }
    "test-virtual-record" {
        Build-LocalPru
        Push-Location $repoRootWin
        try {
            python tests/python/capture_pru_preview.py .test-build/pru-record --record
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        } finally {
            Pop-Location
        }
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug --target pb2_node pb2_usb_record_replay && build/host-debug/pb2_usb_record_replay ../.test-build/pru-record 500 && build/host-debug/pb2_usb_record_replay ../.test-build/pru-record 200000"

        # The test entry point is only permitted in this build, never a flash profile.
        $build = Join-Path $repoRootWin ".test-build/pb2-record-emu"
        New-Item -ItemType Directory -Force -Path $build | Out-Null
        $config = Join-Path $build "sdkconfig"
        $defaults = Get-Content -LiteralPath (Join-Path $repoRootWin "sdkconfig.pb2-split.defaults")
        ($defaults + "# CONFIG_APP_KEYPAD_ENABLED is not set") | Set-Content -LiteralPath $config -Encoding ascii
        $previousRecordEmu = $env:GEOLOCATOR_PB2_RECORD_EMU
        try {
            $env:GEOLOCATOR_PB2_RECORD_EMU = "1"
            powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRootWin "tools/run_idf.ps1") `
                -Action build -BuildDir $build -Sdkconfig $config -Jobs 10
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        } finally {
            $env:GEOLOCATOR_PB2_RECORD_EMU = $previousRecordEmu
        }
        Invoke-WslBash "cd .. && python3 tools/run_pb2_record_emu.py"
    }
    "test-virtual-pipeline" {
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug -R 'pb2_phase3_4_tests|pb2_pipeline_tests|pb2_geoseis_v2_tests|pb2_unit_tests|pb2_shared_math_tests'"
    }
    "test-virtual-uart" {
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug -R 'pb2_pty_tests|pb2_protocol_c_tests|pb2_dual_board_e2e_tests'"
    }
    "test-virtual-dual-board" {
        Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug -R 'pb2_dual_board_e2e_tests'"
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        $repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
        Push-Location $repoRoot
        try {
            Test-Pb2SdRestore
            python -m pytest tests/python/test_pru_live_lifecycle.py tests/python/test_virtual_dual_board.py -v
            exit $LASTEXITCODE
        } finally {
            Pop-Location
        }
    }
    "test-all-virtual" {
        $repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
        Push-Location $repoRoot
        try {
            Write-Host "=== 0/7 Pinned Toolchain & Dependency Check ===" -ForegroundColor Cyan
            $clpru = Join-Path $repoRoot ".tools\ti-cgt-pru-2.3.3\ti-cgt-pru_2.3.3\bin\clpru.exe"
            if (-not (Test-Path $clpru)) { throw "Missing TI PRU CGT 2.3.3 at $clpru" }
            $simDir = Join-Path $repoRoot ".tools\pru-simulator"
            if (-not (Test-Path $simDir)) { throw "Missing TI PRU Simulator at $simDir" }
            $simHead = (git -C $simDir rev-parse HEAD).Trim()
            if ($simHead -ne "7e1c2f59b0eec032a9c02c253553a95d1337ab1b") {
                throw "TI PRU Simulator commit mismatch: got $simHead, expected 7e1c2f59b0eec032a9c02c253553a95d1337ab1b"
            }

            Write-Host "=== 1/7 ESP32 Virtual Board Stress ===" -ForegroundColor Cyan
            powershell -NoLogo -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRoot "tools\run_virtual_board_stress.ps1")
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 2/7 PRU1 ELF Build & TI Simulator Tests ===" -ForegroundColor Cyan
            powershell -NoLogo -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -Action test-virtual-pru
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 3/7 PocketBeagle 2 Host CTest (host-debug preset, 8 suites) ===" -ForegroundColor Cyan
            Invoke-WslBash "cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug"
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 4/7 PocketBeagle 2 Sanitizers (ASan+UBSan) ===" -ForegroundColor Cyan
            Invoke-WslBash "cmake -S . -B build/host-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPB2_BUILD_TESTS=ON -DCMAKE_C_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' && cmake --build build/host-asan && ctest --test-dir build/host-asan --output-on-failure"
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 5/7 ARM64 Cross-Build (arm64-release preset) ===" -ForegroundColor Cyan
            Invoke-WslBash "cmake --preset arm64-release && cmake --build --preset arm64-release"
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 6/8 A1 DT Overlay, Live PRU Lifecycle, GEOSEIS1 E2E, Memory Map & Hygiene ===" -ForegroundColor Cyan
            Test-Pb2SdRestore
            python -m pytest tests/python/test_a1_overlay_dt.py tests/python/test_pru_live_lifecycle.py tests/python/test_virtual_dual_board.py tests/python/test_am62x_memory_map.py tests/python/test_repo_hygiene.py -v
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 7/9 KiCad ERC (Zero-Violation Root Hierarchy Gate) ===" -ForegroundColor Cyan
            $kicadCli = "C:\Program Files\KiCad\10.0\bin\kicad-cli.exe"
            if (Test-Path $kicadCli) {
                $ercDir = Join-Path $repoRoot "kicad\esp32_geophone_source_locator"
                $ercTmp = Join-Path $env:TEMP "pb2_erc_virtual.json"
                & $kicadCli sch erc --exit-code-violations --format json -o $ercTmp "$ercDir\esp32_geophone_source_locator.kicad_sch"
                if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            } else {
                Write-Host "KiCad CLI not found at $kicadCli; skipping local ERC check." -ForegroundColor Yellow
            }

            Write-Host "=== 8/9 ESP32-S3 Firmware Builds (BRIDGE=n & BRIDGE=y) ===" -ForegroundColor Cyan
            python tools/run_local_verify.py --scope firmware
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            $bridgeBuildDir = Join-Path $repoRoot ".test-build\esp32-pb2-bridge"
            $bridgeSdkconfig = Join-Path $bridgeBuildDir "sdkconfig"
            New-Item -ItemType Directory -Force $bridgeBuildDir | Out-Null
            $sdkLines = Get-Content (Join-Path $repoRoot "sdkconfig") | Where-Object { $_ -notmatch "CONFIG_PB2_UART_BRIDGE_ENABLE|CONFIG_PB2_ADC_OWNER_BEAGLE|CONFIG_PB2_UART_" }
            $sdkLines += @(
                "CONFIG_PB2_UART_BRIDGE_ENABLE=y"
                "CONFIG_PB2_UART_PROFILE_DEVKITC_V1_1=y"
                "CONFIG_PB2_UART_BAUD_RATE=115200"
                "CONFIG_PB2_UART_PREVIEW_TARGET_HZ=125"
                "CONFIG_PB2_ADC_OWNER_BEAGLE=y"
            )
            $sdkLines | Set-Content -Encoding Ascii $bridgeSdkconfig
            powershell -NoLogo -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRoot "tools\run_idf.ps1") -Action build -ProjectPath $repoRoot -BuildDir ".test-build\esp32-pb2-bridge" -Sdkconfig $bridgeSdkconfig -Jobs 2
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

            Write-Host "=== 9/9 ast-grep Verification ===" -ForegroundColor Cyan
            python tools/run_local_verify.py --scope ast
            exit $LASTEXITCODE
        } finally {
            Pop-Location
        }
    }
}
