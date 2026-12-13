"""Isolated Linux half of the Windows VS Code production-task fixture."""
import base64
import gzip
import hashlib
import mmap
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading


FIRMWARE = "pb2_pru1_ad7606_v4.out"
TRANSFER = "/tmp/pb2-prod.fixture1"
SECRET = b"fixture-\xd0\x96\n"
TTY = "/dev/serial/by-id/pb2-fixture-absent"
UNIT = "pb2-storage.service"
INVOCATION = "12345678123456781234567812345678"
LEGACY_BOOT = "11111111-1111-4111-8111-111111111111"
MAINTENANCE_BOOT = "22222222-2222-4222-8222-222222222222"


def windows_mount(path):
    assert re.match(r"^[A-Za-z]:[\\/]", path), path
    return Path("/mnt/" + path[0].lower() + "/" + path[3:].replace("\\", "/"))


def init(root):
    for directory in ("fixture-bin", "storage", "firmware", "bin", "transfer",
                      "sys/class/remoteproc/remoteproc2", "sys/class/uio/uio27/maps/map0"):
        (root / directory).mkdir(parents=True)
    old = root / "bin/pb2_node"
    old.write_text("#!/bin/sh\nexit 0\n")
    old.chmod(0o755)
    (root / "firmware" / FIRMWARE).write_bytes(b"legacy-PRU\n")
    (root / "storage/measurements.txt").write_text("existing measurements\n")
    (root / "config").write_text(f"PB2_RATE=500\nPB2_ESP_TTY={TTY}\n")
    (root / "boot_id").write_text(LEGACY_BOOT + "\n")
    (root / "service-state").write_text("legacy")
    (root / "sys/class/remoteproc/remoteproc2/name").write_text("30078000.pru\n")
    (root / "sys/class/remoteproc/remoteproc2/state").write_text("running\n")
    (root / "sys/class/remoteproc/remoteproc2/firmware").write_text(FIRMWARE + "\n")
    uio = root / "sys/class/uio/uio27"
    (uio / "name").write_text("pb2-pru-shared\n")
    for name, value in (("addr", "0x30050000"), ("size", "0x8000"), ("offset", "0x0")):
        (uio / "maps/map0" / name).write_text(value + "\n")
    (root / "uio").write_bytes(bytes(0x8000))
    (root / "installed-helper").write_text("#!/bin/sh\nexit 0\n")
    (root / "installed-helper").chmod(0o755)
    for command in ("sudo", "bash", "systemctl", "journalctl", "cat", "pgrep"):
        path = root / "fixture-bin" / command
        path.write_text('#!/bin/sh\nexec /usr/bin/python3 "$PB2_FIXTURE_PY" command ' + command + ' "$@"\n')
        path.chmod(0o755)

    # The boot ID, installation paths and board/media identity are represented
    # by the fixture. All Bash transaction functions and the service/PRU checks
    # run from the exact payload sent by the PowerShell task.
    (root / "paths.sh").write_text(r'''
base=$PB2_FIXTURE_ROOT
state_dir=$base/journal
dropin=$base/maintenance.conf
storage=$base/storage
app=$base/bin/pb2_node
elf=$base/firmware/$firmware
helper=$base/installed-helper
config=$base/config
marker=$state_dir/maintenance
boot_file=$base/boot_id
export PB2_FIRMWARE_DIR=$base/firmware
board_check() { :; }
storage_check() { :; }
''')


def systemctl(root, args):
    status = (root / "service-state").read_text()
    if args == ["daemon-reload"]:
        return 0
    if args == ["--no-block", "reboot"]:
        assert (root / "journal/maintenance").read_text().strip() == LEGACY_BOOT
        assert status == "legacy"
        (root / "reboot-polls").write_text("0")
        return 0
    if args == ["start", UNIT]:
        assert not (root / "journal/maintenance").exists()
        assert (root / "journal/phase").read_text().strip() == "verified"
        with (root / "worker.log").open("wb") as logs:
            node = subprocess.Popen(
                [root / "bin/pb2_node", "--mode", "service", "--storage-root",
                 root / "storage", "--uart", TTY, "--rate", "500"],
                stdin=subprocess.DEVNULL, stdout=logs, stderr=logs, start_new_session=True,
            )
        (root / "worker-pid").write_text(str(node.pid))
        (root / "service-state").write_text("candidate")
        return 0
    if args == ["is-active", "--quiet", UNIT]:
        return int(status not in ("legacy", "candidate"))
    if args[:2] == ["--no-pager", "status"]:
        print("fixture service:", status)
        return 0
    if args[:2] == ["show", "-p"] and args[-2:] == ["--value", UNIT]:
        properties = {
            "LoadState": "loaded",
            "ExecStart": f"argv[]={root}/bin/pb2_node --mode service --storage-root {root}/storage --uart $PB2_ESP_TTY",
            "DropInPaths": str(root / "maintenance.conf"),
            "ActiveState": "inactive" if status == "idle" else "active",
            "MainPID": (root / "worker-pid").read_text() if status == "candidate" else "403" if status == "legacy" else "0",
            "InvocationID": INVOCATION,
        }
        print(properties[args[2]])
        return 0
    raise AssertionError(args)


