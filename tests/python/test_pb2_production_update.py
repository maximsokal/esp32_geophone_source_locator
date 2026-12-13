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
start_installed_pru() {
    [[ -x $helper && ! -L $helper ]] || return 1
    pru start "$firmware"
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
    assert "the installed software and running service are unchanged" in result.stdout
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
@pytest.mark.parametrize("scenario", [
    "ssh-cold-boot", "ssh-offline", "ssh-auth-denied", "ssh-host-key",
    "sudo-denied", "maintenance", "maintenance-cli", "transfer-error", "apply", "apply-cli",
])
def test_vscode_entrypoint_stops_before_apply(scenario, tmp_path):
    import json

    task = next(t for t in json.loads((ROOT / ".vscode/tasks.json").read_text())["tasks"]
                if t["label"] == "PocketBeagle 2: Flash production")
    args = task["args"]
    assert args[-5:] == ["-Action", "deploy-storage", "-VsCodeTask",
                        "-MaintenanceAction", "standalone-reboot"]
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
            if (scenario.StartsWith("maintenance") || scenario == "ssh-cold-boot") return 10;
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
$script:SshProbeCount = 0
function ssh {
    if ($args -notcontains 'fixture@fixture.invalid') { throw 'Wrong SSH target' }
    $global:LASTEXITCODE = 0
    switch -Wildcard ($args[-1]) {
        'true' {
            $script:SshProbeCount++
            Write-Host "fixture-ssh-probe $script:SshProbeCount"
            if ($Scenario -eq 'ssh-offline' -or ($Scenario -eq 'ssh-cold-boot' -and $script:SshProbeCount -lt 3)) {
                Write-Error 'ssh: connect to host fixture.invalid port 22: Connection timed out'
                $global:LASTEXITCODE = 255
            } elseif ($Scenario -eq 'ssh-auth-denied') {
                Write-Error 'fixture@fixture.invalid: Permission denied (publickey).'
                $global:LASTEXITCODE = 255
            } elseif ($Scenario -eq 'ssh-host-key') {
                Write-Error 'Host key verification failed.'
                $global:LASTEXITCODE = 255
            }
        }
        'mktemp *' { '/tmp/pb2-prod.fixture1' }
        'if test -d *' { }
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
        stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=90
    )
    output = result.stdout + result.stderr
    assert "Production log:" in output
    if scenario in ("ssh-offline", "ssh-auth-denied", "ssh-host-key"):
        assert result.returncode != 0 and "SSH unavailable" in output
        assert "fixture-preflight" not in output and "fixture-build" not in output
        if scenario == "ssh-offline":
            assert "fixture-ssh-probe 2" in output
        else:
            assert output.count("fixture-ssh-probe") == 1
    elif scenario == "ssh-cold-boot":
        assert result.returncode == 0, output
        assert output.count("fixture-ssh-probe") == 3
        assert output.index("fixture-ssh-probe 3") < output.index("fixture-preflight")
        assert "fixture-build" not in output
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
    if not scenario.startswith("ssh-"):
        assert output.count("fixture-ssh-probe") == 1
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

_NATIVE_TASK_TRANSPORT = r'''
using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;
class TaskTransport {
    static string Env(string key) { return Environment.GetEnvironmentVariable(key); }
    public static int Main(string[] args) {
        string program = Path.GetFileNameWithoutExtension(typeof(TaskTransport).Assembly.Location);
        if (program == "wsl" || program == "clpru") {
            string cwd = Directory.GetCurrentDirectory();
            if (cwd != Env("PB2_FIXTURE_WORKSPACE")) return 97;
            string name = string.Join(" ", args);
            if (program == "wsl" && (!name.Contains("-DPB2_STATIC_NODE=ON") || !name.Contains("--target pb2_node")))
                return 96;
            string source = Env(program == "wsl" ? "PB2_FIXTURE_NODE" : "PB2_FIXTURE_ELF");
            string output = program == "wsl" ? "PocketBeagle2/build/arm64-storage/pb2_node" :
                                               "PocketBeagle2/pru/build/pb2_pru1_ad7606.out";
            Directory.CreateDirectory(Path.GetDirectoryName(output));
            File.Copy(source, output, true);
            Console.WriteLine("fixture-build " + program);
            return 0;
        }
        if (program != "ssh" && program != "scp") return 95;
        string encoded;
        using (var payload = new MemoryStream()) {
            // The task already sends the script as base64. Compress the fixture
            // envelope before encoding it again for the Windows process argv.
            using (var packed = new GZipStream(payload, CompressionMode.Compress, true)) {
                byte[] argv = Encoding.UTF8.GetBytes(string.Join("\0", args));
                packed.Write(argv, 0, argv.Length);
            }
            encoded = Convert.ToBase64String(payload.ToArray());
        }
        var launch = new ProcessStartInfo {
            FileName = Env("PB2_FIXTURE_WSL"),
            // Path comes from the checked-out test fixture. The complete native
            // SSH/SCP argv is transported without a shell or further quoting.
            Arguments = "-d Ubuntu --exec /usr/bin/python3 \"" + Env("PB2_FIXTURE_BOARD") +
                        "\" transport " + Env("PB2_FIXTURE_ROOT") + " " + program + " " +
                        encoded,
            UseShellExecute = false,
            RedirectStandardInput = program == "ssh" && args.Contains("-n"),
        };
        using (var child = Process.Start(launch)) {
            if (launch.RedirectStandardInput) child.StandardInput.Close();
            child.WaitForExit();
            return child.ExitCode;
        }
    }
}
'''


@pytest.fixture(scope="module")
def native_task_tools(tmp_path_factory):
    if os.name != "nt":
        pytest.skip("VS Code task uses Windows PowerShell")
    build = tmp_path_factory.mktemp("pb2 fixture tools")
    source = build / "shim.cs"
    source.write_text(_NATIVE_TASK_TRANSPORT)
    binary = build / "ssh.exe"
    compiled = subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command",
         "Add-Type -OutputAssembly $env:PB2_FIXTURE_EXE -OutputType ConsoleApplication -Path $env:PB2_FIXTURE_CS"],
        env={**os.environ, "PB2_FIXTURE_EXE": str(binary), "PB2_FIXTURE_CS": str(source)},
        capture_output=True, text=True, timeout=30,
    )
    assert compiled.returncode == 0 and binary.exists(), compiled.stdout + compiled.stderr
    for name in ("scp", "wsl", "clpru"):
        shutil.copyfile(binary, build / (name + ".exe"))
    return build


