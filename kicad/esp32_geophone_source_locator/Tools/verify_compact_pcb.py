"""Compare the mounted compact subsets and wire termination order to KiCad XML."""
from collections import defaultdict
from pathlib import Path
import json
import math
import re
import sys
import xml.etree.ElementTree as ET

from verify_electrical_pcb import board_inventory, children, netlist_inventory

ROOT = Path(__file__).resolve().parents[1]


def check(condition, detail):
    if not condition:
        raise ValueError(detail)


def grouping(pads):
    groups = defaultdict(set)
    for ref, pins in pads.items():
        for pin, name in pins.items():
            if name and not name.startswith('unconnected-'):
                groups[name].add((ref, pin))
    return {frozenset(items) for items in groups.values()}


def holes(text):
    found = []
    for fp in children(text, "footprint"):
        x, y = map(float, children(fp,"at")[0][3:-1].split())
        for pad in children(fp, "pad"):
            dx, dy = map(float, children(pad,"at")[0][3:-1].split())
            drill = float(children(pad,"drill")[0][6:-1])
            found.append((round(x+dx,5), round(y+dy,5), drill))
    return sorted(found)


def post_clearance(text, mounts):
    # Independent distance to each copper segment, including the off-grid ends.
    text = " ".join(text.split())
    lines = re.findall(r'\(segment \(start (\S+) (\S+)\) \(end (\S+) (\S+)\) \(width ([.\d]+)\)', text)
    check(len(lines) == len(children(text,"segment")) > 0, "Partial segment inventory")
    smallest = math.inf
    for line in lines:
        x,y,u,v,w = map(float,line)
        dx,dy = u-x,v-y
        for cx,cy in mounts:
            t = min(1,max(0,((cx-x)*dx+(cy-y)*dy)/(dx*dx+dy*dy)))
            smallest = min(smallest, math.hypot(x+t*dx-cx,y+t*dy-cy)-w/2)
    check(smallest > 2.125, f"Track beneath post at radius {smallest}")
    print(len(lines),"segments, nearest track edge to screw centre",round(smallest,4),"mm")


def verify(xml):
    data = xml.read_bytes()
    source = netlist_inventory(data)
    # Check module boundaries by sheet, so MAIN may reuse retired references.
    sheets = defaultdict(dict)
    for part in ET.fromstring(data).findall("./components/comp"):
        sheet = part.find("sheetpath").get("names").rstrip("/").split("/")[-1]
        sheets[sheet][part.get("ref")] = part.findtext("footprint", "")
    for index, offset in enumerate((0, 2000, 3000, 4000), 1):
        parts = sheets[f"REMOTE_{index}"]
        resistors = {ref for ref in parts if re.fullmatch(r"R\d+", ref)}
        check(resistors == {f"R{offset+n}" for n in range(9, 16)},
              f"REMOTE_{index} resistor population: {sorted(resistors)}")
        for ref, footprint in parts.items():
            check(not re.fullmatch(r"C\d+", ref) and "0805" not in footprint,
                  f"Unexpected REMOTE part {ref}: {footprint}")
        for ref in resistors:
            check("DIN0207" in parts[ref], f"{ref} must be axial")
        for number, pin in ((18, "SAO"), (120, "CSB"), (120, "SDO")):
            ref = f"U{offset+number}"
            check(source[ref]["nets"][pin].startswith("unconnected-"), f"{ref}.{pin} must be NC")
    contract = json.loads((ROOT/"Tools/compact_wiring.json").read_text(encoding="utf-8"))
    mounted = {"main": ["J6","R13","R15"],
               "indicator": ["D2","D3","D4","D5","R9","R10","R11","R12"]}
    mapped = {}
    for name, refs in mounted.items():
        expected = {ref: source[ref]["nets"] for ref in refs}
        for harness in contract["connectors"]:
            if harness["board"] == name:
                expected[harness["ref"]] = {
                    str(i): source[p["ref"]]["nets"][p["pin"]]
                    for i,p in enumerate(harness["pins"],1)}
        text = (ROOT/f"PCB_REMOTE/remote_compact_{name}.kicad_pcb").read_text(encoding="utf-8")
        inv = board_inventory(text)
        count = 4 if name == "indicator" else 10
        check(set(inv) == set(expected) | {f"H{i+1}" for i in range(count)},name+" inventory")
        actual = {}
        for ref in expected:
            actual[ref] = {}
            for pin, nets in inv[ref].items():
                check(len(nets)==1,ref+" inconsistent pad")
                actual[ref][pin] = next(iter(nets))
            check(set(actual[ref]) == set(expected[ref]),ref+" pin set")
        check(grouping(actual)==grouping(expected),name+" native net mismatch")
        check(children(text,"segment") and all("0805" not in fp.split('"')[1] and
              not re.search(r'\(pad\s+"[^"]*"\s+smd\b|\(model\s+"[^"]*0805', fp)
              for fp in children(text,"footprint")),name+" routing/population")
        mapped[name] = actual
        drills = holes(text)
        mounting = {(x,y) for x,y,d in drills if d==2.3}
        expected_posts = {(x,y) for x in (37.1,62.9) for y in (16.5,29.5)}
        if name=="main":
            expected_posts.update({(x,y) for x in (33.1,66.9) for y in (15.1,84.9)})
            expected_posts.update({(33.9,50),(66.1,50)})
            check(drills==holes((ROOT/"3D_Assembly/geolocator_remote.kicad_pcb").read_text()),"Assembly drill mismatch")
            check('(gr_circle (center 50 50) (end 63 50)' in text,"Bore")
            check(not actual["J6"]["2"] and not actual["J6"]["SH"],"NC pins")
        check(mounting==expected_posts,name+" fasteners")
        post_clearance(text,mounting)
        print(name, len(drills), "drills,",len(grouping(actual)), "net groups including singletons")
    check(mapped["main"]["JL1"]==mapped["indicator"]["JL2"], "Link polarity")
    print("PASS: retained source endpoints, harness projection, mounting and carrier drill pattern")


if __name__ == "__main__":
    verify(Path(sys.argv[1]))
