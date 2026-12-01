import unittest
import cadquery as cq
import generate_remote_integrated_sensor_wires as m

class RoundtripGeometryTests(unittest.TestCase):
    def test_preserves_identity_on_reordered_solids(self):
        a=cq.Solid.makeBox(1,2,3)
        b=a.translate((3,0,0))
        records=m.verify_roundtrip({'a':a,'b':b},[b,a])
        self.assertEqual([r['id'] for r in records],['a','b'])

    def test_rejects_equal_bounds_volume_shifted_hole(self):
        a=cq.Solid.makeBox(4,4,2)
        p=a.cut(cq.Solid.makeCylinder(.5,2,cq.Vector(1,2,0)))
        q=a.cut(cq.Solid.makeCylinder(.5,2,cq.Vector(3,2,0)))
        self.assertAlmostEqual(p.Volume(),q.Volume(),places=7)
        self.assertEqual(m.bbox(p),m.bbox(q))
        with self.assertRaises(ValueError):m.verify_roundtrip({'a':p},[q])

    def test_rejects_duplicate_identity(self):
        a=cq.Solid.makeBox(1,2,3)
        with self.assertRaises(ValueError):m.verify_roundtrip({'a':a,'b':a},[a,a])

if __name__=='__main__':unittest.main()
