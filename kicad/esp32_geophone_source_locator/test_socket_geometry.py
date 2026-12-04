import math,unittest,tempfile
from pathlib import Path
import cadquery as cq
from socket_geometry import tube,sweep_tube
class SocketTests(unittest.TestCase):
 def test_tube_volume_and_pin_clearance(self):
  a=cq.Vector(0,0,0);d=cq.Vector(0,0,1);s=tube(a,d,.09,.13,.2);pin=cq.Solid.makeCylinder(.08,.1,a,d)
  self.assertAlmostEqual(s.Volume(),math.pi*(.13**2-.09**2)*.2,8);self.assertAlmostEqual(s.distance(pin),.01,7)
 def test_sweep_contains_all_translations(self):
  a=cq.Vector(1,2,3);d=cq.Vector(1,2,3).normalized();s=tube(a,d,.09,.13,.2);en=sweep_tube(a,d,.09,.13,.2,.5)
  for t in (0,.025,.1,.25,.49,.5):self.assertLess(s.translate(d*t).cut(en).Volume(),1e-8)
 def test_sweep_detects_intermediate_obstacle(self):
  a=cq.Vector(0,0,0);d=cq.Vector(0,0,1);s=tube(a,d,.09,.13,.1);ob=cq.Solid.makeCylinder(.015,.02,cq.Vector(.11,0,.3),d)
  self.assertGreater(s.distance(ob),.1);self.assertGreater(s.translate(d*.5).distance(ob),.1);self.assertGreater(sweep_tube(a,d,.09,.13,.1,.5).intersect(ob).Volume(),1e-7)
 def test_invalid_parameters(self):
  with self.assertRaises(ValueError):tube(cq.Vector(),cq.Vector(0,0,1),.2,.1,1)
  with self.assertRaises(ValueError):sweep_tube(cq.Vector(),cq.Vector(0,0,1),.1,.2,1,-1)
if __name__=='__main__':unittest.main()
