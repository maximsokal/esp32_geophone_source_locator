import os
from pathlib import Path
import shutil
import struct
import subprocess

import pytest


ROOT = Path(__file__).resolve().parents[2]
DEPLOY = ROOT / "PocketBeagle2/scripts/deploy/pb2-deploy-storage.sh"


@pytest.fixture
def node():
    path = Path(os.environ.get("PB2_TEST_NODE", ROOT / "PocketBeagle2/build/host-debug/pb2_node"))
    if os.name != "posix" or not path.is_file():
        pytest.skip("run in Linux with the PB2 host-debug build (PB2_TEST_NODE)")
    return path.resolve()


def recording(root, state, metadata, *, damaged=False):
    session = root / "objects/OBJ_0001/sessions/REC_0001"
    session.mkdir(parents=True)
    (root / ".pb2-record.latest").write_text("/geolocator/objects/OBJ_0001/sessions/REC_0001\n")
    (session / ".pb2-record.state").write_bytes(
        struct.pack("<4sIIIIQIQQI", b"PBR1", state, 500, 1, 5000, 16, 0, 32, 0, 0)
        if not damaged else b"PBR1"
    )
    (session / "session.json").write_text(metadata)
    return session


@pytest.mark.parametrize("state,metadata,damaged,allows", [
    (1, '{"status":"recording"}', False, False),
    (2, '{"status":"complete","stop_stage":"complete","samples_written":16}', False, True),
    (2, '{"status":"complete","stop_stage":"complete","samples_written":16}', True, False),
    (3, '{"status":"error","stop_stage":"error","samples_written":16}', False, True),
    (3, '{"status":"recording","stop_stage":"none","samples_written":16}', False, False),
])
def test_recording_admission(node, tmp_path, state, metadata, damaged, allows):
    session = recording(tmp_path, state, metadata, damaged=damaged)
    before = {p.name: p.read_bytes() for p in session.iterdir()}
    result = subprocess.run([node, "--mode", "maintenance-check", "--storage-root", str(tmp_path)])
    assert (result.returncode == 0) == allows
    assert {p.name: p.read_bytes() for p in session.iterdir()} == before


# The real transaction and filesystem run in a temporary tree. Replace only
# the board-facing systemd, PRU, and final hardware probes.
HARNESS = r'''
source "$1"
shift
base=$1
shift
state_dir=$base/journal
dropin=$base/systemd/condition.conf
storage=$base/storage
app=$base/bin/pb2_node
elf=$base/firmware/$firmware
helper=$base/helper
config=$base/config
marker=$state_dir/maintenance
boot_file=$base/boot_id
board_check() { :; }
storage_check() { :; }
esp_present() { return 1; }
idle_worker() { [[ ! -e $base/running ]]; }
diagnostics() { echo fixture-diagnostics; }
systemctl() {
    case "$*" in
        'show -p LoadState '*) echo loaded ;;
        'show -p ExecStart '*) echo "argv[]=$app --mode service --storage-root $storage --uart \$PB2_ESP_TTY" ;;
        'show -p DropInPaths '*) echo "$dropin" ;;
        daemon-reload) : ;;
        *) return 1 ;;
    esac
}
pru() {
    local state name
    read -r state name < "$base/pru"
    case "$1" in
        inspect)
            [[ $name = "$firmware" ]] || return 1
            echo "$state $name" ;;
        stop)
            [[ $name = "$firmware" ]] || return 1
            echo "offline $name" > "$base/pru"
            echo stop >> "$base/transitions" ;;
        start)
            [[ $state = offline ]] || return 1
            if [[ -e $base/kill ]]; then kill -KILL "$$"; fi
            if [[ -e $base/start-fails && $(cat "$elf") = new ]]; then return 1; fi
            echo "running $2" > "$base/pru"
            echo start >> "$base/transitions" ;;
        select) echo "offline $2" > "$base/pru" ;;
        *) return 1 ;;
    esac
}
check_pair() {
    [[ ! -e $base/abi-fails && $(cat "$base/pru") = "running $firmware" ]]
    sha256sum -c "$1"
}
finish() {
    sha256sum -c "$state_dir/installed.sha256"
    [[ -f $marker && $(cat "$state_dir/phase") = verified ]]
    rm "$marker"
    save phase complete
}
main "$@"
'''


