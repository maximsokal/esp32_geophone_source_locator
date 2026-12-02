import math,unittest
import cadquery as cq
import generate_remote_xiao_split_launches as m
import generate_remote_integrated_sensor_wires as w

class SplitLaunchTests(unittest.TestCase):
 def test_baseline(self):
  self.assertEqual(set(m.baseline()),set(m.KINDS))
 def test_opposite_source_directions_and_contact(self):
  for az,expected in ((0,(0,1,0)),(180,(0,-1,0))):
   parts,a,t,area=m.make(90,az)
   self.assertAlmostEqual((t-cq.Vector(*expected)).Length,0.,places=6)
   self.assertAlmostEqual(area,.587462657347,places=6)
   self.assertTrue(all(s.isValid() for s in parts.values()))
 def test_all_six_pair_clearances(self):
  parts,r=m.build();self.assertEqual(len(parts),24);self.assertEqual(r['pairMaterialChecks'],240)
  self.assertEqual(len(r['gaps']),15);self.assertFalse(r['hits'])
  self.assertGreaterEqual(r['minimumWireGapLowerBoundMm'],.75)
  self.assertGreaterEqual(r['minimumConductiveGapLowerBoundMm'],.1)
 def test_invalid_angles(self):
  with self.assertRaises(ValueError):m.make(math.nan,0)
  with self.assertRaises(ValueError):m.make(90,270)

if __name__=='__main__':unittest.main()
