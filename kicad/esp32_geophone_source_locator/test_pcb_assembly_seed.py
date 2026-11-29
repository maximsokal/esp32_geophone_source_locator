"""Verify static assembly placement inventory; not electrical synchronization."""
import json
import re
import unittest
from pathlib import Path
from activate_vendor_models import spans

ROOT = Path(__file__).resolve().parent

def children(text, kind):
    return [text[a:b] for a,b in spans(text) if re.match(r'\(' + kind + r'\s', text[a:b])]

class AssemblySeed(unittest.TestCase):
    def setUp(self):
        self.inv = json.loads((ROOT / "pcb_assembly_inventory.json").read_text(encoding="utf-8"))
        self.board = (ROOT / "esp32_geophone_source_locator.kicad_pcb").read_text(encoding="utf-8")
        self.fps = {}
        for fp in children(self.board, "footprint"):
            ref = re.search(r'\(property "Reference" "([^"]+)"', fp).group(1)
            self.assertNotIn(ref, self.fps)
            self.fps[ref] = fp

    def test_all_assembly_references_and_pads(self):
        items = self.inv["components"]
        self.assertEqual(set(self.fps), {x["reference"] for x in items})
        self.assertEqual(len(self.fps), 167)
        for item in items:
            fp = self.fps[item["reference"]]
            self.assertIn('(footprint "' + item["footprint"] + '"', fp)
            self.assertIn('(path "' + item["pcbPath"] + '")', fp)
            pads = set(re.findall(r'\(pad "([^"]+)"', fp))
            self.assertEqual(pads, set(item["padNumbers"]))
            self.assertLessEqual(set(item["pins"]), pads)

    def test_local_model_files_exist(self):
        for path in re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"', self.board):
            self.assertTrue((ROOT / path).is_file(), path)

    def test_five_groups_no_2d_overlap(self):
        items = self.inv["components"]
        self.assertEqual({g: sum(x["group"] == g for x in items) for g in
                          ("MAIN", "REMOTE_1", "REMOTE_2", "REMOTE_3", "REMOTE_4")},
                         {"MAIN": 51, "REMOTE_1": 29, "REMOTE_2": 29, "REMOTE_3": 29, "REMOTE_4": 29})
        for i,a in enumerate(items):
            x1,y1,x2,y2 = a["envelopeMm"]
            for b in items[i+1:]:
                u1,v1,u2,v2 = b["envelopeMm"]
                self.assertFalse(x1 < u2 and x2 > u1 and y1 < v2 and y2 > v1)

    def test_unique_board_uuids(self):
        uuids = re.findall(r'\(uuid "([^"]+)"', self.board)
        self.assertEqual(len(uuids), len(set(uuids)))

    def test_mechanical_study_positions_and_bounds(self):
        study = self.inv["layout"]["mechanicalStudy"]
        self.assertEqual(len(study["mainZones"]), 5)
        self.assertEqual(len(study["remotes"]), 4)
        self.assertGreaterEqual(study["minimumMainEnvelopeGapMm"], 3)
        self.assertGreaterEqual(study["minimumRemoteEnvelopeGapMm"], 1.5)
        for item in self.inv["components"]:
            fp = self.fps[item["reference"]]
            at = children(fp, "at")[0]
            position = list(map(float, re.findall(r'[-+]?\d+(?:\.\d+)?', at)))
            self.assertEqual(position[:2], item["positionMm"])
            bounds = (study["mainZones"][item["mechanicalZone"]]["boundsMm"]
                      if item["group"] == "MAIN" else
                      study["remotes"][item["group"]]["innerBoundsMm"])
            x1,y1,x2,y2 = item["envelopeMm"]
            self.assertGreaterEqual(x1, bounds[0] - 1e-4)
            self.assertGreaterEqual(y1, bounds[1] - 1e-4)
            self.assertLessEqual(x2, bounds[2] + 1e-4)
            self.assertLessEqual(y2, bounds[3] + 1e-4)

    def test_remote_layout_repeated(self):
        study = self.inv["layout"]["mechanicalStudy"]
        layouts = []
        for index in range(1, 5):
            group = f"REMOTE_{index}"
            x,y,*_ = study["remotes"][group]["innerBoundsMm"]
            layout = {}
            for item in self.inv["components"]:
                if item["group"] != group:
                    continue
                ref = item["reference"]
                if index > 1:
                    ref = re.sub(r'\d+
    unittest.main()
, lambda m: str(int(m.group()) - index * 1000), ref)
                layout[ref] = tuple(round(v - (x if i % 2 == 0 else y), 4)
                                    for i,v in enumerate(item["envelopeMm"]))
            self.assertEqual(len(layout), 29)
            layouts.append(layout)
        self.assertTrue(all(layout == layouts[0] for layout in layouts))

if __name__ == "__main__":
    unittest.main()
