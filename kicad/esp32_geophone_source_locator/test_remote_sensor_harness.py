import unittest
import cadquery as cq
import generate_remote_sensor_harness as m

class SensorHarnessTests(unittest.TestCase):
    def test_exact_terminal_index_contract(self):
        self.assertEqual(len(m.INDEX),14)
        self.assertEqual(set(m.INDEX.values()),set(range(12,26)))
        self.assertEqual(m.INDEX['JG1:1'],12)
        self.assertEqual(m.INDEX['JGE1:2'],25)

    def test_material_probe_discriminates_copper_and_insulation(self):
        copper=cq.Solid.makeCylinder(.16,1)
        insulation=cq.Solid.makeCylinder(.35,1).cut(copper).Solids()[0]
        pool=[insulation,copper]
        self.assertIs(m.select_at(pool,m.probe((0,0,0),(0,0,1),'copper')),copper)
        self.assertIs(m.select_at(pool,m.probe((0,0,0),(0,0,1),'insulation')),insulation)
        self.assertFalse(pool)

    def test_gap_rejects_crossing_and_containment(self):
        a=cq.Solid.makeBox(2,2,2)
        self.assertEqual(m.solid_gap(a,cq.Solid.makeBox(1,1,1,cq.Vector(.5,.5,.5))),0)
        self.assertEqual(m.solid_gap(a,cq.Solid.makeBox(2,2,2,cq.Vector(1,1,1))),0)
        self.assertAlmostEqual(m.solid_gap(a,cq.Solid.makeBox(1,1,1,cq.Vector(2.2,0,0))),.2)

    def test_reject_ambiguous_solid(self):
        s=cq.Solid.makeBox(1,1,1)
        with self.assertRaises(ValueError):m.select_at([s,s],cq.Vector(.5,.5,.5))

    def test_reject_missing_solid(self):
        s=cq.Solid.makeBox(1,1,1)
        with self.assertRaises(ValueError):m.select_at([s],cq.Vector(2,2,2))

if __name__=='__main__':unittest.main()