def command(root, name, args):
    if name == "sudo":
        assert args[:7] == ["-S", "-k", "-p", "", "--", "bash", "-c"]
        assert sys.stdin.buffer.readline() == SECRET
        return subprocess.run(["/bin/bash", *args[6:]], stdin=subprocess.DEVNULL).returncode
    if name == "bash":
        assert args[:2] == ["-s", "--"], args
        payload = sys.stdin.buffer.read()
        assert b"apply_update()" in payload and b"finish()" in payload
        path = root / "received.sh"
        path.write_bytes(payload)
        return subprocess.run([
            "/bin/bash", "-c", 'source "$1"; shift; source "$PB2_FIXTURE_ROOT/paths.sh"; main "$@"',
            "fixture", path, *args[2:],
        ]).returncode
    if name == "systemctl":
        return systemctl(root, args)
    if name == "pgrep":
        assert args == ["-x", "pb2_node"]
        return int((root / "service-state").read_text() == "idle")
    if name == "journalctl":
        if (root / "worker.log").exists():
            sys.stdout.write((root / "worker.log").read_text())
        return 0
    if name == "cat":
        if args == ["/sys/class/remoteproc/remoteproc2/state"]:
            state_file = Path(args[0])
            state = state_file.read_text().strip()
            if state in ("start", "stop"):
                with (root / "pru-events").open("a") as events:
                    digest = hashlib.sha256((root / "firmware" / FIRMWARE).read_bytes()).hexdigest()
                    events.write(f"{state} {digest}\n")
                if state == "start":
                    abi = 3 if (root / "bad-abi").exists() else 4
                    with (root / "uio").open("r+b") as shared:
                        shared.write(struct.pack("<IHBB", 0x50425232, abi, 4, 0) + bytes(0x8000 - 8))
                state = {"start": "running", "stop": "offline"}[state]
                state_file.write_text(state + "\n")
            print(state)
            return 0
        return subprocess.run(["/usr/bin/cat", *args]).returncode
    raise AssertionError(name)


def run_privileged(root, shell_command):
    done = threading.Event()

    def acknowledge():
        with (root / "uio").open("r+b") as f, mmap.mmap(f.fileno(), 0) as ring:
            while not done.wait(0.002):
                cmd, seq, prior_ack = struct.unpack_from("<III", ring, 12)
                if cmd == 5 and seq != prior_ack:
                    struct.pack_into("<I", ring, 20, seq)
                    (root / "pru-ack").write_text(str(seq))

    thread = threading.Thread(target=acknowledge)
    thread.start()
    try:
        fake_esp = (
            ["--symlink", "/dev/null", TTY]
            if (root / "scenario").read_text() == "connected" else []
        )
        return subprocess.run([
            "bwrap", "--unshare-net", "--cap-drop", "ALL", "--ro-bind", "/", "/",
            "--bind", root, root, "--dev", "/dev", "--tmpfs", "/sys",
            "--dir", "/sys/bus/usb/devices",
            "--bind", root / "sys/class", "/sys/class", "--bind", root / "uio", "/dev/uio27",
            "--tmpfs", "/tmp", "--bind", root / "transfer", TRANSFER,
            *fake_esp,
            "--setenv", "PB2_FIXTURE_ROOT", str(root), "--setenv", "PB2_FIXTURE_PY", __file__,
            "--setenv", "PATH", f"{root}/fixture-bin:/usr/bin:/bin",
            "--", "/bin/bash", "-c", shell_command,
        ], timeout=40).returncode
    finally:
        done.set()
        thread.join()


