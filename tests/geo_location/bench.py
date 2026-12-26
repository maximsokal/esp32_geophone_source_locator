"""Run from repository root on Linux/WSL. Synthetic ADC only, no physical ports."""
import hashlib
import json
import math
import os
import random
import struct
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = ROOT / ".test-build/geo-location"
BUILD = ROOT / os.getenv("PB2_BUILD", "PocketBeagle2/build/host-75")
PODS = [(2299, -729, 310), (5340, 1599, -1078), (3504, 3143, -522), (-64, 3061, -823)]
CENTER = (2.55, 1.60, -1.9)
CASES = {
    "center": {},
    "repeat": {},
    "west": dict(source=(0.8, 2.4, -1.45)),
    "east": dict(source=(4.4, 1.8, -2.1)),
    "south": dict(source=(2.1, 0.2, -1.2)),
    "deep": dict(source=(2.8, 1.1, -6)),
    "outside": dict(source=(7, 2, -2)),
    "flat": dict(flat=True),
    "coarse": dict(rate=500),
    "concrete": dict(speed=4000, model=4000),
    "wrong_speed": dict(model=4000),
    "echo": dict(echo=True),
    "delay": dict(delay=0.001),
    "clipped": dict(amplitude=18),
    "weak": dict(amplitude=0.025, noise=4),
    "noise_only": dict(amplitude=0),
    "silent": dict(amplitude=0, noise=0),
    **{f"noise_{seed}": dict(seed=seed, noise=12) for seed in range(1, 6)},
}


def compile_bench():
    OUT.mkdir(parents=True, exist_ok=True)
    run = subprocess.run
    run(["cmake", "--build", BUILD, "--target", "pb2_usb_record_replay", "pb2_archive_tests",
         "-j", "4"], check=True)
    run(["gcc", "-std=c11", "-O2", "-Itests/host/stubs/geo_calibration", "-Itests/host",
         "-Icomponents/seismic_buffer/tests/stubs", "components/seismic_buffer/seismic_buffer.c",
         "-Icomponents/workflow_service", "-Icomponents/workflow_service/include",
         "-Icomponents/seismic_buffer/include", "components/workflow_service/geo_cal_engine.c",
         "components/workflow_service/geo_cal_service.c", "components/workflow_service/geo_cal_timing.c",
         HERE / "calibration.c",
         "-lm", "-o", OUT / "calibration"], check=True)
    run(["g++", "-std=c++20", "-O2", "-IPocketBeagle2/include", HERE / "solve.cpp",
         BUILD / "libpb2_archive.a", BUILD / "libpb2_shared_math.a", "-lm",
         "-o", OUT / "solve"], check=True)
    cal = subprocess.check_output([OUT / "calibration"])
    (OUT / "calibration.json").write_bytes(cal)
    return json.loads(cal)


def settings(speed):
    preset = speed == 4000
    return dict(material="concrete" if preset else "custom", propagation_speed_mps=speed,
                propagation_speed_uncertainty_mps=speed/8,
                velocity_range=dict(v_min_mps=0.75*speed, v_max_mps=1.2*speed,
                                    vp_vs_min=1.5499999523162842, vp_vs_max=1.7999999523162842,
                                    source="preset" if preset else "user"),
                timing_uncertainty_us=2000, sample_rate_hz=500, noise_window_samples=50,
                sta_window_samples=10, lta_window_samples=100, sta_lta_trigger_ratio=3,
                refine_lookback_samples=10, refine_lookahead_samples=10,
                refine_amplitude_fraction=0.5, snr_signal_window_samples=20, minimum_snr=3,
                semblance_window_half_span_samples=10, s_pick_enabled=False, time_budget_s=60)


def pulse(t):
    return 0.0 if t < 0 else math.sin(2 * math.pi * 80 * t) * math.exp(-t / 0.026)


def generate(folder, cal, *, source=CENTER, speed=235, model=235, rate=200000, seed=42,
             amplitude=0.6, noise=2, flat=False, echo=False, delay=0):
    points = [(x, y, 0 if flat else z) for x, y, z in PODS]
    pods = [dict(computed=True, leveled=True, x_mm=x, y_mm=y, z_mm=z, computed_at_ms=1000)
            for x, y, z in points]
    geom = dict(geometry=dict(geometry_source=0, anchored=True, pods=pods))
    (folder / "geometry.json").write_text(json.dumps(geom))
    (folder / "settings.json").write_text(json.dumps(settings(model)))
    (folder / "correction.txt").write_text(" ".join(str(c[k]) for k in ("scale", "offset") for c in cal))
    buf = bytearray(rate * 8)
    arrivals, clips, errors = [], [], [0., 0.]
    rng = random.Random(seed)
    for ch, c in enumerate(cal):
        distance = math.dist(source, [v / 1000 for v in points[ch]])
        arrival = 0.35 + distance / speed
        arrivals.append(arrival)
        clipped = 0
        for i in range(rate):
            t = i / rate - arrival - (delay if ch == 2 else 0)
            signal = pulse(t)
            if echo:
                signal += 0.8 * pulse(t - 0.007 - ch * 0.001)
            ideal = amplitude * signal / distance * 1000  # mV at nominal gain
            mv = ideal * c["gain"] / 1000 + c["zero_mv"] + rng.gauss(0, noise)
            clipped += abs(mv) > 3400
            raw = round(max(-3400, min(3400, mv)) * 32768 / 5000)
            struct.pack_into("<h", buf, i*8 + 2*ch, raw)
            errors[0] += (raw * 5000 / 32768 - ideal)**2
            errors[1] += ((raw * c["scale"] + c["offset"]) / 1000 - ideal)**2
        clips.append(clipped)
    (folder / f"record-{rate}.adc").write_bytes(buf)
    return dict(rate=rate, source=source if amplitude else None, speed=speed, model=model,
                arrivals=arrivals if amplitude else None, seed=seed, clips=clips, noise_mv=noise,
                amplitude_mv=amplitude, flat=flat, echo=echo, delay=delay,
                rmse_mv=[math.sqrt(x / (4*rate)) for x in errors], sha256=hashlib.sha256(buf).hexdigest())


def record(name, cal):
    folder = OUT / name
    folder.mkdir(exist_ok=True)
    truth = generate(folder, cal, **CASES[name])
    (folder / "truth.json").write_text(json.dumps(truth))
    rate = str(truth["rate"])
    for mode in ("off", "on"):
        with (folder / f"{mode}.log").open("w") as log:
            subprocess.run([BUILD / "pb2_usb_record_replay", folder, rate, mode],
                           check=True, stdout=log, stderr=subprocess.STDOUT)
            result = subprocess.check_output([OUT / "solve", f"{mode}.bin", rate],
                                             cwd=folder, stderr=log)
        parsed = json.loads(result)
        if len(parsed["runs"]) != 13 or parsed["summary"]["methods_skipped_for_time"]:
            raise RuntimeError(f"archive incomplete in {name}/{mode}")
        (folder / f"{mode}.json").write_bytes(result)
        print(name, mode, parsed["summary"]["methods_solved"], flush=True)
    return name


if __name__ == "__main__":
    os.chdir(ROOT)
    coefficients = compile_bench()
    with ThreadPoolExecutor(max_workers=3) as pool:
        completed = list(pool.map(lambda name: record(name, coefficients), CASES))
    (OUT / "cases.json").write_text(json.dumps(completed))