@pytest.fixture
def board(tmp_path, node):
    for name in ("bin", "firmware", "storage", "incoming"):
        (tmp_path / name).mkdir()
    old = tmp_path / "bin/pb2_node"
    old.write_text("#!/bin/sh\nexit 0\n")
    old.chmod(0o755)
    elf = tmp_path / "firmware/pb2_pru1_ad7606_v4.out"
    elf.write_text("old")
    (tmp_path / "boot_id").write_text("boot-one\n")
    (tmp_path / "pru").write_text("running pb2_pru1_ad7606_v4.out\n")
    (tmp_path / "helper").symlink_to(old)
    config = 'PB2_RATE=500\nPB2_ESP_TTY="/dev/serial/by-id/esp32"\n'
    (tmp_path / "config").write_text(config)
    incoming = tmp_path / "incoming"
    shutil.copy2(node, incoming / "pb2_node")
    (incoming / elf.name).write_text("new")
    shutil.copy2(DEPLOY.with_name("pb2-start-pru.sh"), incoming)
    with (incoming / "SHA256SUMS").open("wb") as sums:
        subprocess.run(["sha256sum", "pb2_node", elf.name, "pb2-start-pru.sh"], cwd=incoming,
                       stdout=sums, check=True)

    def run(action):
        return subprocess.run(["bash", "-c", HARNESS, "fixture", str(DEPLOY),
                               str(tmp_path), action, str(incoming)], capture_output=True, text=True)

    return run, old, elf, incoming, config


def admit(run, root):
    result = run("preflight")
    assert result.returncode == 10, result.stdout + result.stderr
    assert "sudo systemctl reboot" in result.stdout
    assert "Keep the ESP32 disconnected" in result.stdout
    assert "fixture-diagnostics" not in result.stdout
    (root / "boot_id").write_text("boot-two\n")


def test_legacy_admission_and_success(board, tmp_path):
    run, old, elf, _, config = board
    (tmp_path / "running").touch()
    assert run("preflight").returncode == 10
    assert run("apply").returncode == 10
    assert (tmp_path / "running").exists() and elf.read_text() == "old"
    (tmp_path / "boot_id").write_text("boot-two\n")
    assert run("apply").returncode != 0
    (tmp_path / "running").unlink()
    result = run("apply")
    assert result.returncode == 0, result.stdout + result.stderr
    assert "Optional ESP32 link unavailable" in result.stdout
    assert old.read_bytes().startswith(b"\x7fELF")
    assert elf.read_text() == "new"
    assert (tmp_path / "transitions").read_text() == "stop\nstart\n"
    assert (tmp_path / "config").read_text() == config


@pytest.mark.parametrize("failure", ["active", "sha", "unknown", "abi-fails", "start-fails", "kill"])
def test_failed_install_and_recovery(board, tmp_path, failure):
    run, old, elf, incoming, _ = board
    original = old.read_bytes()
    admit(run, tmp_path)
    if failure == "active":
        recording(tmp_path / "storage", 1, '{"status":"recording"}')
    elif failure == "sha":
        (incoming / elf.name).write_text("corruption")
    elif failure == "unknown":
        (tmp_path / "pru").write_text("running foreign.out\n")
    else:
        (tmp_path / failure).touch()
    result = run("apply")
    assert result.returncode != 0, result.stdout + result.stderr
    assert (tmp_path / "journal/maintenance").is_file()
    if failure == "kill":
        assert elf.read_text() == "new" and old.read_bytes() == original
        assert (tmp_path / "journal/phase").read_text().strip() == "installing"
        (tmp_path / "kill").unlink()
        result = run("apply")
        assert result.returncode == 0, result.stdout + result.stderr
        assert "ROLLBACK_OK" in result.stdout and elf.read_text() == "new"
    else:
        assert old.read_bytes() == original and elf.read_text() == "old"
        if failure in ("abi-fails", "start-fails"):
            assert "ROLLBACK_OK" in result.stdout
            assert (tmp_path / "pru").read_text() == "running pb2_pru1_ad7606_v4.out\n"
        else:
            assert not (tmp_path / "transitions").exists()