def transport(root, program, args):
    if program == "scp":
        assert args[-1] == "fixture@fixture.invalid:" + TRANSFER + "/"
        sources = list(map(windows_mount, args[args.index("--") + 1:-1]))
        assert {p.name for p in sources} == {"pb2_node", FIRMWARE, "pb2-start-pru.sh", "SHA256SUMS"}
        for source in sources:
            shutil.copyfile(source, root / "transfer" / source.name)
        return 0
    assert program == "ssh" and "fixture@fixture.invalid" in args and "-T" in args, args
    ssh_command = args[-1]
    if ssh_command == "true":
        return 0
    if ssh_command == "cat /proc/sys/kernel/random/boot_id":
        pending = root / "reboot-polls"
        if pending.exists():
            count = int(pending.read_text()) + 1
            pending.write_text(str(count))
            if count == 2:
                return 255
            if count == 3:
                boot(root, (root / "scenario").read_text())
        print((root / "boot_id").read_text().strip())
        return 0
    if ssh_command == "mktemp -d /tmp/pb2-prod.XXXXXXXX":
        print(TRANSFER)
        return 0
    if ssh_command.startswith(f"if test -d '{TRANSFER}';") and ssh_command.endswith(f"rmdir '{TRANSFER}'; fi"):
        for file in (root / "transfer").iterdir():
            file.unlink()
        return 0
    assert ssh_command.startswith("sudo -S -k -p '' -- bash -c '") and "-tt" not in args, args[:-1]
    return run_privileged(root, ssh_command)


def boot(root, scenario):
    assert (root / "journal/maintenance").read_text().strip() == LEGACY_BOOT
    assert (root / "service-state").read_text() == "legacy"
    assert not (root / "pru-events").exists()
    (root / "boot_id").write_text(MAINTENANCE_BOOT + "\n")
    (root / "service-state").write_text("idle")
    (root / "sys/class/remoteproc/remoteproc2/state").write_text("offline\n")
    # The kernel's default selection is restored at boot.
    (root / "sys/class/remoteproc/remoteproc2/firmware").write_text("am62x-pru1-fw\n")
    for file in (root / "transfer").iterdir():
        file.unlink()  # /tmp is not a persistence boundary.
    if scenario == "bad-abi":
        (root / "bad-abi").touch()


def inspect(root):
    import json

    names = ("config", "storage/measurements.txt", "journal/phase", "journal/maintenance",
             "pru-events", "pru-ack", "service-state", "worker.log",
             "sys/class/remoteproc/remoteproc2/state", "sys/class/remoteproc/remoteproc2/firmware", "reboot-polls")
    result = {name: (root / name).read_text() if (root / name).exists() else None for name in names}
    result["app_sha"] = hashlib.sha256((root / "bin/pb2_node").read_bytes()).hexdigest()
    result["elf_sha"] = hashlib.sha256((root / "firmware" / FIRMWARE).read_bytes()).hexdigest()
    print(json.dumps(result))


def cleanup(root):
    if (root / "worker-pid").exists():
        pid = int((root / "worker-pid").read_text())
        if Path(f"/proc/{pid}/exe").resolve() == root / "bin/pb2_node":
            os.kill(pid, signal.SIGTERM)
    # This path was produced by mkdtemp and checked again in main.
    shutil.rmtree(root)


def main():
    action, *args = sys.argv[1:]
    if action == "setup":
        assert shutil.which("bwrap")
        root = Path(tempfile.mkdtemp(prefix="pb2-task-fixture-", dir="/var/tmp"))
        init(root)
        (root / "scenario").write_text(args[0])
        if args[0] == "active":
            session = root / "storage/objects/OBJ_0001/sessions/REC_0001"
            session.mkdir(parents=True)
            (root / "storage/.pb2-record.latest").write_text("/geolocator/objects/OBJ_0001/sessions/REC_0001\n")
            (session / ".pb2-record.state").write_bytes(
                struct.pack("<4sIIIIQIQQI", b"PBR1", 1, 500, 1, 5000, 16, 0, 32, 0, 0)
            )
        print(root)
        return 0
    if action == "command":
        return command(Path(os.environ["PB2_FIXTURE_ROOT"]), args[0], args[1:])
    root = Path(args.pop(0)).resolve(strict=True)
    assert re.fullmatch(r"/var/tmp/pb2-task-fixture-[a-zA-Z0-9_-]+", str(root))
    if action == "transport":
        program, encoded = args
        argv = gzip.decompress(base64.b64decode(encoded)).decode().split("\0")
        return transport(root, program, argv)
    if action == "inspect":
        inspect(root)
    elif action == "cleanup":
        cleanup(root)
    else:
        raise AssertionError(action)
    return 0


if __name__ == "__main__":
    sys.exit(main())
