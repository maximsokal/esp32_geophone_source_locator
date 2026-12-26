"""Apply native KiCad 10 XML nets to an unrouted PCB seed; never invent nets."""
import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

from activate_vendor_models import spans
from verify_electrical_pcb import BOARD, CATALOG, ROOT, SCHEMATIC, netlist_inventory, board_inventory, compare

QUOTED = r'"(?:\\.|[^"\\])*"'
FORMAT = 20260206

def quote(value):
    if any(ord(c) < 32 for c in value):
        raise ValueError("Unsupported control character in KiCad text")
    return json.dumps(value, ensure_ascii=False)

def nodes(text, kind):
    return [(a, b, text[a:b]) for a, b in spans(text)
            if re.match(r'\(' + re.escape(kind) + r'(?:\s|\))', text[a:b])]

def field(text, pattern):
    matches = re.findall(pattern, text)
    if len(matches) != 1:
        raise ValueError("Expected one field matching " + pattern)
    return json.loads(matches[0])

def footprint_id(fp):
    return field(fp, r'^\(footprint\s+(' + QUOTED + r')')

def reference(fp):
    return field(fp, r'\(property\s+"Reference"\s+(' + QUOTED + r')')

def pad_number(pad):
    return field(pad, r'^\(pad\s+(' + QUOTED + r')')

def digest(data):
    return hashlib.sha256(data).hexdigest()

def apply_nets(board, xml):
    if not re.search(r'\(version\s+' + str(FORMAT) + r'\)', board):
        raise ValueError("Only KiCad 10 board format 20260206 is supported")
    for kind in ("segment", "arc", "via", "zone", "net"):
        if nodes(board, kind):
            raise ValueError("Refusing routed or non-seed board: " + kind)
    expected = netlist_inventory(xml)
    original = board_inventory(board)
    if set(expected) != set(original):
        raise ValueError("Reference mismatch: missing=" + str(sorted(set(expected)-set(original)))
                         + " extra=" + str(sorted(set(original)-set(expected))))
    if not any(comp["nets"] for comp in expected.values()):
        raise ValueError("XML contains no connected board pins")
    edits = []
    assigned = 0
    unassigned = 0
    for a, b, fp in nodes(board, "footprint"):
        ref = reference(fp)
        if footprint_id(fp) != expected[ref]["footprint"]:
            raise ValueError("Footprint mismatch: " + ref)
        if nodes(fp, "zone"):
            raise ValueError("Footprint zone not supported: " + ref)
        target = expected[ref]["nets"]
        missing = set(target) - set(original[ref])
        if missing:
            raise ValueError("Missing pads: " + ref + " " + str(sorted(missing)))
        for x, y, pad in nodes(fp, "pad"):
            pin = pad_number(pad)
            name = target.get(pin, "")
            current = nodes(pad, "net")
            if len(current) > 1:
                raise ValueError("Duplicate net field: " + ref + ":" + pin)
            if current:
                current_name = field(current[0][2], r'^\(net\s+(' + QUOTED + r')\)')
                if current_name != name:
                    raise ValueError("Existing net differs: " + ref + ":" + pin)
            if name:
                if not pin or re.match(r'^\(pad\s+' + QUOTED + r'\s+np_thru_hole\b', pad):
                    raise ValueError("Non-electrical pad has a net: " + ref)
                assigned += 1
                if not current:
                    edits.append((a+x+len(pad)-1, " (net " + quote(name) + ")"))
            else:
                unassigned += 1
    result = board
    for offset, addition in sorted(edits, reverse=True):
        result = result[:offset] + addition + result[offset:]
    actual = board_inventory(result)
    check = compare(expected, actual)
    if not check["synchronized"]:
        raise ValueError("Post-import mismatch: " + str(check))
    for ref, pads in actual.items():
        for pin, names in pads.items():
            if names != {expected[ref]["nets"].get(pin, "")}:
                raise ValueError("Unexpected pad net: " + ref + ":" + pin)
    return result, {"components": len(expected), "assigned_pad_instances": assigned,
                    "unassigned_pad_instances": unassigned,
                    "unique_nets": len({n for c in expected.values() for n in c["nets"].values()}),
                    "netlist_sha256": digest(xml),
                    "source_board_sha256": digest(board.encode("utf-8")),
                    "output_board_sha256": digest(result.encode("utf-8")),
                    "status": "netlist_matched_not_erc_drc_or_hardware_validated"}

def export_xml(root, cli):
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "schematic.xml"
        subprocess.run([cli, "sch", "export", "netlist", "--format", "kicadxml",
                        "--output", str(path), str(root / SCHEMATIC)], check=True)
        return path.read_bytes()

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--kicad-cli", default="kicad-cli")
    parser.add_argument("--netlist", type=Path, help="Offline XML export; freshness is caller responsibility")
    parser.add_argument("--output", type=Path, help="New board file in project directory; default is dry run")
    args = parser.parse_args()
    root = args.root.resolve()
    try:
        src = root / BOARD
        original = src.read_bytes()
        if original == (root / CATALOG).read_bytes():
            raise ValueError("Refusing mechanical catalog copy")
        xml = args.netlist.read_bytes() if args.netlist else export_xml(root, args.kicad_cli)
        result, report = apply_nets(original.decode("utf-8"), xml)
        report["netlist_source"] = "provided_xml_unverified_freshness" if args.netlist else "fresh_kicad_cli_export"
        if args.output:
            output = args.output.resolve()
            if output.parent != root or output.suffix != ".kicad_pcb":
                raise ValueError("Output must be a new .kicad_pcb in the project directory")
            if src.read_bytes() != original:
                raise ValueError("Source board changed during import")
            with output.open("xb") as file:
                file.write(result.encode("utf-8"))
            report["output"] = str(output)
        else:
            report["dry_run"] = True
        print(json.dumps(report, indent=2))
        return 0
    except (OSError, ValueError, ET.ParseError, subprocess.CalledProcessError) as exc:
        print("Import refused: " + str(exc), file=sys.stderr)
        return 2

if __name__ == "__main__":
    sys.exit(main())
