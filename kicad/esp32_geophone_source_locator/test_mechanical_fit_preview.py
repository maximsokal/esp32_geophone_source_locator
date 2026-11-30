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


from copy import deepcopy
from tempfile import TemporaryDirectory
from mechanical_clearance_audit import obstruction_list, validate_corridors, parse_footprints, validate_preview


class ClearanceRegression(unittest.TestCase):
    def setUp(self):
        self.items = [dict(reference='J2',group='MAIN',positionMm=[5,10],envelopeMm=[0,10,10,20]),dict(reference='U303',group='MAIN',positionMm=[5,5],envelopeMm=[0,0,10,10]),dict(reference='R9',group='REMOTE_1',positionMm=[25,5],envelopeMm=[24,4,26,6]),dict(reference='J6',group='REMOTE_1',positionMm=[25,10],envelopeMm=[20,10,30,20])]
        self.access = [dict(ref='J2',scope='MAIN',boundsMm=[0,0,10,10],intersectsFootprintEnvelopes=['U303'],clearanceStatus='candidate_obstructed'),dict(ref='J6',scope='REMOTE_1',boundsMm=[20,-5,30,0],intersectsFootprintEnvelopes=[],clearanceStatus='no_planar_component_obstruction_wall_opening_unverified')]

    def test_baseline(self):
        validate_corridors(self.items,self.access)

    def test_four_stale_data_mutations(self):
        for kind in ('clear', 'move_remote', 'move_corridor', 'move_sd'):
            with self.subTest(kind=kind):
                items,access=deepcopy(self.items),deepcopy(self.access)
                if kind=='clear': access[0]['intersectsFootprintEnvelopes']=[]
                elif kind=='move_remote': items[2]['envelopeMm']=[24,-4,26,-2]
                elif kind=='move_corridor': access[0]['boundsMm']=[40,40,50,50]
                else: items[1]['envelopeMm']=[40,40,50,50]
                with self.assertRaisesRegex(ValueError,'obstruction mismatch'):
                    validate_corridors(items,access)

    def test_invalid_rectangles(self):
        for rect in ([10,0,0,10],[0,0,0,10],[0,0,float('nan'),10]):
            with self.subTest(rect=rect), self.assertRaises(ValueError):
                obstruction_list(self.items,dict(self.access[0],boundsMm=rect))

    def test_duplicate_status_and_unknown_owner(self):
        for patch in ({'intersectsFootprintEnvelopes':['U303','U303']},{'clearanceStatus':'physical_pass'},{'ref':'missing'}):
            with self.subTest(patch=patch), self.assertRaises(ValueError):
                validate_corridors(self.items,[dict(self.access[0],**patch)])

    def test_touching_boundary_is_not_positive_area(self):
        self.assertEqual(obstruction_list(self.items,dict(self.access[0],boundsMm=[10,0,20,10])),[])

    def test_parse_duplicate_and_nonfinite_transform(self):
        for node in (self.node('J2')+self.node('J2'), self.node('J2',offset='0 0 nan')):
            with self.subTest(node=node), self.assertRaises(ValueError):
                parse_footprints('(kicad_pcb '+node+')')

    @staticmethod
    def node(ref,xy='5 10',offset='0 0 0',rotation='0 0 0',path='part.step'):
        return f'(footprint "test" (at {xy}) (property "Reference" "{ref}") (model "${{KIPRJMOD}}/{path}" (offset (xyz {offset})) (scale (xyz 1 1 1)) (rotate (xyz {rotation}))))'

    def test_preview_mutations(self):
        with TemporaryDirectory() as td:
            root=Path(td)
            (root/'part.step').write_text('ISO-10303-21;\nMANIFOLD_SOLID_BREP(\nEND-ISO-10303-21;')
            seed=parse_footprints('(kicad_pcb '+self.node('J2')+')')
            inventory=[self.items[0]]
            def run(node):
                return validate_preview(root,inventory,seed,parse_footprints('(kicad_pcb '+node+')'),{}, {}, {})
            run(self.node('J2'))
            for node in (self.node('J2')+self.node('EXTRA'),self.node('J2',xy='5.1 10'),self.node('J2',offset='0 0 1'),self.node('J2',rotation='0 0 90'),self.node('J2',path='missing.step'),self.node('J2',path='../part.step')):
                with self.subTest(node=node), self.assertRaises(ValueError):
                    run(node)


class RepositoryClearance(unittest.TestCase):
    def setUp(self):
        self.inventory = json.loads((ROOT / 'pcb_assembly_inventory.json').read_text(encoding='utf-8'))
        self.study = json.loads((ROOT / 'mechanical_fit_contract.json').read_text(encoding='utf-8'))

    def test_recomputed_connector_obstructions(self):
        access = self.study['connectorAccess']
        self.assertEqual({x['ref'] for x in access}, {'J6','J2006','J3006','J4006','J2','U303','U308'})
        validate_corridors(self.inventory['components'], access)

    def test_all_preview_model_transforms(self):
        items = self.inventory['components']
        seed = parse_footprints((ROOT / 'esp32_geophone_source_locator.kicad_pcb').read_text(encoding='utf-8'))
        preview = parse_footprints((ROOT / self.study['previewFile']).read_text(encoding='utf-8'))
        batteries = self.study['battery']['poses']
        offsets = dict(self.study['panel']['modelOffsetsMm'])
        offsets.update({x['reference']:self.study['remotes']['assumedFloorMm'] for x in items if x['group'].startswith('REMOTE_')})
        offsets.update({r:p['z'] for r,p in batteries.items()})
        cases = {}
        for group, data in self.inventory['layout']['mechanicalStudy']['remotes'].items():
            x1,y1,x2,y2 = data['outerBoundsMm']
            cases['CASE_'+group] = (((x1+x2)/2,(y1+y2)/2,0), ((self.study['remotes']['caseModel'],(0,0,0),(1,1,1),(0,0,0)),))
        validate_preview(ROOT, items, seed, preview, batteries, offsets, cases)


if __name__ == "__main__":
    unittest.main()
