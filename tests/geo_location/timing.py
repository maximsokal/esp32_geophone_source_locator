"""Sensitivity only. Replay the same sealed recordings with different timing assumptions."""
import json
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor

from bench import OUT


def replay(pair):
    name, us = pair
    original = OUT / name
    target = OUT / f"{name}_{us}us"
    target.mkdir(exist_ok=True)
    for filename in ["truth.json", "geometry.json"]:
        shutil.copyfile(original / filename, target / filename)
    config = json.loads((original / "settings.json").read_text())
    config["timing_uncertainty_us"] = us
    (target / "settings.json").write_text(json.dumps(config))
    for mode in ("off", "on"):
        with (target / f"{mode}.log").open("w") as log:
            result = subprocess.check_output([OUT / "solve", original / f"{mode}.bin", "200000"],
                                             cwd=target, stderr=log)
        parsed = json.loads(result)
        if len(parsed["runs"]) != 13 or parsed["summary"]["methods_skipped_for_time"]:
            raise RuntimeError(f"archive incomplete in {name}/{mode}")
        (target / f"{mode}.json").write_bytes(result)
        print(name, us, mode, parsed["summary"]["successful"], flush=True)
    return target.name


if __name__ == "__main__":
    pairs = [(name, us) for name in ("center", "west", "east", "south", "delay", "noise_1")
             for us in (500, 100)]
    with ThreadPoolExecutor(max_workers=3) as pool:
        names = list(pool.map(replay, pairs))
    (OUT / "timing.json").write_text(json.dumps(names))
