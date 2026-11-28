"""Fail closed on the mechanical catalog's committed model references.

This is not an electrical netlist/DRC checker. The catalog intentionally has
board-only footprints and no copper. Run real KiCad STEP export separately.
"""
import json
import re
from collections import Counter
from pathlib import Path
from activate_vendor_models import read_registry, spans, local_model_paths, expected_paths, validate_step

ROOT = Path(__file__).resolve().parent
manifest = json.loads((ROOT / "model_manifest.json").read_text(encoding="utf-8"))
board = (ROOT / "esp32_geophone_source_locator.kicad_pcb").read_text(encoding="utf-8")

def require(condition, message):
    if not condition:
        raise SystemExit(message)

types = {m["id"]: m for m in manifest["types"]}
require(len(types) == len(manifest["types"]), "Duplicate model types")
instances = manifest["instances"]
refs = [i["ref"] for i in instances]
require(len(set(refs)) == len(refs), "Duplicate catalog references")
require(manifest["mode"] == "mechanical_catalog_not_routable", "Unexpected catalog mode")
require(manifest["blocked"], "Incomplete catalog must report blocked items")
actual = Counter(re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"', board))
expected = Counter()
vendor = {i["id"]: i for i in read_registry(ROOT)}
board_models = {}
for start, end in spans(board):
    fp = board[start:end]
    if fp.startswith('(footprint "Diploma_Footprints:'):
        ref = re.search(r'\(fp_text reference "([^"]+)"', fp)
        if ref:
            board_models[ref.group(1)] = local_model_paths(fp)
for inst in instances:
    t = types[inst["id"]]
    fallback = f'3dmodels/{t["category"]}/{t["id"]}.step'
    paths = board_models.get(inst["ref"], [])
    options = [[fallback]]
    if t["id"] in vendor:
        options.append(expected_paths(vendor[t["id"]], True))
    require(paths in options, "Unexpected model selection: " + inst["ref"])
    for path in paths:
        expected[path] += 1
        if path != fallback:
            validate_step(ROOT / path)
    require(f'(fp_text reference "{inst["ref"]}"' in board, "Missing placement: " + inst["ref"])
    w, length, h = t["dims"]
    require(min(w, length, h) > 0, "Invalid dimensions")
    carrier = manifest["carrier"]
    require(carrier["xmin"] <= inst["x"]-w/2 and inst["x"]+w/2 <= carrier["xmax"] and carrier["ymin"] <= inst["y"]-length/2 and inst["y"]+length/2 <= carrier["ymax"], "Outside catalog carrier: " + inst["ref"])
require(actual == expected, "Model-path counts differ from manifest")
require(not re.search(r'\((?:pad|segment|via|zone)\s', board), "Mechanical catalog must not invent copper")
for idx, a in enumerate(instances):
    aw, al, _ = types[a["id"]]["dims"]
    for b in instances[idx+1:]:
        bw, bl, _ = types[b["id"]]["dims"]
        require(abs(a["x"]-b["x"]) >= (aw+bw)/2 or abs(a["y"]-b["y"]) >= (al+bl)/2, f'Catalog envelopes overlap: {a["ref"]}, {b["ref"]}')
for t in types.values():
    path = ROOT / "3dmodels" / t["category"] / (t["id"]+".step")
    data = path.read_text(encoding="ascii")
    require(data.startswith("ISO-10303-21;") and data.rstrip().endswith("END-ISO-10303-21;"), "Invalid STEP wrapper: " + path.name)
    require("MANIFOLD_SOLID_BREP(" in data, "No solid: " + path.name)
    ids = re.findall(r'^#(\d+)\s*=', data, re.M)
    require(len(set(ids)) == len(ids), "Duplicate STEP entity")
    require(set(re.findall(r'#(\d+)', data)) == set(ids), "Dangling STEP references")
    footprint = (ROOT/"Diploma_Footprints.pretty"/(t["id"]+".kicad_mod")).read_text(encoding="utf-8")
    require(all(board_models.get(i["ref"]) == local_model_paths(footprint) for i in instances if i["id"] == t["id"]), "Footprint model path mismatch")
    require(t["source"].startswith("https://") and t["quality"] in {"outline_only","dimensioned_envelope","candidate_outline","layout_derived_candidate","library_package","detail_candidate","library_package_candidate","library_package_sample"}, "Missing provenance")
print(f"PASS: {len(types)} STEP source files, {len(instances)} catalog placements, local paths, disjoint envelopes; {len(manifest['blocked'])} blocked groups retained.")
