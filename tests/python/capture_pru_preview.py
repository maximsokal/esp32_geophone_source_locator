"""Capture unmodified PRU1 shared memory and independent signed ADC references."""
from pathlib import Path
import struct
import sys
import test_pru_ad7606_sim as pru


def capture(directory: Path, dual: bool) -> None:
    pins = (0, 1, 4, 5) if dual else (0, 1, 2, 3)

    def inputs(i):
        values = [30000 - v for v in range(8)]
        for ch, pin in enumerate(pins):
            values[pin] = (1024, -2048, 4096, -8192)[ch] if i == ch else 0
            if i >= 4:
                values[pin] = (101 + i, -301 - 2*i, 501 + 3*i, -701 - 4*i)[ch]
        return values

    sim = pru._make_sim_with_pru1(pru.PRU_ELF)
    adc = pru.Ad7606DeviceModel(sample_generator=inputs, core_clock_hz=200_000_000,
                                expected_sclk_edges=32 if dual else 64)
    sim.attach_device("pru1", adc)
    pru._wait_for_boot(sim)
    sim.memory.write(pru.SHM_ADDR + pru.OFF_PROFILE, bytes([int(dual)]))
    for offset, value in [(pru.OFF_OWNER, 2), (pru.OFF_RATE, 500), (pru.OFF_SESSION_EPOCH, 42),
                          (pru.OFF_IEP_HZ, 200_000_000), (pru.OFF_PRU_HZ, 200_000_000)]:
        sim.memory.write(pru.SHM_ADDR + offset, struct.pack("<I", value))
    for cmd in (1, 2, 3):
        assert pru._send_cmd(sim, cmd, cmd) == cmd
    sim.step("pru1", count=7_300_000)
    assert pru._send_cmd(sim, 4, 4, max_steps=10000) == 5
    assert not adc.faults(), adc.faults()
    memory = pru._mem_read(sim, pru.SHM_ADDR, 9840)
    frames = [frame for _, _, block in pru._read_all_blocks(sim) for frame in block]
    assert len(frames) == len(adc.convst_cycles) and len(frames) > 16
    expected = [tuple(inputs(i)[v] for v in pins) for i in range(len(frames))]
    assert frames == expected
    name = "dual" if dual else "single"
    (directory / (name + ".shm")).write_bytes(memory)
    (directory / (name + ".adc")).write_bytes(b"".join(struct.pack("<4h", *f) for f in expected))
    print(name, len(frames), "frames", flush=True)


if __name__ == "__main__":
    output = Path(sys.argv[1])
    output.mkdir(parents=True, exist_ok=True)
    for profile in (False, True):
        capture(output, profile)
