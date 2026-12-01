import itertools
import unittest
import cadquery as cq
import generate_remote_xiao_service_revision as m

class XiaoServiceTests(unittest.TestCase):
    def test_original_support_and_insert_block_access(self):
        original=m.mount(26.28)
        self.assertGreater(m.common(original['bracket'],m.tools()['JX1:8']),0)
        self.assertGreater(m.common(original['insert'],m.tools()['JX1:9']),0)

    def test_relocated_mount_clears_all_twelve_tools(self):
        parts=m.mount()
        self.assertEqual(len(parts),4)
        self.assertAlmostEqual(m.seat_area(parts['bracket']),.96,places=6)
        self.assertGreaterEqual(min(s.distance(t) for s in parts.values() for t in m.tools().values()),.1)
        self.assertTrue(all(m.common(a,b)<m.TOL for a,b in itertools.combinations(parts.values(),2)))

    def test_clamp_reinforces_cover_without_changing_channels(self):
        old=m.clamp_parts(reinforced=False)
        new=m.clamp_parts()
        self.assertAlmostEqual(new['cover'].Volume()-old['cover'].Volume(),.5*3.4*4.95,places=6)
        for key in old:
            if key!='cover':self.assertAlmostEqual(old[key].Volume(),new[key].Volume(),places=6)
        self.assertGreater(m.cover_backing(True),m.cover_backing(False))
        self.assertTrue(all(m.common(s,w)<m.TOL for s in new.values() for w in m.witnesses().values()))
        self.assertTrue(all(m.common(a,b)<m.TOL for a,b in itertools.combinations(new.values(),2)))

    def test_six_straight_extensions_cover_full_guide(self):
        ext=m.extensions()
        self.assertEqual(len(ext),6)
        for k,s in ext.items():
            self.assertAlmostEqual(s.BoundingBox().ylen,2.3,places=6)
            self.assertAlmostEqual(s.Volume(),3.141592653589793*.35**2*2.3,places=6)
            self.assertTrue(all(m.common(s,t)<m.TOL for t in m.clamp_parts().values()))
        self.assertGreaterEqual(min(a.distance(b) for a,b in itertools.combinations(ext.values(),2)),.1-m.TOL)

    def test_wall_hole_relocation(self):
        old=m.wall_coupon()
        new=m.relocate_wall_hole(old)
        self.assertAlmostEqual(new.Volume(),old.Volume(),places=6)
        self.assertAlmostEqual(m.common(new,m.wall_hole(31.2)),0,places=6)
        self.assertAlmostEqual(m.common(new,m.wall_hole(26.28)),m.wall_hole(26.28).Volume(),places=6)
        with self.assertRaises(ValueError):m.relocate_wall_hole(new)

    def test_local_screens_and_roundtrip(self):
        report,parts=m.evaluate()
        self.assertEqual(report['qualifiedFullWires'],0)
        self.assertEqual(report['shortToolClear'],12)
        self.assertEqual(report['guideCoverageMm'],3.4)
        self.assertEqual(report['collisionCount'],0)
        self.assertEqual(report['fullAssemblyVerified'],False)
        self.assertEqual(len(parts),22)

if __name__=='__main__':unittest.main()
