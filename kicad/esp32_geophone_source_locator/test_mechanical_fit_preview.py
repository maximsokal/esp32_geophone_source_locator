"""Static checks of separate mechanical-only preview; no KiCad render claim."""
import json
import re
import unittest
from pathlib import Path
from activate_vendor_models import spans
ROOT = Path(__file__).resolve().parent

class MechanicalFit(unittest.TestCase):
    def setUp(self):
        self.study = json.loads((ROOT / "mechanical_fit_contract.json").read_text(encoding="utf-8"))
        self.preview = (ROOT / self.study["previewFile"]).read_text(encoding="utf-8")
        self.fps = {}
        for a,b in spans(self.preview):
            node = self.preview[a:b]
            if node.startswith("(footprint "):
                ref = re.search(r'\(property "Reference" "([^"]+)"', node).group(1)
                self.assertNotIn(ref, self.fps)
                self.fps[ref] = node

    def test_preview_only_no_electrical_items(self):
        self.assertEqual(len(self.fps), 171)
        self.assertNotRegex(self.preview, r'\((?:pad|net|path)\s')
        self.assertTrue(all("board_only exclude_from_pos_files exclude_from_bom" in f for f in self.fps.values()))

    def test_battery_poses_and_interference(self):
        data = self.study["battery"]
        self.assertAlmostEqual(data["lengthMm"] - data["holderInnerLengthMm"], data["endWallInterferenceMm"])
        self.assertGreater(data["endWallInterferenceMm"], 0)
        for ref, pose in data["poses"].items():
            x,y = pose["positionMm"]
            self.assertIn(f"(at {x:g} {y:g} {pose['angle']})", self.fps[ref])
            self.assertIn("(offset (xyz 0 0 1.6))", self.fps[ref])

    def test_open_case_has_no_lid(self):
        case = self.study["remotes"]
        step = (ROOT / case["caseModel"]).read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"MANIFOLD_SOLID_BREP\(", step)), 5)
        self.assertNotIn("MANIFOLD_SOLID_BREP('lid'", step)
        self.assertEqual(sum(k.startswith("CASE_REMOTE_") for k in self.fps), 4)

    def test_connector_findings_not_accepted_as_clearance(self):
        for item in self.study["connectorAccess"]:
            self.assertIn(item["clearanceStatus"], ("candidate_obstructed", "no_planar_component_obstruction_wall_opening_unverified"))
        self.assertTrue(self.study["blockers"])

if __name__ == "__main__":
    unittest.main()
