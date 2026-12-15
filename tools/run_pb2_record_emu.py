"""WSL only. ESP-EMU USB-JTAG -> PB2 daemon -> simulated PRU ring -> GEOSEIS V2."""
from contextlib import ExitStack
import io
import json
import mmap
import os
from pathlib import Path
import pty
import select
import socket
import struct
import subprocess
import tempfile
import time
import tty

from run_pb2_sd_emu import DEFAULT_EMU, NODE, REPO_ROOT, build_merged_image, stop

BUILD = REPO_ROOT / ".test-build/pb2-record-emu"
CAPTURES = REPO_ROOT / ".test-build/pru-record"
RATES = (500, 200000)


class Ring:
    """Replay actual ELF output with backpressure, without assuming host timing."""
    def __init__(self, memory):
        self.mem = memory
        self.samples = {}
        for rate in RATES:
            capture = (CAPTURES / f"record-{rate}.shm").read_bytes()
            assert struct.unpack_from("<I", capture, 28)[0] == rate
            assert capture[7] == 1 and capture[48:52] == bytes([1, 2, 5, 6])
            blocks = []
            for index in range(struct.unpack_from("<I", capture, 52)[0]):
                offset = 104 + index * 152
                count = struct.unpack_from("<H", capture, offset + 20)[0]
                assert 0 < count <= 16
                blocks.append(capture[offset + 24:offset + 24 + 8 * count])
            source = b"".join(blocks)
            assert source and source == (CAPTURES / f"record-{rate}.adc").read_bytes()
            self.samples[rate] = (source * (rate * 8 // len(source) + 1))[:rate * 8]
        struct.pack_into("<IHBB", memory, 0, 0x50425232, 4, 4, 1)
        self.active = False
        self.starts = 0

    def tick(self):
        mem = self.mem
        cmd, seq, ack = struct.unpack_from("<III", mem, 12)
        if seq != ack:
            if cmd == 1:
                self.rate, self.hz = struct.unpack_from("<II", mem, 28)
                assert mem[7] == 1 and self.hz == 200000000
                assert self.rate == (200000 if self.starts == 3 else 500)
                mem[48:52] = bytes([1, 2, 5, 6])
            elif cmd == 2:
                self.frame = self.write = 0
                mem[52:104] = bytes(52)
            elif cmd == 3:
                self.started = time.monotonic()
                self.starts += 1
                self.active = self.starts in (2, 4)
                print(f"PRU start {self.starts} rate={self.rate} record={self.active}", flush=True)
            elif cmd == 4:
                self.active = False
            else:
                raise AssertionError(cmd)
            struct.pack_into("<I", mem, 8, 5 if cmd == 4 else cmd)
            struct.pack_into("<I", mem, 20, seq)
        # Do not burst an entire second of preview traffic into emulated EP1.
        limit = int((time.monotonic() - self.started) * self.rate) if self.active else 0
        while self.active and self.frame < min(limit, self.rate):
            nxt = (self.write + 1) % 64
            if nxt == struct.unpack_from("<I", mem, 56)[0]:
                break
            n = min(16, self.rate - self.frame)
            offset = 104 + self.write * 152
            struct.pack_into("<QQIHH", mem, offset, self.frame, self.frame * (self.hz // self.rate),
                             1 + self.frame // 16, n, 0)
            mem[offset + 24:offset + 24 + 8*n] = self.samples[self.rate][8*self.frame:8*(self.frame+n)]
            self.frame += n
            self.write = nxt
            struct.pack_into("<Q", mem, 64, self.frame)
            struct.pack_into("<I", mem, 52, self.write)


def verify(session, rate):
    assert (session / "verified.txt").read_text() == f"{rate} {rate}"
    metadata = json.loads((session / "session.json").read_text())
    assert metadata["status"] == "complete" and metadata["samples_written"] == rate
    data = (session / "samples.bin").read_bytes()
    assert struct.unpack_from("<HHI", data, 8) == (2, 4, rate)
    offset, frame = 68, 0
    source = (CAPTURES / f"record-{rate}.adc").read_bytes()
    while offset < len(data):
        index, timestamp, count, flags = struct.unpack_from("<QQHH", data, offset)
        assert index == frame and timestamp == frame * (1000000 // rate)
        assert 0 < count <= 256 and not flags
        offset += 20
        for i in range(count):
            ref = 8 * (frame + i) % len(source)
            assert data[offset:offset+8] == source[ref:ref+8]
            offset += 8
        frame += count
    assert frame == rate and offset == len(data)
    print(f"PASS ESP32-S3 {session.name} {rate} Hz, {frame} frames, {offset} bytes")


def main():
    logs = Path(tempfile.mkdtemp(prefix="record-", dir=BUILD))
    print(f"logs={logs}", flush=True)
    image = BUILD / "record.flash"
    build_merged_image(BUILD, image)
    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        root = tmp / "geolocator"
        sessions = root / "objects/OBJ_0001/sessions"
        for num in (1, 2):
            directory = sessions / f"S{num:06d}"
            directory.mkdir(parents=True)
            (directory / "session.json").write_text('{"status":"recording","samples_written":0}')
        shm = tmp / "ring"
        shm.write_bytes(bytes(32768))
        with shm.open("r+b") as f:
            ring = Ring(stack.enter_context(mmap.mmap(f.fileno(), 0)))
        master, slave = pty.openpty()
        for fd in (master, slave):
            stack.callback(os.close, fd)
            tty.setraw(fd)

        def launch(name, args):
            log = stack.enter_context((logs / (name + ".log")).open("wb"))
            proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            stack.callback(stop, proc)
            return proc

        with socket.socket() as usb:
            usb.bind(("127.0.0.1", 0))
            port = usb.getsockname()[1]
        emu = launch("record-emu", [DEFAULT_EMU, "--chip", "esp32s3", "--firmware", image,
                                   "--elf", BUILD / "esp32_geophone_source_locator.elf", "--timeout", "90s", "--net", "user", "--batch-size", "10000",
                                   "--console", "usb-jtag", "--uart-tcp", f"127.0.0.1:{port}", "--log-color", "never"])
        end = time.monotonic() + 85
        while True:
            try:
                link = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
                break
            except ConnectionRefusedError:
                if emu.poll() is not None or time.monotonic() >= end:
                    raise
                time.sleep(.05)
        link.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        # Copy once into the Linux temporary directory to avoid page faults over DrvFS.
        import shutil
        service = shutil.copy(NODE, tmp / "pb2_node")
        node = launch("record-node", [service, "--mode", "service", "--storage-root", root, "--uart",
                                      os.ttyname(slave), "--rate", "500", "--pru-live-file", shm])
        # DrvFS latency must not stall the emulated serial path or the ADC clock.
        tx, rx = io.BytesIO(), io.BytesIO()
        stack.callback(lambda: (logs / "record-tx.bin").write_bytes(tx.getvalue()))
        stack.callback(lambda: (logs / "record-rx.bin").write_bytes(rx.getvalue()))
        pending = bytearray()
        idle = True
        send_at = 0
        began = time.monotonic()
        while time.monotonic() < end:
            ring.tick()
            if node.poll() is not None or emu.poll() is not None:
                raise RuntimeError("Process exited, inspect record-node.log and record-emu.log")
            for fd in select.select([master, link], [], [], .001)[0]:
                if fd == master:
                    packet = os.read(master, 65536)
                    rx.write(packet)
                    if packet[1:5] == bytes([80, 66, 2, 39]):
                        print(f"t={time.monotonic()-began:.2f} PB2 reply, queued={len(pending)}", flush=True)
                    pending.extend(packet)
                else:
                    data = link.recv(65536)
                    if not data:
                        raise RuntimeError("ESP-EMU disconnected")
                    tx.write(data)
                    if b"/geolocator/" in data:
                        print(f"t={time.monotonic()-began:.2f} ESP request, queued={len(pending)}", flush=True)
                    while data:
                        data = data[os.write(master, data):]
            # Pace EP1 separately from ring servicing.
            if not pending and idle and time.monotonic() >= send_at:
                # Keep the emulated USB endpoint active between frames with empty
                # COBS delimiters. Never insert bytes into an incomplete frame.
                link.sendall(bytes(1))
                send_at = time.monotonic() + .04
            if pending and time.monotonic() >= send_at:
                # End a transfer on a frame boundary if one is present.
                end_frame = pending.find(0, 0, 48)
                count = end_frame + 1 if end_frame >= 0 else 48
                idle = end_frame >= 0
                link.sendall(pending[:count])
                del pending[:count]
                send_at = time.monotonic() + .02
            marker = sessions / "S000002/verified.txt"
            if ring.starts >= 5 and marker.exists() and marker.stat().st_size:
                for i, rate in enumerate(RATES, 1):
                    verify(sessions / f"S{i:06d}", rate)
                node.terminate()
                while node.poll() is None and time.monotonic() < end:
                    ring.tick()
                    time.sleep(.001)
                assert node.poll() == 0
                return
        raise TimeoutError(f"Record test incomplete after {ring.starts} PRU starts")


if __name__ == "__main__":
    main()
