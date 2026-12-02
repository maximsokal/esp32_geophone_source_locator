import math
import tempfile
import unittest
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_route8 as m
import generate_remote_integrated_sensor_wires as w

class Route8Tests(unittest.TestCase):
    def test_exact_route_and_contact_geometry(self):
        shapes,core,jacket,tc,tj,length=m.route_geometry((-22.035,25.4165,18.587),m.POINTS[0])
        self.assertAlmostEqual(length,42.943695651424974,places=6)
        self.assertEqual(len(m.route_segments()),10)
        self.assertEqual(len(core.Solids()),1)
        self.assertEqual(len(jacket.Solids()),1)
        self.assertAlmostEqual(w.common(core,jacket),0.,places=6)
        self.assertAlmostEqual(shapes[-1].BoundingBox().xmax,-22.035,places=6)
    def test_mode_minus_one_roundtrip_and_unchanged_threshold(self):
        a=cq.Solid.makeBox(1,2,3);b=a.translate((4,0,0))
        with tempfile.TemporaryDirectory() as tmp:
            matches=m.export_checked([a,b],Path(tmp)/'test.step')
        self.assertEqual(len(matches),2)
        self.assertTrue(all(r['centroidErrorMm']<=1e-5 for r in matches))
    def test_wrong_source_fails(self):
        with self.assertRaises(ValueError):m.route_geometry((-22.035,25.4165,18.587),(-14.31,18.54,12.4))
if __name__=='__main__':unittest.main()