@pytest.mark.parametrize("firmware,allows", [
    ("pb2_pru1_ad7606_v4.out", True),
    ("foreign.out", False),
])
def test_remoteproc_helper_same_name(tmp_path, firmware, allows):
    if os.name != "posix":
        pytest.skip("shell test requires Linux")
    sysfs = tmp_path / "remoteproc2"
    sysfs.mkdir()
    (sysfs / "name").write_text("30078000.pru\n")
    (sysfs / "firmware").write_text(firmware + "\n")
    (sysfs / "state").write_text("running\n")
    (tmp_path / "pb2_pru1_ad7606_v4.out").touch()
    helper = DEPLOY.with_name("pb2-start-pru.sh")
    result = subprocess.run(
        ["bash", "-ec", r'''
cat() {
    case "$1" in
        */state)
            case "$(command cat "$1")" in
                stop) echo offline ;;
                start) echo running ;;
                *) command cat "$1" ;;
            esac ;;
        *) command cat "$@" ;;
    esac
}
export -f cat
export PB2_REMOTEPROC_SYSFS="$1" PB2_FIRMWARE_DIR="$1"
bash "$2" stop
bash "$2" start
''', "fixture", str(tmp_path), str(helper)], capture_output=True, text=True
    )
    assert (result.returncode == 0) == allows, result.stdout + result.stderr
    if allows:
        assert "state=offline" in result.stdout and "state=running" in result.stdout
        assert (sysfs / "state").read_text() == "start\n"
    else:
        assert "Refusing PRU1 firmware foreign.out" in result.stderr
        assert (sysfs / "state").read_text() == "running\n"

@pytest.mark.skipif(os.name != "nt", reason="Windows PowerShell task entry point")
@pytest.mark.parametrize("scenario", ["ssh-offline", "sudo-denied", "maintenance", "maintenance-cli",
                                      "transfer-error", "apply", "apply-cli"])