@pytest.mark.parametrize("scenario", ["standalone", "declined", "connected", "active", "bad-abi"])
def test_vscode_production_task_end_to_end(native_task_tools, tmp_path, scenario):
    import hashlib
    import json

    wsl = shutil.which("wsl.exe")
    if not wsl:
        pytest.skip("requires WSL Ubuntu")
    app = ROOT / "PocketBeagle2/build/host-debug/pb2_node"
    pru = ROOT / "PocketBeagle2/pru/build/pb2_pru1_ad7606.out"
    if not app.is_file() or not pru.is_file():
        pytest.skip("requires build-host and the compiled PRU ELF from test-virtual-pru")
    has_bwrap = subprocess.run([wsl, "-d", "Ubuntu", "--exec", "/usr/bin/test", "-x", "/usr/bin/bwrap"],
                               capture_output=True)
    if has_bwrap.returncode != 0:
        pytest.skip("requires bubblewrap in Ubuntu WSL to isolate the simulated board")
    board_script = ROOT / "tests/python/fixtures/pb2_task_board.py"
    guest_script = "/mnt/" + str(board_script)[0].lower() + board_script.as_posix()[2:]
    base = [wsl, "-d", "Ubuntu", "--exec", "/usr/bin/python3", guest_script]

    def board(*args):
        result = subprocess.run(base + list(args), capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stdout + result.stderr
        return result.stdout.strip()

    workspace = tmp_path / "sandbox workspace"
    for relative in (
        "PocketBeagle2/scripts/pb2.ps1",
        "PocketBeagle2/scripts/deploy/pb2-deploy-storage.sh",
        "PocketBeagle2/scripts/deploy/pb2-ssh-input.ps1",
        "PocketBeagle2/scripts/deploy/pb2-start-pru.sh",
    ):
        output = workspace / relative
        output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / relative, output)
    cgt = workspace / ".tools/ti-cgt-pru-2.3.3/ti-cgt-pru_2.3.3/bin"
    cgt.mkdir(parents=True)
    shutil.copyfile(native_task_tools / "clpru.exe", cgt / "clpru.exe")
    (workspace / "tools").mkdir()
    (workspace / "tools/pb2_windows_credential.ps1").write_text(r'''
function Get-Pb2PasswordLine {
    param([string]$User)
    if ($User -ne "fixture") { throw "Wrong fixture user" }
    return ,([Text.Encoding]::UTF8.GetBytes("fixture-" + [char]0x416 + [char]13))
}
''')
    tasks = json.loads((ROOT / ".vscode/tasks.json").read_text())
    task = next(t for t in tasks["tasks"] if t["label"] == "PocketBeagle 2: Flash production")
    assert task["args"][-2:] == ["-MaintenanceAction", "standalone-reboot"]
    def resolve(arg):
        return arg.replace("${workspaceFolder}", str(workspace))

    argv = [task["command"], *map(resolve, task["args"])]
    if scenario == "declined":
        argv.remove("-VsCodeTask")
        argv[-1] = "wait-for-shutdown"
    cwd = resolve(task["options"]["cwd"])
    root = board("setup", scenario)
    try:
        env = {
            **os.environ, "PATH": str(native_task_tools) + os.pathsep + os.environ["PATH"],
            "PB2_HOST": "fixture.invalid", "PB2_USER": "fixture", "PB2_WSL_DISTRO": "Ubuntu",
            "PB2_FIXTURE_WORKSPACE": str(workspace), "PB2_FIXTURE_NODE": str(app),
            "PB2_FIXTURE_ELF": str(pru), "PB2_FIXTURE_WSL": wsl, "PB2_FIXTURE_BOARD": guest_script,
            "PB2_FIXTURE_ROOT": root,
        }

        def run_task():
            result = subprocess.run(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                    capture_output=True, text=True, timeout=90)
            output = result.stdout + result.stderr
            assert "fixture-\u0416" not in output
            return result.returncode, output

        before = json.loads(board("inspect", root))
        rc, output = run_task()
        after = json.loads(board("inspect", root))
        assert "MAINTENANCE_PENDING" in output, output
        boot_id = "11111111-1111-4111-8111-111111111111\n"
        if scenario in ("declined", "connected", "active"):
            if scenario == "declined":
                assert rc == 10 and "No reboot requested" in output and "fixture-build" not in output, output
            elif scenario == "connected":
                assert rc != 0 and "ESP32 data link is present" in output, output
            else:
                assert rc != 0 and "Persistent recording state is active" in output, output
            assert "MAINTENANCE_REBOOT" not in output and after["reboot-polls"] is None
            assert after["app_sha"] == before["app_sha"] and after["elf_sha"] == before["elf_sha"]
            assert after["service-state"] == "legacy" and after["journal/maintenance"] == boot_id
            assert after["pru-events"] is None
            return
        assert "MAINTENANCE_REBOOT" in output and "fixture-build" in output, output
        assert output.index("MAINTENANCE_PENDING") < output.index("fixture-build") < output.index("MAINTENANCE_REBOOT")
        assert int(after["reboot-polls"]) == 3
        assert "fixture-build wsl" in output and "fixture-build clpru" in output, output
        assert after["config"] == before["config"]
        assert after["storage/measurements.txt"] == before["storage/measurements.txt"]
        if scenario == "standalone":
            assert rc == 0 and "UPDATED_ESP32_UNAVAILABLE: PB2 update verified." in output, output
            assert "PRU UIO PBR2 ABI=4 ACK=ok" in output and "MainPID=" in output
            assert output.index("PRU1 state=offline") < output.index("PRU1 state=running")
            assert after["journal/phase"] == "complete\n" and after["journal/maintenance"] is None
            assert after["service-state"] == "candidate" and "PB2 storage worker ready" in after["worker.log"]
            assert after["pru-ack"]
            assert after["app_sha"] == hashlib.sha256(app.read_bytes()).hexdigest()
            assert after["elf_sha"] == hashlib.sha256(pru.read_bytes()).hexdigest()
            assert after["pru-events"] == f"start {after['elf_sha']}\n"
        else:
            assert rc != 0 and "PB2 update verified" not in output, output
            assert after["journal/maintenance"] == boot_id and after["service-state"] == "idle"
            assert after["app_sha"] == before["app_sha"] and after["elf_sha"] == before["elf_sha"]
            assert after["sys/class/remoteproc/remoteproc2/state"] == "offline\n"
            assert after["sys/class/remoteproc/remoteproc2/firmware"] == "am62x-pru1-fw\n"
            assert "PRU ABI 4, idle state or command ACK verification failed" in output
            assert "ROLLBACK_OK" in output and after["journal/phase"] == "restored\n"
    finally:
        board("cleanup", root)


