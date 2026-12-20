"""Capture unmodified PRU1 shared memory and independent signed ADC references."""
from pathlib import Path
import struct
import sys
import test_pru_ad7606_sim as pru


def capture(directory: Path, dual: bool, *, recording_rate: int | None = None) -> None:
    pins = (0, 1, 4, 5) if dual else (0, 1, 2, 3)

    def inputs(i):
        values = [30000 - v for v in range(8)]
        for ch, pin in enumerate(pins):
            values[pin] = (1024, -2048, 4096, -8192)[ch] if i == ch else 0
            if i >= 4:
                values[pin] = (101 + i, -301 - 2*i, 501 + 3*i, -701 - 4*i)[ch]
        return values

    sim = pru._make_sim_with_pru1(pru.PRU_ELF)
    probe = dual and not recording_rate
    adc = pru.Ad7606DeviceModel(sample_generator=inputs, core_clock_hz=200_000_000,
                                expected_sclk_edges=128 if probe else (32 if dual else 64))
    sim.attach_device("pru1", adc)
    pru._wait_for_boot(sim)
    sim.memory.write(pru.SHM_ADDR + pru.OFF_PROFILE, bytes([int(dual)]))
    for offset, value in [(pru.OFF_OWNER, 2), (pru.OFF_RATE, recording_rate or 500), (pru.OFF_SESSION_EPOCH, 42),
                          (pru.OFF_IEP_HZ, 200_000_000), (pru.OFF_PRU_HZ, 200_000_000)]:
        sim.memory.write(pru.SHM_ADDR + offset, struct.pack("<I", value))
    if probe:
        sim.memory.write(pru.SHM_ADDR + pru.OFF_PRU_HZ + 4, struct.pack("<I", 0x41444338))
    for cmd in (1, 2, 3):
        assert pru._send_cmd(sim, cmd, cmd) == cmd
    # For the USB recording test retain a short, non-aligned tail at both rates.
    steps = {500: 840_000, 200_000: 69_000}.get(recording_rate, 7_300_000)
    sim.step("pru1", count=steps)
    assert pru._send_cmd(sim, 4, 4, max_steps=10000) == 5
    assert not adc.faults(), adc.faults()
    memory = pru._mem_read(sim, pru.SHM_ADDR, 9840)
    frames = [frame for _, _, block in pru._read_all_blocks(sim) for frame in block]
    assert len(frames) == len(adc.convst_cycles) and len(frames) > (2 if recording_rate == 500 else 16)
    if recording_rate:
        assert struct.unpack_from("<4Q", memory, pru.OFF_TOTAL_FRAMES) == (len(frames), 0, 0, 0)
        assert struct.unpack_from("<I", memory, pru.OFF_HW_ERR)[0] == 0
        assert memory[48:52] == bytes([1, 2, 5, 6])
    expected = [tuple(inputs(i)[v] for v in pins) for i in range(len(frames))]
    assert frames == expected
    if probe:
        # More than one ring block, including a strong V4 absent from the plots.
        trace = pru._mem_read(sim, pru.SHM_ADDR + 9884, len(frames) * 18)
        for i, row in enumerate(struct.iter_unpack("<8hBB", trace)):
            assert row == (*inputs(i), 1, 0), (i, row)
    name = "dual" if dual else "single"
    if recording_rate:
        name = f"record-{recording_rate}"
    (directory / (name + ".shm")).write_bytes(memory)
    (directory / (name + ".adc")).write_bytes(b"".join(struct.pack("<4h", *f) for f in expected))
    print(name, len(frames), "frames", flush=True)


if __name__ == "__main__":
    output = Path(sys.argv[1])
    output.mkdir(parents=True, exist_ok=True)
    if sys.argv[2:] == ["--record"]:
        for rate in (200_000, 500):
            capture(output, True, recording_rate=rate)
    else:
        for profile in (False, True):
            capture(output, profile)