def test_vscode_entrypoint_stops_before_apply(scenario, tmp_path):
    import json

    task = next(t for t in json.loads((ROOT / ".vscode/tasks.json").read_text())["tasks"]
                if t["label"] == "PocketBeagle 2: Flash production")
    args = task["args"]
    assert args[-3:] == ["-Action", "deploy-storage", "-VsCodeTask"]
    script = tmp_path / "run.ps1"
    script.write_text(r'''
param($Scenario, $Entry)
$env:PB2_HOST = 'fixture.invalid'
$env:PB2_USER = 'fixture'
$env:PB2_TEST_SCENARIO = $Scenario
$env:Path = "$PSScriptRoot;$env:Path"
Add-Type -TypeDefinition @'
public static class Pb2MonitorCredential {
    public static byte[] Read(string user) {
        if (user != "fixture") throw new System.Exception("Wrong credential user");
        return System.Text.Encoding.UTF8.GetBytes("fixture-" + (char)0x416 + "\r");
    }
}
'@
Add-Type -OutputAssembly (Join-Path $PSScriptRoot 'ssh.exe') -OutputType ConsoleApplication -TypeDefinition @'
using System;
using System.Linq;
using System.Text;
class FixtureSsh {
    public static int Main(string[] args) {
        string command = args.Last();
        if (!args.Contains("-T") || args.Contains("-tt") || !args.Contains("fixture@fixture.invalid") ||
            !command.StartsWith("sudo -S -k -p '' -- bash -c '") ||
            !command.Contains("bash -s -- \"${@:2}\"") || command.Contains("fixture-" + (char)0x416)) return 90;
        using (var bytes = new System.IO.MemoryStream()) {
            Console.OpenStandardInput().CopyTo(bytes);
            if (Encoding.UTF8.GetString(bytes.ToArray()) != "fixture-" + (char)0x416 + "\n") return 91;
        }
        string scenario = Environment.GetEnvironmentVariable("PB2_TEST_SCENARIO");
        if (command.EndsWith(" preflight 2>&1")) {
            Console.WriteLine("fixture-preflight");
            if (scenario.StartsWith("maintenance")) return 10;
            if (scenario == "sudo-denied") return 1;
            return 0;
        }
        if (scenario.StartsWith("apply") && command.EndsWith(" apply '/tmp/pb2-prod.fixture1' 2>&1")) {
            Console.WriteLine("fixture-apply");
            return 12;
        }
        return 92;
    }
}
'@
function ssh {
    if ($args -notcontains 'fixture@fixture.invalid') { throw 'Wrong SSH target' }
    $global:LASTEXITCODE = 0
    switch -Wildcard ($args[-1]) {
        'true' {
            if ($Scenario -eq 'ssh-offline') { $global:LASTEXITCODE = 255 }
        }
        'mktemp *' { '/tmp/pb2-prod.fixture1' }
        'rm -f *' { }
        default { throw "Unexpected SSH command: $($args[-1])" }
    }
}
function wsl {
    Write-Host 'fixture-build'
    $global:LASTEXITCODE = 0
}
function scp {
    Write-Host 'fixture-transfer'
    if ($args[-1] -ne 'fixture@fixture.invalid:/tmp/pb2-prod.fixture1/') { throw 'Wrong SCP destination' }
    if ($Scenario -eq 'transfer-error') { $global:LASTEXITCODE = 1 }
    else { $global:LASTEXITCODE = 0 }
}
if ($Scenario.EndsWith('-cli')) { & $Entry -Action deploy-storage }
else { & $Entry -Action deploy-storage -VsCodeTask }
exit $LASTEXITCODE
''')
    if scenario.startswith("apply") or scenario == "transfer-error":
        prereqs = [
            ROOT / "PocketBeagle2/build/arm64-storage/pb2_node",
            ROOT / ".tools/ti-cgt-pru-2.3.3/ti-cgt-pru_2.3.3/bin/clpru.exe",
        ]
        if not all(p.is_file() for p in prereqs):
            pytest.skip("requires the ARM64 build and pinned TI PRU CGT")
    result = subprocess.run(
        ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script),
         scenario, args[args.index("-File") + 1].replace("${workspaceFolder}", str(ROOT))],
        capture_output=True, text=True, timeout=90
    )
    output = result.stdout + result.stderr
    assert "Production log:" in output
    if scenario == "ssh-offline":
        assert result.returncode != 0 and "SSH unavailable" in output
        assert "fixture-preflight" not in output and "fixture-build" not in output
    elif scenario.startswith("maintenance"):
        assert result.returncode == (10 if scenario.endswith("-cli") else 0)
        assert "fixture-preflight" in output
        assert "fixture-build" not in output
    elif scenario == "sudo-denied":
        assert result.returncode != 0 and "Board preflight failed" in output
        assert "fixture-preflight" in output and "fixture-build" not in output
    elif scenario == "transfer-error":
        assert result.returncode != 0 and "Artifact transfer failed" in output
        assert "fixture-build" in output and "fixture-transfer" in output
    else:
        assert result.returncode == (12 if scenario.endswith("-cli") else 0)
        assert "fixture-apply" in output
    assert "Unexpected SSH command" not in output
    assert "fixture-\u0416" not in output

@pytest.mark.parametrize("abi,ack,allows", [(4, True, True), (3, True, False), (4, False, False)])
def test_ack_only_probe(node, tmp_path, abi, ack, allows):
    import mmap
    import time

    file = tmp_path / "shared.bin"
    file.write_bytes(struct.pack("<IHBB", 0x50425232, abi, 4, 0) + bytes(0x8000 - 8))
    with file.open("r+b") as f, mmap.mmap(f.fileno(), 0) as shared:
        probe = subprocess.Popen(
            [node, "--mode", "pru-diag", "--ack-only", "--pru-live-file", file],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        try:
            deadline = time.monotonic() + 2
            while probe.poll() is None and time.monotonic() < deadline:
                command, sequence = struct.unpack_from("<II", shared, 12)
                if sequence:
                    assert command == 5  # RESET_FAULT, no acquisition command.
                    if ack:
                        struct.pack_into("<I", shared, 20, sequence)
                    break
                time.sleep(0.002)
            output, error = probe.communicate(timeout=3)
            assert (probe.returncode == 0) == allows, output + error
            if allows:
                assert "PBR2 ABI=4 ACK=ok" in output
            elif abi == 3:
                assert struct.unpack_from("<I", shared, 16)[0] == 0
        finally:
            if probe.poll() is None:
                probe.kill()
                probe.wait()
