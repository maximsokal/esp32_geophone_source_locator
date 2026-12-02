import math,unittest
import cadquery as cq
import generate_remote_xiao_staggered_launches as launch
import generate_remote_xiao_route6 as route
import generate_remote_xiao_route10 as route10
import generate_remote_integrated_sensor_wires as w

class StaggeredTests(unittest.TestCase):
 def test_neighbor_heights(self):
  self.assertEqual(set(launch.HEIGHT_ANGLES),{1,3,5,7,9,11})
  self.assertNotEqual(launch.HEIGHT_ANGLES[3],launch.HEIGHT_ANGLES[5])
  self.assertNotEqual(launch.HEIGHT_ANGLES[7],launch.HEIGHT_ANGLES[9])
 def test_nonquarter_bends(self):
  a=cq.Vector(-23.95,17.57,14.25);t=cq.Vector(0,-1,-1).normalized()
  for angle in (15,30,45,60):
   e,b,v=launch.extension(a,t,angle,90)
   self.assertEqual(len(e),2);self.assertAlmostEqual(e[-1].radius(),3.,places=6)
   self.assertAlmostEqual(sum(s.Length() for s in e),.5+3*math.radians(angle),places=6)
   self.assertAlmostEqual((e[0].tangentAt(1)-e[1].tangentAt(0)).Length,0.,places=6)
   self.assertAlmostEqual(t.dot(v),math.cos(math.radians(angle)),places=6)
 def test_reject_angle(self):
  with self.assertRaises(ValueError):launch.extension(cq.Vector(0,0,0),cq.Vector(0,1,0),90,0)
 def test_continuous_route6(self):
  e,env,core,jacket,tip,length=route.geometry((-22.035,15.2565,35.193),(-17.81,21.08,15.35))
  self.assertEqual(len(e),14);self.assertAlmostEqual(length,46.28908464219143,places=6)
  self.assertTrue(all(abs(s.radius()-3.)<1e-6 for s in e if s.geomType()=='CIRCLE'))
  self.assertTrue(core.isValid() and jacket.isValid());self.assertEqual(len(core.Solids()),1);self.assertEqual(len(jacket.Solids()),1)
  self.assertLessEqual(w.common(core,jacket),w.TOL);self.assertAlmostEqual(tip.BoundingBox().xmax,-22.035,places=6)
 def test_continuous_route10_merged_straights(self):
  e,env,core,jacket,tip,length=route10.geometry((-22.035,18.7188,21.846),(-17.81,26.16,15.35))
  self.assertEqual(len(e),16);self.assertAlmostEqual(length,58.22433654296665,places=6)
  self.assertTrue(all(abs(s.radius()-3.)<1e-6 for s in e if s.geomType()=='CIRCLE'))
  self.assertTrue(core.isValid() and jacket.isValid());self.assertEqual(len(core.Solids()),1);self.assertEqual(len(jacket.Solids()),1)
  self.assertLessEqual(w.common(core,jacket),w.TOL);self.assertAlmostEqual(tip.BoundingBox().xmax,-22.035,places=6)
 def test_alternate_pad_approaches(self):
  for point,phi in [((-22.035,15.2565,35.193),270),((-22.035,18.7188,21.846),270),((-22.035,26.0888,25.596),135)]:
   a,t,edges,tip=route.terminal(point,phi)
   self.assertAlmostEqual(edges[1].radius(),3.,places=6);self.assertAlmostEqual(tip.BoundingBox().xmax,point[0],places=6)
   self.assertAlmostEqual(sum(e.Length() for e in edges)+.8,4.19694874950153,places=6)
 def test_wrong_launch_rejected(self):
  with self.assertRaises(ValueError):route.geometry((-22.035,15.2565,35.193),(-17.81,21.08,15.4))
if __name__=='__main__':unittest.main()
