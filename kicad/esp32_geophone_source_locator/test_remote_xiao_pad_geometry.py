import math,unittest
from pathlib import Path
import audit_remote_xiao_pad_geometry as m

ROOT=Path(__file__).resolve().parent

class XiaoPadGeometryTests(unittest.TestCase):
    def test_nine_nominal_centers_inside_drill(self):
        pads,records=m.build(ROOT)
        self.assertEqual(len(pads),17)
        self.assertEqual(len(records),12)
        self.assertEqual(sum(r['originalCenterCopperClearanceMm']<0 for r in records),9)
        self.assertEqual(sum(r['electricalLinkBlocked'] for r in records),2)
        for r in records:
            self.assertAlmostEqual(r['nativeDiskAreaMm2'],math.pi*.16**2,places=6)
            self.assertGreaterEqual(r['nominalCopperEdgeMarginMm'],.19)

    def test_center_inside_hole_and_offset_clear(self):
        holes=[(-.408,.425),(.862,.35)]
        self.assertAlmostEqual(m.pad_clearance(0,0,1.626,1.725,holes),-.017)
        margin,y,z=m.choose_contact(1.626,1.725,holes)
        self.assertGreater(margin,.35)
        self.assertGreater(abs(y),.3)

    def test_tiny_pad_fails_closed(self):
        with self.assertRaises(ValueError):m.choose_contact(.2,.2,[])

if __name__=='__main__':unittest.main()