@pytest.mark.skipif(os.name != "posix", reason="shell test requires Linux")
def test_missing_pru_boot_returns_to_optional_execstartpre(tmp_path):
    helper = tmp_path / "pb2-start-pru"
    shutil.copyfile(DEPLOY.with_name("pb2-start-pru.sh"), helper)
    helper.chmod(0o755)
    env = {**os.environ, "PB2_REMOTEPROC_SYSFS": str(tmp_path), "PB2_FIRMWARE_DIR": str(tmp_path)}
    assert subprocess.run([helper, "inspect"], env=env, timeout=2).returncode == 1
    assert subprocess.run([helper], env=env, timeout=8).returncode == 124
    unit = (ROOT / "PocketBeagle2/config/pb2-storage.service").read_text()
    assert "ExecStartPre=-/usr/local/libexec/pb2-start-pru" in unit


@pytest.mark.parametrize("late_pru", [False, True])
def test_repeated_update_preserves_original_and_installs_helper(board, tmp_path, late_pru):
    run, old, elf, incoming, _ = board
    original = old.read_bytes()
    admit(run, tmp_path)
    first = run("apply")
    assert first.returncode == 0, first.stdout + first.stderr

    assert run("preflight").returncode == 10
    (tmp_path / "boot_id").write_text("boot-three\n")
    second = run("apply")
    assert second.returncode == 0, second.stdout + second.stderr
    installed = tmp_path / "helper"
    defects = []
    if installed.is_symlink() or installed.read_bytes() != (incoming / "pb2-start-pru.sh").read_bytes():
        defects.append("stale installed PRU helper")
    if (tmp_path / "journal/backup/pb2_node").read_bytes() != original:
        defects.append("overwritten original backup")
    assert defects == []
    assert installed.stat().st_mode & 0o777 == 0o755

    # Simulate an independent ordinary boot with no original staging and an
    # offline remoteproc. Invoke the same installed helper used by ExecStartPre.
    (tmp_path / "journal/incoming").rename(tmp_path / "unavailable-staging")
    # Publish PRU1 after the first sysfs glob has already captured PRU0.
    pru0 = tmp_path / "remoteproc1"
    pru0.mkdir()
    (pru0 / "name").write_text("30074000.pru\n")
    remoteproc = tmp_path / ("pending" if late_pru else "remoteproc2")
    remoteproc.mkdir()
    (remoteproc / "name").write_text("30078000.pru\n")
    (remoteproc / "firmware").write_text("am62x-pru1-fw\n")
    (remoteproc / "state").write_text("offline\n")
    fake_bin = tmp_path / "guest-bin"
    fake_bin.mkdir()
    cat = fake_bin / "cat"
    cat.write_text("""#!/bin/sh
case "$1" in
    */remoteproc1/name)
        if [ -d "$PB2_REMOTEPROC_SYSFS/pending" ]; then
            mv "$PB2_REMOTEPROC_SYSFS/pending" "$PB2_REMOTEPROC_SYSFS/remoteproc2" || exit 1
        fi ;;
    */state)
        case "$(/bin/cat "$1")" in
            start) printf 'running\\n'; exit 0 ;;
            stop) printf 'offline\\n'; exit 0 ;;
        esac ;;
esac
exec /bin/cat "$@"
""")
    cat.chmod(0o755)
    cold = subprocess.run(
        [str(installed)],
        env={**os.environ, "PB2_REMOTEPROC_SYSFS": str(tmp_path),
             "PB2_FIRMWARE_DIR": str(elf.parent),
             "PATH": f"{fake_bin}:{os.environ['PATH']}"},
        capture_output=True, text=True, timeout=10,
    )
    remoteproc = tmp_path / "remoteproc2"
    assert remoteproc.is_dir()
    assert cold.returncode == 0, cold.stdout + cold.stderr
    assert (remoteproc / "firmware").read_text().strip() == elf.name
    assert (remoteproc / "state").read_text().strip() == "start"


