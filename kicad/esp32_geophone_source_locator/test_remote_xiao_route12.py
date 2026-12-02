import math,unittest
import cadquery as cq
import generate_remote_xiao_route12 as route
import verify_remote_xiao_revised_launches as launch
import generate_remote_integrated_sensor_wires as w

class Route12Tests(unittest.TestCase):
    def test_route_length_radii_and_tangency(self):
        edges,tip,length=route.geometry((-22.035,26.0888,25.596),(-17.81,28.7,15.35))
        self.assertEqual(len(edges),14)
        self.assertAlmostEqual(length,48.132036434882735,places=6)
        self.assertTrue(all(abs(e.radius()-3.)<1e-6 for e in edges if e.geomType()=='CIRCLE'))
        self.assertAlmostEqual(tip.BoundingBox().xmax,-22.035,places=6)
        for a,b in zip(edges,edges[1:]):self.assertAlmostEqual((a.tangentAt(1)-b.tangentAt(0)).Length,0.,places=6)
    def test_reject_wrong_start(self):
        with self.assertRaises(ValueError):route.geometry((-22.035,26.0888,25.596),(-17.81,28.7,15.4))
    def test_five_degree_bend(self):
        for y in (-1,1):
            t=cq.Vector(0,y*math.sqrt(3)/2,.5);e,b,v=launch.short_bend(cq.Vector(0,0,0),t)
            self.assertAlmostEqual(e[-1].radius(),3.,places=6)
            self.assertAlmostEqual(sum(s.Length() for s in e),.1+3*math.radians(5),places=6)
            self.assertAlmostEqual(t.dot(v),math.cos(math.radians(5)),places=6)
            self.assertGreater(v.z,t.z)
    def test_reject_unselected_pin(self):
        with self.assertRaises(ValueError):launch.revised(3)
if __name__=='__main__':unittest.main()
