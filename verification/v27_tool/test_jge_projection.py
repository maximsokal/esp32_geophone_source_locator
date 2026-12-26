import unittest,json
from pathlib import Path
from jge_projection import segment_distance,bound
class ProjectionTests(unittest.TestCase):
 def test_crossing(self):self.assertEqual(segment_distance((0,0),(1,1),(1,0),(0,1)),0)
 def test_parallel(self):self.assertAlmostEqual(segment_distance((0,0),(3,0),(1,2),(2,2)),2)
 def test_disjoint_collinear(self):self.assertAlmostEqual(segment_distance((0,0),(1,0),(3,0),(5,0)),2)
 def test_fixture(self):
  p=Path(__file__).resolve().parent.parent.parent/'kicad/esp32_geophone_source_locator/Tools/contacts_fixture.json';rs=[r for r in json.loads(p.read_text())['routes'] if r[0].startswith('JGE1:')];self.assertAlmostEqual(bound(rs),.69491183211854,10)
 def test_invalid_prefix(self):
  r=['JGE1:1','U',[0,0,0],[8,0,10],[8,0,9],'','',[20,1,[0,0,1]]]
  with self.assertRaises(ValueError):bound([r,r])
if __name__=='__main__':unittest.main()
