import unittest,math
from remote_ring_kinematics import state,contract
class Kinematics(unittest.TestCase):
 def test_arc_length(self):
  for angle in (200,220):
   r=contract(angle,8,8,.16,.16);R=r['meanRadiusMm'];a=r['sides'][0]['opened']['angleRad']+math.radians(8)
   self.assertAlmostEqual(2*R*a,.815*math.radians(angle),12)
   self.assertAlmostEqual(r['sides'][0]['opened']['gap'],1.54,10)
 def test_symmetric_motion_not_parallel(self):
  r=contract(220,8,8,.2,.2);a,b=r['sides'];self.assertAlmostEqual(a['deltaLocalMm'][0],b['deltaLocalMm'][0]);self.assertAlmostEqual(a['deltaLocalMm'][1],-b['deltaLocalMm'][1]);self.assertNotEqual(a['rotationDeg'],0);self.assertAlmostEqual(a['rotationDeg'],-b['rotationDeg'])
 def test_asymmetric(self):
  r=contract(200,8,16,.2,.16);self.assertNotAlmostEqual(r['sides'][0]['tipTravelMm'],r['sides'][1]['tipTravelMm'])
 def test_bad_geometry(self):
  with self.assertRaises(ValueError):state(200,8,.16,.7)
if __name__=='__main__':unittest.main()
