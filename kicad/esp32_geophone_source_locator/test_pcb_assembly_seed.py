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

if __name__ == "__main__":
    unittest.main()
