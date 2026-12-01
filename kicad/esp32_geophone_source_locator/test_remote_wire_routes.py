import unittest
import generate_remote_wire_routes as g
import generate_remote_terminal_placement as p
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as c

class WireRoutesTests(unittest.TestCase):
    def test_drop_contact_is_continuous(self):
        parts=g.drop_parts()
        self.assertEqual(c.continuity({k:parts[k] for k in ('metal','copper')})['unionSolids'],1)
        self.assertEqual(h.overlap(parts['metal'],parts['insulation']),0)
        self.assertTrue(parts['boot'].isValid())
    def test_six_lanes(self):
        rows=[x for x in p.pin_manifest() if g.is_drop(x)]
        paths=[g.drop_path(x) for x in rows]
        self.assertEqual(len(paths),6)
        self.assertTrue(all(x['radius']==3 for x in paths))
        self.assertTrue(all(g.route_shape(x).isValid() for x in paths))
        self.assertFalse(g.pair_hits([(str(i),g.route_shape(x)) for i,x in enumerate(paths)]))
    def test_pin_identity(self):
        self.assertEqual(len(g.pin_keys()),36)
        self.assertEqual(len(set(g.pin_keys())),36)
    def test_no_shrunken_radius(self):
        with self.assertRaises(ValueError):g.drop_path(p.pin_manifest()[0],radius=2.9)
    def test_route_length_and_radius_fail_closed(self):
        q=g.drop_path(p.pin_manifest()[0]);q['lengthMm']+=.01
        with self.assertRaises(ValueError):g.route_shape(q)
        q=g.drop_path(p.pin_manifest()[0]);q['radius']=2.99
        with self.assertRaises(ValueError):g.route_shape(q)
        with self.assertRaises(ValueError):g.drop_path(p.pin_manifest()[0],radius=10.)
    def test_cap_motion_drop_candidate(self):
        pins=[x for x in p.pin_manifest() if x['ref']=='JX1'];_,cap,_=p.socket_housing(2,6,pins)
        for dz in (.1,.3,.5,1.,1.5,2.,3.):
            for s in g.drop_parts().values():self.assertLess(h.overlap(s,cap.translate((0,0,dz))),h.TOL)
    def test_auxiliary_access_from_v1_board(self):
        report=g.auxiliary_access()
        self.assertEqual([x['testPoint'] for x in report['pads']],['TP13','TP14','TP3'])
        self.assertEqual([x['linkPcbAttr'] for x in report['pads']],['smd dnp','smd dnp',None])
        self.assertTrue(all(not x['shortApproachSupportHits'] and x['longApproachCrossesCaseWall'] for x in report['pads']))
    def test_guide_clearance(self):
        guides=g.guide_parts()
        self.assertEqual(len(guides),2)
        self.assertFalse(g.pair_hits(guides))
        for pin in p.pin_manifest():
            if g.is_drop(pin):
                for _,shape in guides:
                    self.assertLess(h.overlap(g.route_shape(g.drop_path(pin)),shape),h.TOL)
    def test_complete_initial_configuration(self):
        solution=g.solve()
        self.assertEqual(len(solution['routes']),36)
        self.assertFalse(solution['unrouted'])
        screen=g.screen_final(solution)
        self.assertEqual(screen['routePairCount'],630)
        for k in ('routePairHits','staticHits','replacementTerminalHits','guidePairHits'):
            self.assertFalse(screen[k],k)
        interfaces=g.interface_screen(solution)
        self.assertEqual(interfaces['materialInterfaces'],72)
        self.assertFalse(interfaces['invalidInterfacesOrOwnHits'])
        self.assertGreaterEqual(interfaces['minimumJacketGapMm'],.1-1e-6)
    def test_negative_collision(self):
        q=g.route_shape(g.drop_path(p.pin_manifest()[0]))
        self.assertTrue(g.pair_hits([('a',q),('b',q)]))

if __name__=='__main__':unittest.main()
