"""Read-only KiCad electrical-board synchronization gate. No placement or routing."""
import argparse
import json
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

from activate_vendor_models import BOARD as CATALOG, spans

ROOT = Path(__file__).resolve().parents[1]
SCHEMATIC = "esp32_geophone_source_locator.kicad_sch"
BOARD = "esp32_geophone_source_locator.kicad_pcb"

def children(text, kind):
    return [text[a:b] for a, b in spans(text)
            if re.match(r'\(' + re.escape(kind) + r'(?:\s|\))', text[a:b])]

QUOTED = r'"(?:\\.|[^"\\])*"'

def board_inventory(text, *, include_footprints=False):
    refs = {}
    for fp in children(text, "footprint"):
        match = re.search(r'\(property "Reference" "([^"]+)"', fp)
        if not match:
            match = re.search(r'\(fp_text reference "?([^"\s)]+)', fp)
        if not match:
            raise ValueError("Footprint has no reference")
        ref = match.group(1)
        if ref in refs:
            raise ValueError("Duplicate board reference: " + ref)
        pads = {}
        for pad in children(fp, "pad"):
            number = re.match(r'\(pad "([^"]*)"', pad)
            if not number or not number.group(1):
                continue
            net = re.search(r'\(net\s+(?:\d+\s+)?(' + QUOTED + r')\)', pad)
            pads.setdefault(number.group(1), set()).add(json.loads(net.group(1)) if net else "")
        if include_footprints:
            identifier = re.match(r'\(footprint\s+(' + QUOTED + r')', fp)
            if not identifier:
                raise ValueError("Missing footprint identifier: " + ref)
            refs[ref] = {"footprint": json.loads(identifier.group(1)), "pads": pads}
        else:
            refs[ref] = pads
    return refs

def netlist_inventory(xml):
    root = ET.fromstring(xml)
    components = {}
    for comp in root.findall("./components/comp"):
        props = {p.get("name") for p in comp.findall("property")}
        if props & {"exclude_from_board", "exclude_from_pcb", "on_board_no"}:
            continue
        ref = comp.get("ref")
        if not ref or ref.startswith("#"):
            continue
        if ref in components:
            raise ValueError("Duplicate netlist reference: " + ref)
        footprint = comp.findtext("footprint", "").strip()
        if not footprint:
            raise ValueError("Missing footprint in exported netlist: " + ref)
        components[ref] = {"footprint": footprint, "nets": {}}
    if not components:
        raise ValueError("No board components in exported netlist")
    for net in root.findall("./nets/net"):
        name = net.get("name", "")
        # KiCad XML prints literal slashes in NC pin names. PCB parity uses
        # escaped pin names, while hierarchical net paths retain their slashes.
        if name.startswith("unconnected-("):
            name = name.replace("/", "{slash}")
        for node in net.findall("node"):
            ref, pin = node.get("ref"), node.get("pin")
            if ref not in components or not pin:
                continue
            pins = components[ref]["nets"]
            if pin in pins and pins[pin] != name:
                raise ValueError("Conflicting netlist pin: " + ref + ":" + pin)
            pins[pin] = name
    return components

def compare(expected, actual):
    missing = sorted(set(expected) - set(actual))
    extra = sorted(set(actual) - set(expected))
    mismatches = []
    footprint_mismatches = []
    for ref in sorted(set(expected) & set(actual)):
        entry = actual[ref]
        if "pads" in entry and isinstance(entry["pads"], dict):
            if entry["footprint"] != expected[ref]["footprint"]:
                footprint_mismatches.append({"ref": ref, "expected": expected[ref]["footprint"],
                                             "actual": entry["footprint"]})
            entry = entry["pads"]
        expected_pins = expected[ref]["nets"]
        for pin in sorted(set(expected_pins) | set(entry)):
            net = expected_pins.get(pin, "")
            found = entry.get(pin)
            if found != {net}:
                mismatches.append({"ref": ref, "pin": pin, "expected": net,
                                   "actual": sorted(found or [])})
    return {"expected_components": len(expected), "board_components": len(actual),
            "missing": missing, "extra": extra, "pin_net_mismatches": mismatches,
            "footprint_mismatches": footprint_mismatches,
            "synchronized": not (missing or extra or mismatches or footprint_mismatches)}

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--board", type=Path, help="Candidate PCB; defaults to project electrical PCB")
    parser.add_argument("--netlist", type=Path, help="Existing KiCad XML export; otherwise run KiCad CLI")
    parser.add_argument("--kicad-cli", default="kicad-cli")
    args = parser.parse_args()
    board = args.board or args.root / BOARD
    catalog = args.root / CATALOG
    actual = board_inventory(board.read_text(encoding="utf-8"), include_footprints=True)
    report = {"board_footprints": len(actual),
              "board_pad_numbers": sum(len(p["pads"]) for p in actual.values()),
              "catalog_copy": board.read_bytes() == catalog.read_bytes()}
    if report["catalog_copy"] or report["board_pad_numbers"] == 0:
        report["synchronized"] = False
        report["reason"] = "Electrical PCB is a catalog copy or has no numbered pads"
        print(json.dumps(report, indent=2))
        return 2
    if not any(net for entry in actual.values() for nets in entry["pads"].values() for net in nets):
        report["synchronized"] = False
        report["reason"] = "Placement seed has no assigned electrical nets"
        print(json.dumps(report, indent=2))
        return 2
    try:
        if args.netlist:
            xml = args.netlist.read_bytes()
        else:
            with tempfile.TemporaryDirectory() as temp:
                output = Path(temp) / "schematic.xml"
                subprocess.run([args.kicad_cli, "sch", "export", "netlist",
                                "--format", "kicadxml", "--output", str(output),
                                str(args.root / SCHEMATIC)], check=True)
                xml = output.read_bytes()
        report.update(compare(netlist_inventory(xml), actual))
    except (OSError, ValueError, ET.ParseError, subprocess.CalledProcessError) as exc:
        report.update(synchronized=False, reason=str(exc))
    print(json.dumps(report, indent=2))
    return 0 if report["synchronized"] else 2

if __name__ == "__main__":
    sys.exit(main())
