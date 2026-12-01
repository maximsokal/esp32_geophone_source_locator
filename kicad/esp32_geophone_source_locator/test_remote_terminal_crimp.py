import tempfile
import unittest
from pathlib import Path

import cadquery as cq
import generate_remote_socket_housing as housing
import generate_remote_terminal_crimp as g


class TerminalCrimpTests(unittest.TestCase):
    def test_metal_is_continuous(self):
        parts = g.build_termination()
        self.assertTrue(parts['metal'].isValid())
        self.assertEqual(len(parts['metal'].Solids()), 1)
        self.assertGreater(parts['metal'].Volume(), housing.build_contact(.32).Volume())
        self.assertLess(parts['metal'].distance(parts['copper']), 1e-7)
        r=g.continuity(parts)
        self.assertEqual(r['unionSolids'],1)
        self.assertAlmostEqual(r['interfaceAreaMm2'],.6031857894892418,places=6)
        disconnected=dict(parts,copper=parts['copper'].translate((2,0,0)))
        with self.assertRaises(ValueError):g.continuity(disconnected)

    def test_materials_separate_and_contact(self):
        parts = g.build_termination()
        for left, right in (('metal','copper'),('metal','insulation'),('copper','insulation')):
            self.assertLess(housing.overlap(parts[left],parts[right]),1e-6)
            self.assertLess(parts[left].distance(parts[right]),1e-7)
        self.assertAlmostEqual(parts['insulation'].BoundingBox().zmin,6.92)
        self.assertAlmostEqual(parts['copper'].BoundingBox().zmin,6.30)

    def test_pin_clearance(self):
        for width in (.63,.64,.65):
            parts=g.build_termination(pin_width=width)
            pin=housing.make_pin(width,6.1)
            self.assertLess(housing.overlap(parts['metal'],pin),1e-6)
            self.assertLess(parts['metal'].distance(pin),1e-7)
            self.assertLess(housing.overlap(parts['copper'],pin),1e-6)
        self.assertGreater(g.BRIDGE_START-6.1,0)

    def test_housing_and_cap_passage(self):
        report=g.check_fit(.70)
        self.assertTrue(report['staticFit'])
        self.assertTrue(report['capPassage'])
        self.assertEqual(report['capMotionHits'],[])
        self.assertGreater(report['minNominalApertureClearanceMm'],0)

    def test_thicker_jacket_static_but_assembly_blocked(self):
        report=g.check_fit(.80)
        self.assertTrue(report['staticFit'])
        self.assertFalse(report['capPassage'])
        self.assertTrue(report['capMotionHits'])

    def test_adjacent_pins(self):
        r=g.check_adjacent(.70)
        self.assertEqual(r['checkedPairs'],66)
        self.assertEqual(r['hits'],[])
        self.assertGreater(r['minMetalGapMm'],1.4)

    def test_tolerance_and_invalid(self):
        r=g.tolerance_stack()
        self.assertGreater(r['corners'],1)
        self.assertGreater(r['minApertureClearanceMm'],0)
        self.assertGreater(r['minPinTipGapMm'],0)
        self.assertGreater(r['minChamberTopGapMm'],0)
        for diameter in (.2,1.4,float('nan')):
            with self.assertRaises(ValueError):g.build_termination(jacket_diameter=diameter)

    def test_side_exit_screen(self):
        r=g.side_exit_screen()
        self.assertEqual(len(r),36)
        self.assertTrue(all(len(x['directions'])==4 for x in r))
        self.assertEqual(sum(bool(x['clearDirections']) for x in r),14)
        self.assertEqual(sum(len(x['clearDirections']) for x in r),50)
        self.assertTrue(all(not x['clearDirections'] for x in r if x['ref'] in ('JX1','JG1')))
        self.assertEqual(sum(bool(x['clearDirections']) for x in r if x['ref']=='JB1'),2)

    def test_step_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            restored_parts={}
            for name,shape in g.build_termination().items():
                p=Path(tmp)/(name+'.step')
                housing.export_checked(shape,p)
                restored=cq.importers.importStep(str(p)).val()
                self.assertAlmostEqual(restored.Volume(),shape.Volume(),places=6)
                restored_parts[name]=restored
            self.assertEqual(g.continuity(restored_parts)['unionSolids'],1)


if __name__=='__main__':
    unittest.main()
