"""Run from WSL after building pb2_node and the keypad-free pb2-split test ELF."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import pty
import select
import socket
import subprocess
import tempfile
import time
import tty

from run_emulator_smoke import DEFAULT_EMU, REPO_ROOT, build_merged_image

NODE = REPO_ROOT / "PocketBeagle2/build/host-debug/pb2_node"


def symbols(elf):
    result = {}
    for line in subprocess.check_output(["nm", "-S", elf], text=True).splitlines():
        fields = line.split()
        if len(fields) == 4:
            address, size, _, name = fields
            if name.startswith("s_"):
                result.setdefault(name, []).append((address, int(size, 16)))
    return result


def snapshot(port, addresses):
    """Halt only for read-only GDB memory requests. ESP-EMU resumes on disconnect."""
    with socket.create_connection(("127.0.0.1", port), timeout=2) as sock, sock.makefile("rb") as stream:
        def receive():
            if stream.peek(1)[:1] == b"+":
                stream.read(1)
            if stream.read(1) != b"$":
                raise RuntimeError("Missing GDB reply")
            data = bytearray()
            while (c := stream.read(1)) != b"#":
                if not c:
                    raise RuntimeError("Truncated GDB reply")
                data.extend(c)
            if int(stream.read(2), 16) != sum(data) % 256:
                raise RuntimeError("GDB checksum mismatch")
            sock.sendall(b"+")
            return data

        def read(address, size):
            cmd = f"m{address},{size:x}".encode()
            sock.sendall(b"$" + cmd + b"#%02x" % (sum(cmd) % 256))
            data = bytes.fromhex(receive().decode())
            if len(data) != size:
                raise RuntimeError(f"Short read at {address}")
            return data

        def number(name):
            location, = addresses[name]
            return int.from_bytes(read(*location), "little")

        sock.sendall(b"\x03")
        if not receive().startswith(b"T02"):
            raise RuntimeError("ESP-EMU did not stop for inspection")
        return (
            number("s_remote_storage_running"), number("s_ready_generation"),
            number("s_remote_generation"), number("s_remote_restore_task"),
            number("s_remote_record_mutex"),
            {read(*loc).split(b"\0")[0] for loc in addresses["s_active_object_id"]},
        )


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def run_case(elf, image, addresses, late, out):
    case = "late" if late else "early"
    marker = "OBJ_7319" if late else "OBJ_4182"
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        obj = root / "objects" / marker
        obj.mkdir(parents=True)
        (obj / "object.json").write_text('{"id":"' + marker + '"}')
        (root / "active_object.txt").write_text(marker)
        master, slave = pty.openpty()
        for fd in (master, slave):
            stack.callback(os.close, fd)
        tty.setraw(slave)

        def launch(name, args):
            log = stack.enter_context((out / f"{case}-{name}.log").open("wb"))
            proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            stack.callback(stop, proc)
            return proc

        with socket.socket() as usb, socket.socket() as debug:
            usb.bind(("127.0.0.1", 0))
            debug.bind(("127.0.0.1", 0))
            port, gdb = usb.getsockname()[1], debug.getsockname()[1]
        emu = launch("emu", [DEFAULT_EMU, "--chip", "esp32s3", "--firmware", image, "--elf", elf,
                             "--gdb", str(gdb), "--timeout", "30s", "--net", "user",
                             "--console", "usb-jtag", "--uart-tcp", f"127.0.0.1:{port}", "--log-color", "never"])
        deadline = time.monotonic() + 25
        while True:
            try:
                link = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
                break
            except ConnectionRefusedError:
                if emu.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"{case}: ESP-EMU failed to start, see {out}")
                time.sleep(.05)

        attach = not late
        peer = None
        tx, rx = bytearray(), bytearray()
        next_check = time.monotonic() + 1
        state = None
        restored = None
        while time.monotonic() < deadline:
            if emu.poll() is not None or (peer and peer.poll() is not None):
                raise RuntimeError(f"{case}: process exited early, see {out}")
            if peer is None and attach:
                peer = launch("node", [NODE, "--mode", "service", "--storage-root", root,
                                       "--uart", os.ttyname(slave), "--rate", "500"])
            for fd in select.select([link, master], [], [], .05)[0]:
                if fd == master:
                    data = os.read(master, 65536)
                    rx.extend(data)
                    # Pace emulated EP1 RX. A single large host burst can overrun its FIFO.
                    for i in range(0, len(data), 32):
                        link.sendall(data[i:i + 32])
                        time.sleep(.008)
                else:
                    data = link.recv(65536)
                    if not data:
                        raise RuntimeError(f"{case}: emulator disconnected, see {out}")
                    tx.extend(data)
                    if peer:
                        while data:
                            data = data[os.write(master, data):]

            if time.monotonic() < next_check:
                continue
            next_check = time.monotonic() + 1
            # This flag is set in app_startup_run only AFTER interactive_ready.
            if peer is None:
                state = snapshot(gdb, addresses)
                if state[1] or state[2]:
                    raise AssertionError(f"{case}: storage ready before PB2: {state}")
                if state[0]:
                    print("late: post-UI worker running, no published storage, attaching pb2_node")
                    attach = True
                continue
            if (b"LINK_OPEN" not in rx or b"/geolocator/active_object.txt" not in tx or
                    marker.encode() not in rx or f"/objects/{marker}/object.json".encode() not in tx):
                continue
            state = snapshot(gdb, addresses)
            running, fs, published, owner, recorder, ids = state
            if published and (owner or not recorder or published != fs):
                raise AssertionError(f"{case}: invalid publication: {state}")
            if restored is not None:
                if not running or published != restored or marker.encode() not in ids:
                    raise AssertionError(f"{case}: storage lost after publication: {state}")
                print(f"PASS {case}: {marker} restored, FS generation={fs}, published={published}")
                return
            if running and published and marker.encode() in ids:
                restored = published
        raise AssertionError(f"{case}: SD restore failed: LINK_OPEN={b'LINK_OPEN' in rx}, "
                             f"geolocator path occurrences={tx.count(b'/geolocator')}, "
                             f"marker reads={tx.count(b'active_object.txt')}, state={state}, logs={out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    build = parser.parse_args().build.resolve()
    elf = build / "esp32_geophone_source_locator.elf"
    image = build / "sd-test.flash"
    build_merged_image(build, image)
    locations = symbols(elf)
    for delayed in (False, True):
        run_case(elf, image, locations, delayed, build)
