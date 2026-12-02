import math
import unittest
import cadquery as cq
import verify_remote_clamp_continuous_motion as m
import generate_remote_integrated_sensor_wires as w

class ContinuousMotionTests(unittest.TestCase):
    def test_screw_sweep_volume(self):
        s=m.screw(7.,3.25)
        self.assertAlmostEqual(s.Volume(),math.pi*(3+1.9**2*(1.25+3.25)),places=6)
        for x in (0.,.137,1.625,3.25):
            p=m.screw(7.,0).translate((x,0,0))
            self.assertAlmostEqual(w.common(s,p),p.Volume(),places=6)

    def test_detects_midpath_collision(self):
        s=cq.Solid.makeBox(1,1,1);ob=cq.Solid.makeBox(.2,.2,.2,cq.Vector(2.1,.4,.4))
        self.assertEqual(w.common(s,ob),0.)
        self.assertEqual(w.common(s.translate((4,0,0)),ob),0.)
        r=m.inspect(m.face_envelopes(s,4),[('between',ob)],set())
        self.assertEqual(r['status'],'collision')
        self.assertTrue(r['exactHits'])

    def test_full_cylinder_requires_conservative_bound(self):
        s=cq.Solid.makeCylinder(1,2,cq.Vector(0,0,0),cq.Vector(0,1,0))
        self.assertTrue(any(kind=='conservative' for _,kind,_ in m.face_envelopes(s,1)))

    def test_disjoint_sweep_passes(self):
        s=cq.Solid.makeBox(1,1,1);ob=s.translate((0,2,0))
        self.assertEqual(m.inspect(m.face_envelopes(s,4),[('clear',ob)],set())['status'],'continuous_positive_volume_screen_pass')

    def test_invalid_travel_rejected(self):
        with self.assertRaises(ValueError):m.screw(7.,-1.)
        with self.assertRaises(ValueError):m.face_envelopes(cq.Solid.makeBox(1,1,1),0.)

if __name__=='__main__':unittest.main()
