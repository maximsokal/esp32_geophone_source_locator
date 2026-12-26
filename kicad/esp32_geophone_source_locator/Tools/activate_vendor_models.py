"""Activate local manufacturer STEP models; retain committed fallback geometry."""
import argparse
import json
import math
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = "Tools/validation/mechanical_catalog.kicad_pcb.in"
REGISTRY = "Tools/vendor_cad_sources.json"
MODEL_RE = re.compile(r'\(model\s+"\$\{KIPRJMOD\}/([^"]+)"')

def spans(text):
    depth = 0
    start = None
    quoted = escaped = False
    for index, char in enumerate(text):
        if quoted:
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                quoted = False
            continue
        if char == '"':
            quoted = True
        elif char == "(":
            if depth == 1:
                start = index
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 1 and start is not None:
                yield start, index + 1
            if depth < 0:
                raise ValueError("Unbalanced KiCad file")
    if depth or quoted:
        raise ValueError("Unbalanced KiCad file")

def local_model_paths(footprint):
    return [m.group(1) for s, e in spans(footprint)
            if (m := MODEL_RE.match(footprint[s:e]))]

def validate_step(path):
    data = path.read_bytes()
    if not data.lstrip().startswith(b"ISO-10303-21;") or not data.rstrip().endswith(b"END-ISO-10303-21;"):
        raise ValueError(f"Not a complete STEP file: {path}")
    if not any(k in data for k in (b"MANIFOLD_SOLID_BREP", b"BREP_WITH_VOIDS", b"SHELL_BASED_SURFACE_MODEL", b"FACETED_BREP")):
        raise ValueError(f"No supported STEP shape found: {path}")

def xyz(values):
    if not isinstance(values, list) or len(values) != 3 or any(
        isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) for v in values
    ):
        raise ValueError("Transform must contain three finite numbers")
    return " ".join(format(v, ".9g") for v in values)

def model(path, offset=None, rotate=None):
    return ('(model "$' + '{KIPRJMOD}/' + path + '" '
            + '(offset (xyz ' + xyz([0,0,0] if offset is None else offset) + ')) '
            + '(scale (xyz 1 1 1)) '
            + '(rotate (xyz ' + xyz([0,0,0] if rotate is None else rotate) + ')))')

def expected_paths(item, active):
    if not active:
        return [item["fallback"]]
    return ([item["base"]] if "base" in item else []) + [item["file"]]

def rewrite_footprint(text, item, active, alignment=None):
    managed = set(expected_paths(item, False) + expected_paths(item, True))
    matches = [(s,e,m.group(1)) for s,e in spans(text)
               if (m := MODEL_RE.match(text[s:e])) and m.group(1) in managed]
    current = [x[2] for x in matches]
    if current not in (expected_paths(item, False), expected_paths(item, True)):
        raise ValueError("Unexpected model state: " + item["id"])
    if len(matches) > 1 and text[matches[0][1]:matches[-1][0]].strip():
        raise ValueError("Managed model nodes must be adjacent")
    if active:
        alignment = alignment or {}
        nodes = ([model(item["base"])] if "base" in item else []) + [
            model(item["file"], alignment.get("offset", item["offset"]), alignment.get("rotate", item["rotate"]))]
    else:
        nodes = [model(item["fallback"])]
    return text[:matches[0][0]] + "\n ".join(nodes) + text[matches[-1][1]:]

def read_registry(root):
    data = json.loads((root / REGISTRY).read_text(encoding="utf-8"))
    if data["schema"] != 2:
        raise ValueError("Unsupported registry")
    return data["items"]

def activate(root=ROOT, reset=False, check=False, require_all=False):
    items = read_registry(root)
    override_file = root / "3dmodels/vendor/alignment.json"
    overrides = json.loads(override_file.read_text(encoding="utf-8")) if override_file.exists() else {}
    if not isinstance(overrides, dict) or set(overrides) - {i["id"] for i in items}:
        raise ValueError("Unknown alignment override")
    plans = {}
    for item in items:
        exists = (root / item["file"]).is_file()
        if not reset and require_all and not exists:
            raise ValueError("Missing vendor model: " + item["file"])
        active = exists and not reset
        if active:
            validate_step(root / item["file"])
            if "base" in item:
                validate_step(root / item["base"])
        if not isinstance(overrides.get(item["id"], {}), dict):
            raise ValueError("Invalid alignment override")
        plans[item["id"]] = (item, active)
    board_path = root / BOARD
    board = board_path.read_text(encoding="utf-8")
    edits, seen = {}, set()
    for s,e in spans(board):
        match = re.match(r'\(footprint\s+"Diploma_Footprints:([^"]+)"', board[s:e])
        if match and match.group(1) in plans:
            name = match.group(1)
            item, active = plans[name]
            edits[(s,e)] = rewrite_footprint(board[s:e], item, active, overrides.get(name))
            seen.add(name)
    if seen != set(plans):
        raise ValueError("Missing managed board footprint")
    result = board
    for (s,e), value in sorted(edits.items(), reverse=True):
        result = result[:s] + value + result[e:]
    outputs = {board_path: result}
    for name, (item, active) in plans.items():
        path = root / "Libraries/Diploma_Footprints.pretty" / (name + ".kicad_mod")
        outputs[path] = rewrite_footprint(path.read_text(encoding="utf-8"), item, active, overrides.get(name))
    # Validate every input and prepare every change before writing any file.
    for path, value in outputs.items():
        if not check and path.read_text(encoding="utf-8") != value:
            eol = "\r\n" if b"\r\n" in path.read_bytes() else "\n"
            path.write_text(value, encoding="utf-8", newline=eol)
    return {name: "vendor" if active else "fallback" for name, (_,active) in plans.items()}

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="Preview without writing")
    parser.add_argument("--reset", action="store_true", help="Restore fallback references")
    parser.add_argument("--require-all", action="store_true", help="Require all three originals")
    args = parser.parse_args()
    if args.reset and args.require_all:
        parser.error("--reset and --require-all conflict")
    try:
        states = activate(reset=args.reset, check=args.check, require_all=args.require_all)
    except (ValueError, OSError, TypeError) as exc:
        parser.exit(1, f"ERROR: {exc}\n")
    for name, state in states.items():
        print(f"{name}: {state}")
    print("Check only; no files changed." if args.check else "Updated the catalog fixture and library footprints.")

if __name__ == "__main__":
    main()
