"""Check a KiCad 10 STEP export at --user-origin 50x50mm against the REMOTE layout."""
from itertools import combinations
from pathlib import Path
import re
import sys

import cadquery as cq

ROOT = Path(__file__).resolve().parents[1]


def bounds(s):
    b = s.BoundingBox()
    return b.xmin, b.ymin, b.zmin, b.xmax, b.ymax, b.zmax


def check(condition, message):
    if not condition:
        raise ValueError(message)


def clear(a, b, label):
    # Broad phase before testing the actual solids. Surface contact is allowed.
    p, q = bounds(a), bounds(b)
    if all(min(p[i+3], q[i+3]) - max(p[i], q[i]) > 1e-5 for i in range(3)):
        volume = a.intersect(b).Volume()
        check(abs(volume) < 1e-5, f"{label} interference {volume:.6g} mm^3")


def verify(file):
    text = file.read_text(encoding="ascii")
    refs = re.findall(r"NEXT_ASSEMBLY_USAGE_OCCURRENCE\('\d+','([^']+)','',#5,", text)
    assembly = list(cq.importers.importStep(str(file)).val())
    expected = {"J6", "R13", "R15", "TRAY", "AE1", "GEO1", "R14", "U301", "U18", "U120", "RETAINER",
                "INDICATOR", "D2", "D3", "D4", "D5", "R9", "R10", "R11", "R12", "PCB"}
    check(len(refs) == len(assembly) == len(expected) and refs[-1].startswith("=>"), "Unexpected STEP tree")
    refs[-1] = "PCB"
    parts = dict(zip(refs, assembly, strict=True))
    check(set(parts) == expected, f"Unexpected REMOTE inventory: {set(parts) ^ expected}")
    top = bounds(parts["J6"])[2]
    hood = cq.importers.importStep(str(ROOT / "3dmodels/geolocator_remote/Hood.step")).val()
    parts["HOOD"] = hood.translate((0, 0, top))
    jack = bounds(parts["J6"])
    can = bounds(parts["GEO1"])
    check(abs(jack[0]+jack[3]) < 1e-5 and abs(jack[4]-38) < 1e-5, "RJ45 off axis")
    check(max(abs(can[i] + can[i+3]) for i in (0, 1)) < 1e-5, "Can off centre")
    check(abs(parts["PCB"].distance(parts["GEO1"]) - .3) < .001, "Check bore")
    check(abs(parts["U301"].BoundingBox().ymin + 40) < .001, "USB not flush")
    check(parts["U301"].BoundingBox().xlen < 5, "XIAO not upright")
    check(parts["U18"].BoundingBox().xlen < 3, "IMU not upright")
    imu = bounds(parts["U18"])
    check(bounds(parts["U120"])[3] < imu[0] < imu[3] < bounds(parts["U301"])[0], "IMU order")
    check(imu[4] < -13 and abs(parts["TRAY"].BoundingBox().xlen-44) < .001, "Enclosure fit")
    retainer = parts["RETAINER"]
    check(abs(retainer.distance(parts["GEO1"])-.1) < .001, "Crimp stop gap")
    check(parts["GEO1"].translate((0,0,.4)).intersect(retainer).Volume() > 10, "Can escapes")
    check(parts["AE1"].BoundingBox().zmax > 80, "Whip missing")
    check(len(parts["J6"].Solids()) >= 10, "RJ45 is an envelope")
    for i in range(4):
        led, r = parts[f"D{i+2}"], parts[f"R{i+9}"]
        check(bounds(r)[2] - jack[5] > .49, "Insufficient resistor lead clearance")
        check(bounds(led)[2] > jack[5], "LED intersects jack")
        check(abs(led.Center().x - r.Center().x) < .01, "Indicator columns")
    checked = 0
    for a, b in combinations(parts, 2):
        if {a, b} == {"GEO1", "R14"}:  # intended solder joint
            continue
        clear(parts[a], parts[b], f"{a}/{b}")
        checked += 1
    # External envelopes only, excluding the part inserted into each receptacle.
    for name, w, h, x, y, z in (("USB", 7, 13, 11, -50, 10.939),
                               ("RJ45", 16, 13, 0, 48, 6.55)):
        plug = cq.Workplane().box(w, 20, h).translate((x, y, top+z)).val()
        for ref, solid in parts.items():
            clear(plug, solid, f"{name} access/{ref}")
    print(f"PASS: native assembly, centred bore, {checked} pairs including hood, two plug corridors")


if __name__ == "__main__":
    verify(Path(sys.argv[1]))
