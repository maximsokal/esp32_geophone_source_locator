"""Report evidence from the last ESP32 boot in a COM6 capture."""
import argparse
import json
import re
from pathlib import Path
from statistics import median


def report(text):
    seen = set()
    spans, levels = [], []
    previous = None
    stage = 0
    markers = ("Safe shutdown started", "PB2_SHUTDOWN SAFE, Linux acknowledged",
               "Rechecking PB2 SAFE before OFF pulse")
    result = dict(duplicates=0, backward_jumps=0, frames=0, probe_samples=0,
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
            span = vector("span1256", 4)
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
        spans.append(span)
        levels.append([a[i] for i in (0, 1, 4, 5)])
        result["frames"] += frames
        result["probe_samples"] += probes
        result["lane_mismatches"] += a != b[4:] + b[:4]
        result["frst_fault_windows"] += mask != 1 or bad != 0
    result.update(windows=len(seen), channels=["V1", "V2", "V5", "V6"],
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
