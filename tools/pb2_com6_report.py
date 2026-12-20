"""Report evidence from the last ESP32 boot in a COM6 capture."""
import argparse
import json
import re
from pathlib import Path
from statistics import median

# span key of the PB2 summary -> its four channels and their places in A12345678.
# span1256 is the KiCad layout. Keep alternate captures identifiable.
LAYOUTS = {
    "span2165": (["V2", "V1", "V6", "V5"], (1, 0, 5, 4)),
    "span1256": (["V1", "V2", "V5", "V6"], (0, 1, 4, 5)),
}


def report(text):
    seen = set()
    spans, levels = [], []
    previous = None
    last_adc = None
    adc = dict(frames=0, windows=0, invalid=0, discontinuities=0, fault_windows=0,
               span_max=[], lost=0, rx_lost=0)
    layout = "span1256"
    stage = 0
    markers = ("Safe shutdown started", "PB2_SHUTDOWN SAFE, Linux acknowledged",
               "Rechecking PB2 SAFE before OFF pulse")
    result = dict(adc8=adc, cable_events=[], web_windows=0, duplicates=0, backward_jumps=0, frames=0, probe_samples=0,
                  incomplete_probes=0, lane_mismatches=0, frst_fault_windows=0,
                  last_line_incomplete=bool(text) and not text.endswith("\n"))
    for line in text.rsplit("ESP-ROM:", 1)[-1].splitlines(keepends=True):
        match = re.search(r"\b[IWE] \((\d+)\)", line)
        if not match:
            continue
        tick = int(match[1])
        if previous is not None and tick + 100 < previous:
            result["backward_jumps"] += 1
            stage = 0
        previous = tick
        if line.endswith("\n"):
            if markers[0] in line:
                stage = 1
            elif stage in (1, 2) and markers[stage] in line:
                stage += 1
            elif markers[2] in line:
                stage = 0
        if "PB2_STATUS ADC8 " in line:
            fields = dict(re.findall(r"(\w+)=(\S+)", line))
            try:
                first, last, n, gen, lost, rx_lost = (int(fields[k]) for k in
                    ("first", "last", "n", "gen", "lost", "rx_lost"))
                values = [int(x) for x in fields["span"].split(",")]
                faults = [int(fields[k]) for k in ("gaps", "frst_bad", "ab_bad", "map_bad")]
                if (fields["v"] != "1" or not line.endswith("\n") or len(values) != 8 or
                        min(first, gen, lost, rx_lost, *values, *faults) < 0 or max(values) > 65535 or
                        not 0 < n <= last - first + 1 or (not faults[0] and last - first + 1 != n)):
                    raise ValueError("invalid ADC window")
            except (KeyError, ValueError):
                adc["invalid"] += 1
                continue
            if last_adc and last_adc[0] == gen:
                if first != last_adc[1] + 1:
                    adc["discontinuities"] += 1
                if first <= last_adc[1]:  # do not double-count a replayed window
                    continue
            last_adc = (gen, last)
            adc["windows"] += 1
            adc["frames"] += n
            adc["fault_windows"] += any(faults)
            adc["lost"] = max(adc["lost"], lost)
            adc["rx_lost"] = max(adc["rx_lost"], rx_lost)
            adc["span_max"] = [max(x, y) for x, y in zip(adc["span_max"] or values, values)]
            continue
        if line.endswith("\n") and ("APP: CABLE " in line or "APP: CABLE_RESULT " in line):
            fields = dict(re.findall(r"(\w+)=(\S+)", line))
            result["cable_events"].append({"tick_ms": tick, **fields})
        if line.endswith("\n") and "ADC_WEB: gen=" in line:
            result["web_windows"] += 1
        if "PB2_STATUS SUMMARY" not in line or "probe128=" not in line:
            continue
        fields = dict(re.findall(r"(\w+)=(\S+)", line))
        try:
            def vector(name, length):
                values = list(map(int, fields[name].split(",")))
                if len(values) != length:
                    raise ValueError(name)
                return values

            key = (tick, int(fields["probe128"]))
            a, b = vector("A12345678", 8), vector("B56781234", 8)
            name = "span2165" if "span2165" in fields else "span1256"
            span = vector(name, 4)
            vector("Bspan12", 2)
            frames, probes = int(fields["adc_n"]), int(fields["probe_n"])
            mask, bad = int(fields["frst_mask"]), int(fields["frst_bad"])
            if not line.endswith("\n") or min(frames, probes) <= 0:
                raise ValueError("partial or empty sample")
        except (KeyError, ValueError):
            result["incomplete_probes"] += 1
            continue
        if key in seen:
            result["duplicates"] += 1
            continue
        seen.add(key)
        if name != layout:  # another PocketBeagle build: keep only its channels
            spans.clear()
            levels.clear()
            layout = name
        spans.append(span)
        levels.append([a[i] for i in LAYOUTS[layout][1]])
        result["frames"] += frames
        result["probe_samples"] += probes
        result["lane_mismatches"] += a != b[4:] + b[:4]
        result["frst_fault_windows"] += mask != 1 or bad != 0
    result.update(windows=len(seen), channels=LAYOUTS[layout][0],
                  shutdown="safe_recheck_seen" if stage == 3 else "unconfirmed",
                  level_median=list(map(median, zip(*levels))),
                  span_median=list(map(median, zip(*spans))),
                  span_max=list(map(max, zip(*spans))))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    print(json.dumps(report(parser.parse_args().capture.read_text(
        encoding="utf-8", errors="replace")), indent=2))
