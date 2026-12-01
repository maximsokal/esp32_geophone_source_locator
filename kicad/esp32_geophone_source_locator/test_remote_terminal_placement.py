import unittest
import generate_remote_terminal_placement as g
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as c

class PlacementTests(unittest.TestCase):
    def test_manifest_preserves_all_pins(self):
        pins=g.pin_manifest()
        self.assertEqual(len(pins),36)
        self.assertEqual(len({(p['ref'],p['pin']) for p in pins}),36)
        self.assertEqual([p['targetPin'] for p in pins if p['ref']=='JX1'],['1','2','3','4','5','6','12','13','14','17','18','26'])
        self.assertEqual(sum(p['side']!=0 for p in pins),22)
        self.assertEqual(pins[-1]['origin'],[5.08,19.5,25.1])

    def test_horizontal_materials(self):
        parts=g.side_termination()
        self.assertTrue(all(s.isValid() and len(s.Solids())==1 for s in parts.values()))
        self.assertGreater(c.continuity(parts)['interfaceAreaMm2'],0)
        self.assertEqual(h.overlap(parts['metal'],h.pin(.64)),0)
        self.assertLessEqual(parts['metal'].BoundingBox().zmax,7.6)
        self.assertTrue(all(h.overlap(parts[a],parts[b])<h.TOL for a,b in [('metal','copper'),('metal','insulation'),('copper','insulation')]))

    def test_actual_placement_count(self):
        pins,parts,housings=g.build_assembly()
        self.assertEqual(len(parts),108)
        self.assertEqual(len(housings),24)
        self.assertTrue(all(s.isValid() for _,s in parts+housings))

    def test_partition_retention_and_static_fit(self):
        report=g.housing_screen()
        self.assertEqual(len(report),6)
        self.assertTrue(all(not a['hits'] for a in report))
        self.assertTrue(all(a['minWallMm']>=.86 for a in report))
        self.assertTrue(all(a['axialStopOverlapMm']>0 for a in report))

    def test_all_material_pairs_and_hardware(self):
        pins,parts,housings=g.build_assembly()
        report=g.static_screen(parts,housings)
        self.assertEqual(report['interContactMaterialChecks'],5670)
        self.assertEqual(report['housingMaterialChecks'],2592)
        self.assertEqual(report['mountAndEnvelopeChecks'],132*79)
        self.assertFalse(report['interContactHits'] or report['housingMaterialHits'] or report['mountAndEnvelopeHits'])
        self.assertAlmostEqual(report['minMetalGapMm'],1.42)
        moved=[(n,s) for n,s in parts[:3]]+[(n,s.translate((0,-2.54,0))) for n,s in parts[6:9]]
        self.assertTrue(g.static_screen(moved,[])['interContactHits'])

    def test_actual_partition_witness_and_retention(self):
        reports=g.housing_screen()
        self.assertTrue(all(r['minStopCommonMm3']>0 and not r['sampledCapMotionHits'] for r in reports))
        self.assertEqual(sum(len(r['partitionWitnesses']) for r in reports),35)
        self.assertTrue(all(w['missingWitnessVolumeMm3']<h.TOL for r in reports for w in r['partitionWitnesses']))
        pins=[p for p in g.pin_manifest() if p['ref']=='JX1'];_,cap,_=g.socket_housing(2,6,pins)
        damaged=cap.cut(h.box(-.25,1.0,6.3,.25,1.5,7.5))
        self.assertTrue(any(w['missingWitnessVolumeMm3']>h.TOL for w in g.partition_screen(damaged,2,6)))

    def test_full_direction_screen(self):
        pins,parts,housings=g.build_assembly()
        report=g.route_screen(pins,parts,housings)
        self.assertEqual(sum(len(r['directions']) for r in report),144)
        self.assertEqual(sum(bool(r['clearDirections']) for r in report),30)
        self.assertEqual([(r['ref'],r['pin']) for r in report if not r['clearDirections']],[('JX1',i) for i in (1,3,5,7,9,11)])

    def test_side_bend_radius_unchanged(self):
        self.assertEqual(g.RADIUS,3.)
        self.assertTrue(g.bend(1,'up').isValid())
        self.assertTrue(g.bend(-1,'down').isValid())

    def test_reject_bad_direction(self):
        with self.assertRaises(ValueError):g.bend(0,'up')
        with self.assertRaises(ValueError):g.bend(1,'invalid')

if __name__=='__main__':unittest.main()
