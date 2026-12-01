import math
import unittest
import json
from pathlib import Path
import cadquery as cq
import audit_remote_sensor_endpoints as a
import generate_remote_sensor_approaches as g
import generate_remote_xiao_clamp as clamp
import search_remote_sensor_grid as grid


def fixture(name='terminal_positive'):
    return ("ISO-10303-21;\n/* Project-generated mechanical approximation */\n"
            "#1=CARTESIAN_POINT('',(3.5,-1.05,31.7));\n#2=CARTESIAN_POINT('',(6.5,1.05,33.3));\n"
            "#3=VERTEX_POINT('',#1);\n#4=VERTEX_POINT('',#2);\n"
            "#5=CLOSED_SHELL('',(#3,#4));\n#6=MANIFOLD_SOLID_BREP('"+name+"',#5);\n").encode()


class EndpointTests(unittest.TestCase):
    def test_vertex_traversal(self):
        s=a.extract_named_solids(fixture());self.assertEqual(a.bounds(s['terminal_positive']),[3.5,-1.05,31.7,6.5,1.05,33.3])
    def test_unsupported_and_missing(self):
        for data in (b'not a step',fixture()+b'CYLINDRICAL_SURFACE',fixture().replace(b'#4=VERTEX_POINT',b'#9=VERTEX_POINT')):
            with self.assertRaises((ValueError,KeyError)):a.extract_named_solids(data)
    def test_duplicate_name(self):
        with self.assertRaises(ValueError):a.extract_named_solids(fixture()+b"#7=MANIFOLD_SOLID_BREP('terminal_positive',#5);\n")
    def test_fourteen_mappings(self):
        x=g.endpoint_contract();self.assertEqual(sum(len(m['pads']) for m in x['modules']),14);self.assertEqual([m['solidCount'] for m in x['modules']],[71,258,7]);self.assertEqual(x['modules'][0]['pads'][0]['world'],[18.32,27.08,19.5]);self.assertEqual(x['modules'][1]['pads'][0]['world'],[21.68,-20,19.4]);self.assertEqual(x['modules'][2]['pads'][0]['world'],[5,0,35.3])
    def test_mirror_and_polarity_fail_closed(self):
        bmi,bmp,geo=g.pad_groups();bmp.pop('pad_ring_7')
        with self.assertRaises(ValueError):a.map_pads(a.SPECS[1],bmp)
        geo['terminal_positive'],geo['terminal_negative']=geo['terminal_negative'],geo['terminal_positive']
        with self.assertRaises(ValueError):a.map_pads(a.SPECS[2],geo)
    def test_bmp_mounting_holes_not_signals(self):
        b=g.endpoint_contract()['modules'][1];self.assertEqual({x['modelGroup'] for x in b['pads']},{f'pad_ring_{i}' for i in range(2,8)});self.assertTrue(all(p['radii']==[.42,.78] for p in b['pads']))


class GeometryTests(unittest.TestCase):
    def test_native_u_bend(self):
        shape,length,edges=g.make_candidate((0,0,0),(0,8,0),(-1,0,0),1.);self.assertTrue(shape.isValid());self.assertAlmostEqual(length,4+3*math.pi);self.assertEqual(sum(e.geomType()=='CIRCLE' for e in edges),2);self.assertTrue(all(abs(e.radius()-3)<1e-6 for e in edges if e.geomType()=='CIRCLE'))
    def test_reject_small_bend(self):
        with self.assertRaises(ValueError):g.make_candidate((0,0,0),(0,5,0),(-1,0,0),1.)
    def test_collision_detected(self):
        a=g.box((0,0,3,1,1,4));b=g.box((.5,.5,3.5,1.5,1.5,4.5));self.assertAlmostEqual(g.common(a,b),.125);self.assertEqual(g.first_hit(a,g.cached([('injected',b)])),'injected')
    def test_native_grid_path(self):
        segs=[{'kind':'line','a':[0,0,0],'b':[1,0,0],'d0':0,'d1':0},{'kind':'arc','a':[1,0,0],'b':[4,3,0],'d0':0,'d1':2}];(s,length),_=grid.build_segments(segs,[0,0,0],[1,0,0]);self.assertAlmostEqual(length,1+1.5*math.pi);self.assertTrue(s.isValid());segs[1]['b']=[3,3,0]
        with self.assertRaises(ValueError):grid.build_segments(segs,[0,0,0],[1,0,0])
    def test_clamp_geometry_and_free_compression(self):
        parts=clamp.clamp();self.assertEqual(len(parts),6);self.assertTrue(all(g.common(a,b)<g.TOL for i,(_,a) in enumerate(parts) for _,b in parts[i+1:]));wires=clamp.witnesses();self.assertTrue(all(g.common(s,w)<g.TOL for _,s in parts for _,w in wires));free=clamp.clamp(.33);self.assertTrue(all(sum(g.common(s,w) for _,s in free[:2])>.1 for _,w in wires));self.assertGreater(parts[-1][1].distance(parts[-2][1]),.29)

if __name__=='__main__':unittest.main()