@pytest.mark.parametrize("usb_state", ["enumerated", "enumerated-during-sync", "unknown", "absent"])
def test_standalone_reboot_requires_usb_absence(tmp_path, usb_state):
    if os.name != "posix":
        pytest.skip("shell test requires Linux")
    script = r"""
source "$1"
state_dir=$2
marker=$state_dir/maintenance
boot_file=$state_dir/boot
dropin=$state_dir/dropin
staged=$state_dir/payload
esp_tty=$state_dir/missing-tty
esp_usb_devices=$state_dir/usb-devices
usb_state=$3
printf 'test-boot\n' > "$boot_file"
cp "$boot_file" "$marker"
dropin_contents > "$dropin"
mkdir "$staged"
touch "$staged/SHA256SUMS"
if [[ $usb_state != unknown ]]; then mkdir "$esp_usb_devices"; fi
enumerate_esp() {
    mkdir "$esp_usb_devices/1-1"
    printf '303a\n' > "$esp_usb_devices/1-1/idVendor"
    printf '1001\n' > "$esp_usb_devices/1-1/idProduct"
}
if [[ $usb_state = enumerated ]]; then enumerate_esp; fi
board_check() { :; }
read_config() { :; }
storage_check() { :; }
stage_transfer() { :; }
sha256sum() { :; }
check_recordings() { :; }
sync() { if [[ $usb_state = enumerated-during-sync ]]; then enumerate_esp; fi; }
systemctl() {
    case "$1" in
        show) echo "$dropin" ;;
        --no-block) [[ $2 = reboot ]]; touch "$state_dir/reboot-called" ;;
    esac
}
reboot_standalone test-boot "$staged"
"""
    run = subprocess.run(["bash", "-ec", script, "fixture", str(DEPLOY), str(tmp_path), usb_state],
                         capture_output=True, text=True)
    reboot = usb_state == "absent"
    assert (tmp_path / "reboot-called").exists() == reboot, run.stdout + run.stderr
    assert (run.returncode == 0) == reboot, run.stdout + run.stderr


