import json
import unittest
from pathlib import Path

from mechanical_clearance_audit import parse_footprints

ROOT = Path(__file__).resolve().parent


def overlaps(a, b):
    return all(min(a[k+3], b[k+3])-max(a[k], b[k]) > 1e-6 for k in range(3))


class RemotePhotoReference(unittest.TestCase):
    def setUp(self):
        self.study = json.loads((ROOT/'remote_reference_contract.json').read_text(encoding='utf-8'))
        self.recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        self.components = {p['ref']: p for p in self.study['components']}

    def test_reference_coverage_and_model_transforms(self):
        inventory = json.loads((ROOT/'pcb_assembly_inventory.json').read_text(encoding='utf-8'))
        refs = {p['reference'] for p in inventory['components'] if p['group']=='REMOTE_1'}
        omitted = {p['ref'] for p in self.study['omitted']}
        self.assertEqual(len(self.components),17)
        self.assertEqual(len(omitted),12)
        self.assertEqual(refs,set(self.components)|omitted)
        self.assertFalse(set(self.components)&omitted)
        board = parse_footprints((ROOT/self.study['previewFile']).read_text(encoding='utf-8'))
        self.assertEqual(len(board),20)
        ox,oy = self.study['originPcbMm']
        for p in self.study['components']+self.study['mechanical']:
            x,y,z = p['positionModelMm']
            at, models = board[p['ref']]
            self.assertEqual(at,(ox+x,oy-y,0))
            self.assertEqual(models,((p['model'],(0,0,z),(1,1,1),tuple(p['rotationDeg'])),))
            self.assertTrue((ROOT/p['model']).is_file())

    def test_photo_topology_and_openings(self):
        c = self.components
        rj,geo = c['J6']['boundsMm'],c['GEO1']['boundsMm']
        self.assertAlmostEqual((rj[0]+rj[3])/2,0)
        self.assertAlmostEqual(rj[4],25)
        self.assertAlmostEqual(rj[1]-geo[4],1.53)
        self.assertEqual(abs(c['U301']['rotationDeg'][1]),90)
        self.assertEqual(abs(c['U18']['rotationDeg'][1]),90)
        self.assertLess(c['AE1']['boundsMm'][0],-40)
        for ref in ('D2','D3','D4','D5'):
            self.assertGreater(c[ref]['positionModelMm'][2],rj[5])
        self.assertGreater(c['R14']['positionModelMm'][2],geo[5])
        self.assertIsNone(self.study['rf']['antennaSku'])
        self.assertIsNone(self.study['rf']['keepoutMm'])
        case = self.recipes['REMOTE_reference_centered_case_candidate']['parts']
        for p in case:
            x,y=zip(*p['poly'])
            b=[min(x),min(y),p['z'],max(x),max(y),p['z']+p['h']]
            self.assertFalse(overlaps(b,self.study['centeredRj45OpeningMm']))
            self.assertFalse(overlaps(b,self.study['antennaFeedthroughOpeningMm']))
        self.assertTrue(overlaps([-10,25,4.5,10,27,20.6],self.study['centeredRj45OpeningMm']))

    def test_component_aabb_screen(self):
        entries=[p for p in self.components.values() if p['ref']!='AE1']
        for i,a in enumerate(entries):
            for b in entries[i+1:]:
                if {a['ref'],b['ref']}=={'GEO1','R14'}:
                    continue
                self.assertFalse(overlaps(a['boundsMm'],b['boundsMm']),(a['ref'],b['ref']))


if __name__ == '__main__':
    unittest.main()
