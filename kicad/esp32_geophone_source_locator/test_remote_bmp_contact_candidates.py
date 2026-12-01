import math
import tempfile
import unittest
from pathlib import Path
import cadquery as cq
import generate_remote_bmp_contact_candidates as m


class BMPContacts(unittest.TestCase):
    def test_board_geometry_and_holes(self):
        board,pads=m.module_geometry()
        self.assertTrue(board.isValid())
        self.assertAlmostEqual(board.Volume(),162.78794318899344*1.6,places=6)
        self.assertEqual(len(pads),6)
        for pad in pads.values():
            self.assertTrue(pad.isValid())

    def test_six_candidate_connections(self):
        report,parts=m.evaluate()
        self.assertEqual(len(parts),12)
        self.assertEqual(report['candidateCount'],6)
        self.assertEqual(report['qualifiedFullWires'],0)
        for row in report['contacts']:
            self.assertAlmostEqual(row['bareLengthMm'],2.48,places=6)
            self.assertAlmostEqual(row['boardGapMm'],.416406841-.16,places=6)
            self.assertGreater(row['solderPadFaceAreaMm2'],.5)

    def test_misaligned_source_rejected(self):
        starts=dict(m.STARTS);starts['JB1:1']=(19.5,-19.5,19.4)
        with self.assertRaises(ValueError):m.evaluate(starts)

    def test_obstruction_rejected(self):
        obstacle=cq.Solid.makeBox(.2,.2,.2,cq.Vector(19.6,-20.1,19.3))
        with self.assertRaises(ValueError):m.evaluate(obstacles=[obstacle])

    def test_step_roundtrip(self):
        _,parts=m.evaluate()
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)/'contacts.step'
            m.export_checked(parts,p)
            self.assertTrue(p.is_file())


if __name__=='__main__':unittest.main()