@pytest.mark.parametrize("proof,expected", [
    ("absent", 12), ("enumerated-no-tty", 13), ("no-sysfs", 13), ("historical", 13),
    ("wrong-nonce", 13), ("changed-tty", 13), ("fresh", 0),
])
def test_local_install_does_not_accept_historical_hello(tmp_path, proof, expected):
    if os.name != "posix":
        pytest.skip("shell test requires Linux")
    script = r"""
source "$1"
state_dir=$2
marker=$state_dir/maintenance
runtime_dir=$state_dir
esp_usb_devices=$state_dir/usb-devices
app=$2/pb2_node
esp_tty=/dev/serial/by-id/pb2-test
unit=pb2-storage.service
export TEST_PROOF=$3
if [[ $TEST_PROOF != no-sysfs ]]; then mkdir "$esp_usb_devices"; fi
if [[ $TEST_PROOF = enumerated-no-tty ]]; then
    mkdir "$esp_usb_devices/1-1"
    printf '%s\n' 303a > "$esp_usb_devices/1-1/idVendor"
    printf '%s\n' 1001 > "$esp_usb_devices/1-1/idProduct"
fi
touch "$app" "$marker"
sha256sum "$app" > "$state_dir/installed.sha256"
systemctl() {
    case "$*" in
        *MainPID*) echo 1234 ;;
        *InvocationID*) echo 11111111111111111111111111111111 ;;
    esac
}
readlink() { echo "$app"; }
sha256sum() {
    if [[ $1 = /proc/1234/exe ]]; then
        command sha256sum "$app"
    else
        command sha256sum "$@"
    fi
}
journalctl() { printf '%s\n' 'PB2 storage worker ready' 'ESP32 USB peer connected'; }
grep() { if [[ $* = *'/proc/1234/cmdline'* ]]; then return 0; fi; command grep "$@"; }
esp_present() {
    case "$TEST_PROOF" in
        absent|enumerated-no-tty|no-sysfs) return 1 ;;
    esac
}
esp_tty_identity() {
    if [[ $TEST_PROOF = changed-tty && -f $runtime_dir/storage-verify.reply ]]; then
        echo 2:3:4
    else
        echo 1:2:3
    fi
}
stat() { echo 1:2:3; }
assert_dispatched() {
    local nonce pid
    read -r nonce pid < "$runtime_dir/storage-verify.request"
    if [[ $TEST_PROOF = wrong-nonce ]]; then nonce=obsolete; fi
    printf '%s %s 5 1:2:3\n' "$nonce" "$pid" > "$runtime_dir/storage-verify.reply"
}
sleep() {
    if [[ $TEST_PROOF = fresh || $TEST_PROOF = wrong-nonce || $TEST_PROOF = changed-tty ]]; then
        assert_dispatched
    fi
}
finish
"""
    run = subprocess.run(["bash", "-ec", script, "fixture", str(DEPLOY), str(tmp_path), proof],
                         capture_output=True, text=True)
    output = run.stdout + run.stderr
    assert run.returncode == expected, output
    assert (tmp_path / "phase").read_text().strip() == "complete"
    assert not (tmp_path / "maintenance").exists()
    assert ("PASS:" in output) == (proof == "fresh")
    if proof == "absent":
        assert "UPDATED_ESP32_UNAVAILABLE" in output
    elif proof != "fresh":
        assert "UPDATED_ESP32_STORAGE_UNVERIFIED" in output
