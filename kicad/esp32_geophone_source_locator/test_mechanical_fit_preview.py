"""Static checks of separate mechanical-only preview; no KiCad render claim."""
import json
import re
import unittest
from pathlib import Path
from activate_vendor_models import spans
ROOT = Path(__file__).resolve().parent

class MechanicalFit(unittest.TestCase):
    def setUp(self):
        self.study = json.loads((ROOT / "mechanical_fit_contract.json").read_text(encoding="utf-8"))
        self.preview = (ROOT / self.study["previewFile"]).read_text(encoding="utf-8")
        self.fps = {}
        for a,b in spans(self.preview):
            node = self.preview[a:b]
            if node.startswith("(footprint "):
                ref = re.search(r'\(property "Reference" "([^"]+)"', node).group(1)
                self.assertNotIn(ref, self.fps)
                self.fps[ref] = node

    def test_preview_only_no_electrical_items(self):
        self.assertEqual(len(self.fps), 194)
        self.assertNotRegex(self.preview, r'\((?:pad|net|path)\s')
        self.assertTrue(all("board_only exclude_from_pos_files exclude_from_bom" in f for f in self.fps.values()))

    def test_battery_poses_and_interference(self):
        data = self.study["battery"]
        self.assertAlmostEqual(max(0,data["lengthMm"] - data["holderInnerLengthMm"]), data["endWallInterferenceMm"])
        self.assertEqual(data["endWallInterferenceMm"], 0)
        self.assertAlmostEqual(data["priorEndWallInterferenceMm"],0.95)
        self.assertAlmostEqual(data["holderInnerLengthMm"]-data["maxCellLengthMm"],0.7)
        for ref, pose in data["poses"].items():
            x,y = pose["positionMm"]
            self.assertIn(f"(at {x:g} {y:g} {pose['angle']})", self.fps[ref])
            self.assertIn("(offset (xyz 0 0 1.6))", self.fps[ref])

    def test_open_case_has_no_lid(self):
        case = self.study["remotes"]
        step = (ROOT / case["caseModel"]).read_text(encoding="utf-8")
        self.assertEqual(sorted(re.findall(r"MANIFOLD_SOLID_BREP\('([^']+)'", step)), sorted(case["solidNames"]))
        self.assertNotIn("MANIFOLD_SOLID_BREP('lid'", step)
        self.assertEqual(sum(k.startswith("CASE_REMOTE_") for k in self.fps), 4)

    def test_connector_findings_not_accepted_as_clearance(self):
        for item in self.study["connectorAccess"]:
            self.assertIn(item["clearanceStatus"], ("candidate_obstructed", "no_planar_component_obstruction_wall_opening_unverified"))
        self.assertTrue(self.study["blockers"])


from copy import deepcopy
from tempfile import TemporaryDirectory
from mechanical_clearance_audit import obstruction_list, validate_corridors, parse_footprints, validate_preview, remote_preview_inventory, main_preview_inventory


class ClearanceRegression(unittest.TestCase):
    def setUp(self):
        self.items = [dict(reference='J2',group='MAIN',positionMm=[5,10],envelopeMm=[0,10,10,20]),dict(reference='U303',group='MAIN',positionMm=[5,5],envelopeMm=[0,0,10,10]),dict(reference='R9',group='REMOTE_1',positionMm=[25,5],envelopeMm=[24,4,26,6]),dict(reference='J6',group='REMOTE_1',positionMm=[25,10],envelopeMm=[20,10,30,20])]
        self.access = [dict(ref='J2',scope='MAIN',boundsMm=[0,0,10,10],intersectsFootprintEnvelopes=['U303'],clearanceStatus='candidate_obstructed'),dict(ref='J6',scope='REMOTE_1',boundsMm=[20,-5,30,0],intersectsFootprintEnvelopes=[],clearanceStatus='no_planar_component_obstruction_wall_opening_unverified')]

    def test_baseline(self):
        validate_corridors(self.items,self.access)

    def test_four_stale_data_mutations(self):
        for kind in ('clear', 'move_remote', 'move_corridor', 'move_sd'):
            with self.subTest(kind=kind):
                items,access=deepcopy(self.items),deepcopy(self.access)
                if kind=='clear': access[0]['intersectsFootprintEnvelopes']=[]
                elif kind=='move_remote': items[2]['envelopeMm']=[24,-4,26,-2]
                elif kind=='move_corridor': access[0]['boundsMm']=[40,40,50,50]
                else: items[1]['envelopeMm']=[40,40,50,50]
                with self.assertRaisesRegex(ValueError,'obstruction mismatch'):
                    validate_corridors(items,access)

    def test_invalid_rectangles(self):
        for rect in ([10,0,0,10],[0,0,0,10],[0,0,float('nan'),10]):
            with self.subTest(rect=rect), self.assertRaises(ValueError):
                obstruction_list(self.items,dict(self.access[0],boundsMm=rect))

    def test_duplicate_status_and_unknown_owner(self):
        for patch in ({'intersectsFootprintEnvelopes':['U303','U303']},{'clearanceStatus':'physical_pass'},{'ref':'missing'}):
            with self.subTest(patch=patch), self.assertRaises(ValueError):
                validate_corridors(self.items,[dict(self.access[0],**patch)])

    def test_touching_boundary_is_not_positive_area(self):
        self.assertEqual(obstruction_list(self.items,dict(self.access[0],boundsMm=[10,0,20,10])),[])

    def test_parse_duplicate_and_nonfinite_transform(self):
        for node in (self.node('J2')+self.node('J2'), self.node('J2',offset='0 0 nan')):
            with self.subTest(node=node), self.assertRaises(ValueError):
                parse_footprints('(kicad_pcb '+node+')')

    @staticmethod
    def node(ref,xy='5 10',offset='0 0 0',rotation='0 0 0',path='part.step'):
        return f'(footprint "test" (at {xy}) (property "Reference" "{ref}") (model "${{KIPRJMOD}}/{path}" (offset (xyz {offset})) (scale (xyz 1 1 1)) (rotate (xyz {rotation}))))'

    def test_preview_mutations(self):
        with TemporaryDirectory() as td:
            root=Path(td)
            (root/'part.step').write_text('ISO-10303-21;\nMANIFOLD_SOLID_BREP(\nEND-ISO-10303-21;')
            seed=parse_footprints('(kicad_pcb '+self.node('J2')+')')
            inventory=[self.items[0]]
            def run(node):
                return validate_preview(root,inventory,seed,parse_footprints('(kicad_pcb '+node+')'),{}, {}, {})
            run(self.node('J2'))
            for node in (self.node('J2')+self.node('EXTRA'),self.node('J2',xy='5.1 10'),self.node('J2',offset='0 0 1'),self.node('J2',rotation='0 0 90'),self.node('J2',path='missing.step'),self.node('J2',path='../part.step')):
                with self.subTest(node=node), self.assertRaises(ValueError):
                    run(node)


class RepositoryClearance(unittest.TestCase):
    def setUp(self):
        self.inventory = json.loads((ROOT / 'pcb_assembly_inventory.json').read_text(encoding='utf-8'))
        self.study = json.loads((ROOT / 'mechanical_fit_contract.json').read_text(encoding='utf-8'))

    def test_recomputed_connector_obstructions(self):
        access = self.study['connectorAccess']
        self.assertEqual({x.get('id', x['ref']) for x in access}, {'J6','J2006','J3006','J4006','J2','U303','U308','U22_UART','U22_NATIVE','J101_USB'})
        self.assertEqual(len(access), 10)
        items, _ = remote_preview_inventory(self.inventory['components'], self.study['remotes'])
        items, _ = main_preview_inventory(items, self.study['main'], self.study['battery'])
        validate_corridors(items, access)

    def test_all_preview_model_transforms(self):
        items = self.inventory['components']
        seed = parse_footprints((ROOT / 'esp32_geophone_source_locator.kicad_pcb').read_text(encoding='utf-8'))
        preview = parse_footprints((ROOT / self.study['previewFile']).read_text(encoding='utf-8'))
        batteries = self.study['battery']['poses']
        offsets = dict(self.study['panel']['modelOffsetsMm'])
        remote = self.study['remotes']
        offsets.update({x['reference']: remote['assumedFloorMm'] + (0 if x['reference'].startswith('GEO') else remote['electronicsLiftMm']) for x in items if x['group'].startswith('REMOTE_')})
        for pair in remote['geophoneResistor']['pairs']:
            offsets[pair['resistorRef']] = remote['geophoneResistor']['modelOffsetZMm']
        _, positions = remote_preview_inventory(items, remote)
        _, main_positions = main_preview_inventory(items, self.study['main'], self.study['battery'])
        positions.update(main_positions)
        offsets.update({r:p['z'] for r,p in batteries.items()})
        cases = {}
        for group, data in self.inventory['layout']['mechanicalStudy']['remotes'].items():
            x1,y1,x2,y2 = data['outerBoundsMm']
            cases['CASE_'+group] = (((x1+x2)/2,(y1+y2)/2,0), ((self.study['remotes']['caseModel'],(0,0,0),(1,1,1),(0,0,0)),))
        panel = self.study['panel']
        cases[panel['plateRef']] = ((*panel['platePositionMm'],0), ((panel['plateModel'],(0,0,0),(1,1,1),(0,0,0)),))
        mount = panel['mounting']
        cases[mount['ref']] = ((*mount['positionMm'],0), ((mount['model'],(0,0,0),(1,1,1),(0,0,0)),))
        supports = self.study['main']['supports']
        cases[supports['ref']] = ((*supports['positionMm'],0), ((supports['model'],(0,0,0),(1,1,1),(0,0,0)),))
        aux = self.study['main']['auxiliarySupports']
        cases[aux['ref']] = ((*aux['positionMm'],0), ((aux['model'],(0,0,0),(1,1,1),(0,0,0)),))
        remote_support = self.study['remotes']['supports']
        for i in range(1,5):
            at = cases[f'CASE_REMOTE_{i}'][0]
            cases[f'SUPPORTS_REMOTE_{i}'] = (at, ((remote_support['model'],(0,0,0),(1,1,1),(0,0,0)),))
        base = self.study['main']['base']
        cases[base['ref']] = ((*base['positionMm'],0), ((base['model'],(0,0,0),(1,1,1),(0,0,0)),))
        walls = self.study['main']['walls']
        cases[walls['ref']] = ((*walls['positionMm'],0), ((walls['model'],(0,0,0),(1,1,1),(0,0,0)),))
        for retain in self.study['main']['retention'].values():
            cases[retain['ref']] = ((*retain['positionMm'],0), ((retain['model'],(0,0,0),(1,1,1),(0,0,0)),))
        for key in ('guard','heatsink','feet'):
            entry = self.study['main']['ld1117Protection'][key]
            cases[entry['ref']] = ((*entry['positionMm'],0), ((entry['model'],(0,0,0),(1,1,1),(0,0,0)),))
        lid = remote['lid']
        for i in range(1,5):
            cases[lid['refPrefix']+str(i)] = (cases[f'CASE_REMOTE_{i}'][0], ((lid['model'],(0,0,0),(1,1,1),(0,0,0)),))
            guides = lid['lightguides']
            cases[guides['refPrefix']+str(i)] = (cases[f'CASE_REMOTE_{i}'][0], ((guides['model'],(0,0,0),(1,1,1),(0,0,0)),))
        validate_preview(ROOT, items, seed, preview, batteries, offsets, cases, positions)


    def test_remote_repacked_envelopes_and_opening(self):
        remote = self.study['remotes']
        items, positions = remote_preview_inventory(self.inventory['components'], remote)
        self.assertEqual(len(positions), 80)
        self.assertEqual(positions['J6'], [113.0, 279.015])
        self.assertEqual(positions['J2006'], [278.0, 279.015])
        self.assertNotIn('GEO1', positions)
        self.assertEqual(remote['electronicsLiftMm'], 4)
        for group, data in self.inventory['layout']['mechanicalStudy']['remotes'].items():
            components = [i for i in items if i['group'] == group]
            self.assertEqual(len(components), 29)
            x1,y1,x2,y2 = data['innerBoundsMm']
            for i,a in enumerate(components):
                ax,ay,bx,by = a['envelopeMm']
                self.assertGreaterEqual(ax, x1-1e-4)
                self.assertGreaterEqual(ay, y1-1e-4)
                self.assertLessEqual(bx, x2+1e-4)
                self.assertLessEqual(by, y2+1e-4)
                for b in components[i+1:]:
                    pair = {a['reference'], b['reference']}
                    if any(pair == {x['resistorRef'], x['geophoneRef']} for x in remote['geophoneResistor']['pairs']):
                        continue
                    cx,cy,dx,dy = b['envelopeMm']
                    self.assertGreaterEqual(max(cx-bx,ax-dx,cy-by,ay-dy), 1.5-1e-4, (a['reference'],b['reference']))
        opening = remote['opening']
        x1,y1,x2,y2 = opening['modelLocalBoundsMm']
        self.assertEqual((x2-x1,y2-y1), (20,2))
        self.assertEqual(38-x2, 2.5)
        self.assertEqual(opening['pcbLocalBoundsMm'], [15.5,-27,35.5,-25])
        recipe = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))[Path(remote['caseModel']).stem]
        z1,z2 = opening['zRangeMm']
        for part in recipe['parts']:
            xs,ys = zip(*part['poly'])
            overlap = min(max(xs),x2)-max(min(xs),x1)>1e-6 and min(max(ys),y2)-max(min(ys),y1)>1e-6 and min(part['z']+part['h'],z2)-max(part['z'],z1)>1e-6
            self.assertFalse(overlap, part['name'])

    def test_remote_rejects_unknown_delta(self):
        remote = deepcopy(self.study['remotes'])
        remote['positionDeltasMm']['UNKNOWN1'] = [1,0]
        with self.assertRaises(ValueError):
            remote_preview_inventory(self.inventory['components'], remote)


    def test_main_perimeter_and_battery_envelopes(self):
        study = self.study['main']
        items, positions = main_preview_inventory(self.inventory['components'], study, self.study['battery'])
        self.assertEqual(len(positions), 40)
        self.assertEqual(positions['J2'], [281.875,31.635])
        self.assertEqual(positions['U308'], [58.5,211])
        self.assertEqual(positions['U22'], [121.5,166.0131])
        self.assertEqual(positions['J101'], [177.5,207.5])
        self.assertEqual(positions['U303'], [302,86.5])
        main = [i for i in items if i['group']=='MAIN']
        modules = [i for i in main if i['reference'] not in ('BT1','BT2')]
        batteries = [i for i in main if i['reference'] in ('BT1','BT2')]
        self.assertEqual(len(modules), 49)
        def gap(a,b):
            ax,ay,bx,by=a['envelopeMm']
            cx,cy,dx,dy=b['envelopeMm']
            return max(cx-bx,ax-dx,cy-by,ay-dy)
        x1,y1,x2,y2=study['studyBoundsMm']
        for a in main:
            ax,ay,bx,by=a['envelopeMm']
            self.assertGreaterEqual(ax,x1+3-1e-4)
            self.assertGreaterEqual(ay,y1+3-1e-4)
            self.assertLessEqual(bx,x2-3+1e-4)
            self.assertLessEqual(by,y2-3+1e-4)
        for i,a in enumerate(modules):
            for b in modules[i+1:]:
                self.assertGreaterEqual(gap(a,b),3-1e-4,(a['reference'],b['reference']))
        for cell in batteries:
            for module in modules:
                if module['reference'] != 'U308':
                    self.assertGreaterEqual(gap(cell,module),-1e-4)
        self.assertAlmostEqual(gap(*batteries),1.85)
        self.assertIn('U303',study['finalA1']['excludeAfterIssue51Gates'])

    def test_main_rejects_battery_drift_and_unknown_override(self):
        study=deepcopy(self.study['main'])
        battery=deepcopy(self.study['battery'])
        battery['poses']['BT1']['positionMm'][0]+=1
        with self.assertRaisesRegex(ValueError,'battery pose mismatch'):
            main_preview_inventory(self.inventory['components'],study,battery)
        study['positionsMm']['UNKNOWN']=[0,0]
        with self.assertRaisesRegex(ValueError,'MAIN layout reference mismatch'):
            main_preview_inventory(self.inventory['components'],study,self.study['battery'])

    def test_distinct_access_ids_for_shared_owner(self):
        items=[dict(reference='U22',group='MAIN',envelopeMm=[0,0,10,10])]
        a=dict(ref='U22',scope='MAIN',boundsMm=[0,10,5,20],intersectsFootprintEnvelopes=[],clearanceStatus='no_planar_component_obstruction_wall_opening_unverified')
        validate_corridors(items,[dict(a,id='UART'),dict(a,id='NATIVE',boundsMm=[5,10,10,20])])
        with self.assertRaises(ValueError):
            validate_corridors(items,[dict(a,id='UART'),dict(a,id='UART')])


    def test_candidate_panel_aperture_area_and_height_stack(self):
        p = self.study['panel']
        recipe = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))[Path(p['plateModel']).stem]
        def area(poly):
            return abs(sum(a[0]*b[1]-b[0]*a[1] for a,b in zip(poly,poly[1:]+poly[:1])))/2
        self.assertEqual(len(p['apertures']),10)
        self.assertEqual(p['outsideZMm']-p['insideZMm'],2)
        self.assertAlmostEqual(sum(area(x['poly']) for x in recipe['parts']),p['expectedAreaMm2'],places=2)
        for part in recipe['parts']:
            self.assertEqual((part['z'],part['h']),(18.5,2))
        offsets=p['modelOffsetsMm']
        self.assertAlmostEqual(p['insideZMm']-(12.78+offsets['U24']),0.5)
        self.assertAlmostEqual(16+offsets['U306']-p['outsideZMm'],2)
        self.assertAlmostEqual(16+offsets['SW13'],p['outsideZMm'])
        self.assertGreaterEqual(p['insideZMm'],2+offsets['SW13'])
        for ref in ('D201','D202','D203'):
            self.assertAlmostEqual(11.6+offsets[ref]-p['outsideZMm'],3.6)
            self.assertLess(4+offsets[ref],p['insideZMm'])
        self.assertTrue(p['candidateFit']['unverified'])


    def test_panel_mount_boss_geometry_and_board_clearance(self):
        import math
        p = self.study['panel']
        mount = p['mounting']
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        recipe = recipes[Path(mount['model']).stem]
        self.assertEqual(len(mount['points']), 8)
        self.assertEqual(len(recipe['parts']), 96)
        self.assertEqual(mount['positionMm'], p['platePositionMm'])
        self.assertEqual(mount['outerRadiusMm'], 2.5)
        self.assertEqual(mount['pilotMinRadiusMm'], 1.05)
        self.assertEqual(mount['sectorCount'], 12)
        self.assertEqual(len({tuple(a['centerMm']) for a in mount['points']}), 8)
        expected_centers = {(a['ref'],tuple(a['centerMm'])) for a in p['features'] if a['kind']=='mounting_center_reference_only'}
        self.assertEqual({(a['ref'],tuple(a['centerMm'])) for a in mount['points']},expected_centers)

        def polygon_distance(point, poly):
            inside, minimum = False, math.inf
            x,y = point
            for (ax,ay),(bx,by) in zip(poly,poly[1:]+poly[:1]):
                dx,dy=bx-ax,by-ay
                length=dx*dx+dy*dy
                t=max(0,min(1,((x-ax)*dx+(y-ay)*dy)/length)) if length else 0
                minimum=min(minimum,math.hypot(x-ax-t*dx,y-ay-t*dy))
                if (ay>y)!=(by>y) and x<(bx-ax)*(y-ay)/(by-ay)+ax:
                    inside=not inside
            return 0 if inside else minimum

        for i,m in enumerate(mount['points'],1):
            owner=m['ref']
            model=recipes['ILI9341_28_candidate' if owner=='U24' else 'KS0466_Keypad']
            origin=(51.5,76) if owner=='U24' else (51.5,141.5)
            x,y=m['centerMm']
            local=(x-origin[0],origin[1]-y)
            self.assertEqual(tuple(m['localModelCenterMm']),local)
            z=p['modelOffsetsMm'][owner]
            top=z+(9.98 if owner=='U24' else 1.6)
            self.assertAlmostEqual(m['seatZMm'],top)
            self.assertAlmostEqual(m['heightMm'],3.3 if owner=='U24' else 10.4)
            self.assertAlmostEqual(m['seatZMm']+m['heightMm'],p['insideZMm'])
            for lo,hi,radius in ((top,p['insideZMm'],mount['outerRadiusMm']),
                                 (top-1.6,top,mount['shankReservationRadiusMm']),
                                 (top-1.6-mount['headReservationHeightMm'],top-1.6,mount['headReservationRadiusMm'])):
                for part in model['parts']:
                    if min(hi,z+part['z']+part['h'])-max(lo,z+part['z'])>1e-6:
                        self.assertGreaterEqual(polygon_distance(local,part['poly'])-radius,0.2-1e-6,(owner,part['name']))
            for aperture in p['apertures']:
                self.assertGreaterEqual(polygon_distance((x,y),aperture['poly'])-mount['outerRadiusMm'],0.2)
            sectors=[a for a in recipe['parts'] if a['name'].startswith(f'mount_{i}_sector_')]
            self.assertEqual(len(sectors),12)
            cx,cy=x-mount['positionMm'][0],mount['positionMm'][1]-y
            for part in sectors:
                self.assertAlmostEqual(part['z'],m['seatZMm'])
                self.assertAlmostEqual(part['h'],m['heightMm'])
                self.assertAlmostEqual(polygon_distance((cx,cy),part['poly']),1.05,places=6)
                self.assertTrue(all(math.hypot(px-cx,py-cy)<=2.5+1e-6 for px,py in part['poly']))


    def test_main_supports_are_separate_and_clear_service_corridors(self):
        support = self.study['main']['supports']
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        recipe = recipes[Path(support['model']).stem]
        points = support['points']
        self.assertEqual(len(points),52)
        self.assertEqual(sum(p['kind']=='underside_support_pad' for p in points),46)
        self.assertEqual(len(recipe['parts']),118)
        self.assertEqual(len({tuple(p['centerMm']) for p in points}),52)
        self.assertEqual(support['baseZMm'],-4)
        self.assertEqual(set(p['ref'] for p in points),{'U22','J101','U5','U6','U9','U12','U15','U308','U21','U19','U302','U305','U304','U303'})
        ox,oy=support['positionMm']
        for index,p in enumerate(points,1):
            model=recipes[p['model']]
            seat=min(part['z'] for part in model['parts'] if part['name'].startswith('PCB'))
            self.assertEqual(p['seatZMm'],seat)
            solids=[part for part in recipe['parts'] if part['name'].startswith(f'support_{index}_')]
            self.assertEqual(len(solids),1 if p['kind']=='underside_support_pad' else 12)
            for part in solids:
                self.assertAlmostEqual(part['z'],support['baseZMm'])
                self.assertAlmostEqual(part['z']+part['h'],seat)
                xs,ys=zip(*[(ox+x,oy-y) for x,y in part['poly']])
                for a in self.study['connectorAccess']:
                    if a['scope']!='MAIN':
                        continue
                    x1,y1,x2,y2=a['boundsMm']
                    self.assertFalse(min(max(xs),x2)-max(min(xs),x1)>1e-6 and min(max(ys),y2)-max(min(ys),y1)>1e-6,(p['ref'],a.get('id',a['ref'])))
            if p['ref']=='J101':
                x,y=p['localCenterMm']
                half=p['halfWidthMm']
                x1,y1,x2,y2=support['pb2MicroSdLocalReserveMm']
                self.assertFalse(x-half<x2 and x+half>x1 and y-half<y2 and y+half>y1)
            if p['kind']=='blind_pilot_boss':
                self.assertGreaterEqual(p['shankGapMm'],0.2)
                self.assertGreaterEqual(p['headGapMm'],0.2)
        self.assertIn('J2',support['deferredRefs'])
        self.assertIn('U307',support['deferredRefs'])


    def test_auxiliary_supports_and_remote_guides(self):
        import math
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        main = self.study['main']['auxiliarySupports']
        remote = self.study['remotes']['supports']
        self.assertEqual(len(main['points']),8)
        self.assertEqual(len(remote['points']),14)
        self.assertEqual({p['ref'] for p in main['points']},{'U307','J2'})
        self.assertEqual({p['ref'] for p in remote['points']},{'U301','J6','U18','U120'})
        for study,n,base,seat in ((main,8,-4,0),(remote,14,2,6)):
            recipe=recipes[Path(study['model']).stem]
            pads=[p for p in recipe['parts'] if p['name'].startswith('support_')]
            self.assertEqual(len(pads),n)
            for part in pads:
                self.assertEqual(part['z'],base)
                self.assertEqual(part['z']+part['h'],seat)
        guide=remote['guide']
        self.assertEqual(guide['owner'],'GEO1')
        self.assertEqual(guide['baseZMm'],self.study['remotes']['assumedFloorMm'])
        self.assertGreaterEqual(guide['minimumRadialGapMm'],0.25)
        self.assertAlmostEqual(guide['minimumRadialGapMm'],guide['innerRadiusMm']*math.cos(math.radians(guide['halfAngleDeg']))-12.7,places=7)
        recipe=recipes[Path(remote['model']).stem]
        guides=[p for p in recipe['parts'] if p['name'].startswith('guide_')]
        self.assertEqual(len(guides),4)
        cx,cy=guide['localCenterMm']
        for part in guides:
            self.assertEqual((part['z'],part['h']),(2,5))
            self.assertTrue(all(math.hypot(x-cx,y-cy)>=13.1-1e-6 for x,y in part['poly']))
        self.assertIn('noncontact',guide['status'])


    def test_geophone_resistor_is_existing_part_on_top(self):
        remote = self.study['remotes']
        resistor = remote['geophoneResistor']
        self.assertEqual(resistor['valueOhm'],270)
        self.assertEqual(resistor['canonicalRef'],'R14')
        self.assertEqual(len(resistor['pairs']),4)
        items, positions = remote_preview_inventory(self.inventory['components'],remote)
        by_ref = {i['reference']:i for i in items}
        preview = parse_footprints((ROOT/self.study['previewFile']).read_text(encoding='utf-8'))
        self.assertEqual({x['resistorRef'] for x in resistor['pairs']},{'R14','R2014','R3014','R4014'})
        self.assertEqual({x['geophoneRef'] for x in resistor['pairs']},{'GEO1','GEO2001','GEO3001','GEO4001'})
        for pair in resistor['pairs']:
            r,g = pair['resistorRef'],pair['geophoneRef']
            self.assertEqual(by_ref[r]['group'],by_ref[g]['group'])
            self.assertEqual(by_ref[r]['value'],'270')
            self.assertEqual(positions[r],pair['positionMm'])
            self.assertAlmostEqual(preview[r][0][0]+resistor['leadPitchMm']/2,preview[g][0][0])
            self.assertAlmostEqual(preview[r][0][1],preview[g][0][1])
            self.assertEqual(preview[r][1][0][0],resistor['model'])
            self.assertAlmostEqual(preview[r][1][0][1][2],resistor['modelOffsetZMm'])
            self.assertEqual(preview[g][1][0][1][2],2)
            ax,ay,bx,by = by_ref[r]['envelopeMm']
            x1,y1,x2,y2 = by_ref[g]['envelopeMm']
            self.assertTrue(x1<=ax<=bx<=x2 and y1<=ay<=by<=y2)
        z = resistor['modelOffsetZMm']
        self.assertAlmostEqual(z+resistor['modelTopZMm'],40.6)
        self.assertAlmostEqual(remote['assumedLidBottomZMm']-z-resistor['modelTopZMm'],3.4)
        self.assertAlmostEqual(resistor['terminalTopZMm']-(z+resistor['modelLeadBottomZMm']),0.2)
        self.assertGreaterEqual(z+resistor['modelLeadBottomZMm'],resistor['terminalBottomZMm'])
        self.assertGreaterEqual(resistor['leadPitchMm']/2-resistor['leadRadiusMm'],resistor['terminalAbsXRangeMm'][0])
        self.assertLessEqual(resistor['leadPitchMm']/2+resistor['leadRadiusMm'],resistor['terminalAbsXRangeMm'][1])
        self.assertIn('unverified',resistor['status'])


    def test_main_base_supports_and_service_cutouts(self):
        base=self.study['main']['base']
        recipes=json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        parts=recipes[Path(base['model']).stem]['parts']
        self.assertEqual((base['bottomZMm'],base['topZMm']),(-6,-4))
        self.assertEqual(len(base['cutouts']),2)
        self.assertEqual({c['id'] for c in base['cutouts']},{'PB2_microSD_service_notch','U4_TO220_lead_relief'})
        ox,oy=base['positionMm']
        def bounds(poly):
            x,y=zip(*poly)
            return min(x),min(y),max(x),max(y)
        def overlaps(a,b):
            return min(a[2],b[2])-max(a[0],b[0])>1e-6 and min(a[3],b[3])-max(a[1],b[1])>1e-6
        boxes=[bounds([(ox+x,oy-y) for x,y in p['poly']]) for p in parts]
        area=sum((b[2]-b[0])*(b[3]-b[1]) for b in boxes)
        self.assertAlmostEqual(area,base['expectedAreaMm2'],places=5)
        for i,b in enumerate(boxes):
            self.assertFalse(any(overlaps(b,c['boundsMm']) for c in base['cutouts']))
            self.assertFalse(any(overlaps(b,c) for c in boxes[i+1:]))
        supports=self.study['main']['supports']['points']+self.study['main']['auxiliarySupports']['points']
        self.assertEqual(len(supports),base['supportCount'])
        for support in supports:
            x,y=support['centerMm']
            half=support.get('halfWidthMm',support.get('outerRadiusMm'))
            b=(x-half,y-half,x+half,y+half)
            self.assertFalse(any(overlaps(b,c['boundsMm']) for c in base['cutouts']))
            self.assertEqual(support['baseZMm'],base['topZMm'])
        self.assertGreaterEqual(base['minOtherModelLowerZReserveMm'],1)

    def test_lid_rim_contact_avoids_top_soldered_resistor(self):
        import math
        remote=self.study['remotes']
        lid=remote['lid']
        recipes=json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        parts=recipes[Path(lid['model']).stem]['parts']
        self.assertEqual(len(parts), lid['attachments']['platePartCount']+4)
        self.assertEqual((lid['insideZMm'],lid['outsideZMm']),(44,46))
        self.assertAlmostEqual(lid['nominalRimSeatZMm'],33)
        self.assertAlmostEqual(lid['nominalRimSeatZMm']+lid['padPlaceholderThicknessMm']+lid['postHeightMm'],44)
        self.assertAlmostEqual(lid['nominalResistorToLidGapMm'],remote['geophoneResistor']['nominalAssemblyToLidGapMm'])
        self.assertAlmostEqual(lid['minimumInsulatorRadialGapMm'],12*math.cos(math.radians(12))-11.4,places=6)
        self.assertGreater(lid['minimumInsulatorRadialGapMm'],0.3)
        cx,cy=remote['supports']['guide']['localCenterMm']
        for sector in lid['sectors']:
            points=[(x-cx,y-cy) for x,y in sector['poly']]
            self.assertTrue(all(12-1e-6<=math.hypot(x,y)<=12.5+1e-6 for x,y in points))
            self.assertTrue(all(abs(y)>5 for x,y in points))
            self.assertEqual(next(p for p in parts if p['name']==f"rim_pad_{sector['angleDeg']}")['z'],33)
        self.assertIn('no measured preload',lid['status'])


    def test_main_wall_service_slots_and_base_contact(self):
        main = self.study['main']
        walls, base = main['walls'], main['base']
        self.assertEqual(walls['bottomZMm'], base['topZMm'])
        self.assertEqual(walls['topZMm'], self.study['panel']['insideZMm'])
        self.assertEqual(len(walls['sections']), 9)
        self.assertEqual(len(walls['openings']), 5)
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        parts = recipes[Path(walls['model']).stem]['parts']
        self.assertEqual(len(parts), len(walls['sections']))
        ox, oy = walls['positionMm']
        def area(b):
            return max(0, b[2]-b[0])*max(0, b[3]-b[1])
        def intersection(a,b):
            return [max(a[0],b[0]),max(a[1],b[1]),min(a[2],b[2]),min(a[3],b[3])]
        items, _ = main_preview_inventory(self.inventory['components'], main, self.study['battery'])
        items = [i['envelopeMm'] for i in items if i['group']=='MAIN']
        self.assertEqual(len(items), walls['screenedMainComponents'])
        reserves = [a['boundsMm'] for a in self.study['connectorAccess'] if a['scope']=='MAIN']
        reserves += [c['boundsMm'] for c in base['cutouts']]
        supports = main['supports']['points'] + main['auxiliarySupports']['points']
        self.assertEqual(len(supports), walls['screenedSupports'])
        for s in supports:
            x,y = s['centerMm']
            h = s.get('halfWidthMm', s.get('outerRadiusMm'))
            reserves.append([x-h,y-h,x+h,y+h])
        def validate(rectangles):
            for i,b in enumerate(rectangles):
                self.assertAlmostEqual(area(intersection(b,base['boundsMm'])),area(b))
                self.assertTrue(all(area(intersection(b,r)) < 1e-6 for r in reserves + items + rectangles[i+1:]))
        boxes = [s['boundsMm'] for s in walls['sections']]
        validate(boxes)
        for section, part in zip(walls['sections'],parts):
            self.assertEqual(section['name'],part['name'])
            x,y = zip(*[(ox+x,oy-y) for x,y in part['poly']])
            for actual,expected in zip([min(x),min(y),max(x),max(y)], section['boundsMm']):
                self.assertAlmostEqual(actual,expected)
            self.assertEqual(part['z'],walls['bottomZMm'])
            self.assertEqual(part['z']+part['h'],walls['topZMm'])
        self.assertAlmostEqual(sum(map(area,boxes)),walls['expectedAreaMm2'])
        x1,y1,x2,y2 = base['boundsMm']
        t = walls['thicknessMm']
        self.assertAlmostEqual(sum(map(area,boxes))+sum(area(o['boundsMm']) for o in walls['openings']),2*t*(x2-x1+y2-y1-2*t))
        blocked = [b[:] for b in boxes]
        blocked[0][2] += 1
        with self.assertRaises(AssertionError):
            validate(blocked)

    def test_remote_lid_fasteners_and_lightguide_apertures(self):
        remote = self.study['remotes']
        lid = remote['lid']
        attachment, guides = lid['attachments'], lid['lightguides']
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        parts = recipes[Path(lid['model']).stem]['parts']
        case_parts = recipes[Path(remote['caseModel']).stem]['parts']
        guide_parts = recipes[Path(guides['model']).stem]['parts']
        self.assertEqual(len(attachment['mounts']),4)
        self.assertEqual(len(guides['leds']),4)
        self.assertEqual(len(attachment['apertures']),8)
        self.assertEqual(len(guide_parts),12)
        def bounds(part):
            x,y = zip(*part['poly'])
            return [min(x),min(y),max(x),max(y)]
        def area(b):
            return max(0,b[2]-b[0])*max(0,b[3]-b[1])
        def overlap(a,b):
            return area([max(a[0],b[0]),max(a[1],b[1]),min(a[2],b[2]),min(a[3],b[3])])
        holes = [h['boundsMm'] for h in attachment['apertures']]
        plates = [bounds(p) for p in parts if p['name'].startswith('lid_plate_')]
        self.assertEqual(len(plates),attachment['platePartCount'])
        def validate_plate(rectangles):
            for i,b in enumerate(rectangles):
                self.assertTrue(all(overlap(b,r)<1e-6 for r in holes+rectangles[i+1:]))
            self.assertAlmostEqual(sum(map(area,rectangles))+sum(map(area,holes)),80*54)
        validate_plate(plates)
        with self.assertRaises(AssertionError):
            validate_plate(plates+[holes[0]])
        self.assertAlmostEqual(guides['guideBottomZMm']-guides['ledTopZMm'],0.5)
        self.assertEqual(guides['guideTopZMm'],lid['outsideZMm'])
        self.assertGreaterEqual(attachment['minProjectedComponentVerticalGapMm'],2.7-1e-6)
        for m in attachment['mounts']:
            solids = [p for p in case_parts if p['name'].startswith('lid_lug_'+m['id']+'_')]
            self.assertEqual(len(solids),5)
            for p in solids:
                if p['z'] >= m['pilotBottomZMm']:
                    self.assertLess(overlap(bounds(p),m['pilotBoundsMm']),1e-6)
                self.assertLessEqual(p['z']+p['h'],lid['insideZMm'])
        items,_ = remote_preview_inventory(self.inventory['components'],remote)
        for group,data in self.inventory['layout']['mechanicalStudy']['remotes'].items():
            x1,y1,x2,y2 = data['outerBoundsMm']
            ox,oy = (x1+x2)/2,(y1+y2)/2
            index = int(group.split('_')[1])
            for led in guides['leds']:
                ref = led['ref'] if index==1 else 'D'+str(index*1000+int(led['ref'][1:]))
                owner = next(i for i in items if i['reference']==ref)
                x,y = owner['positionMm']
                self.assertAlmostEqual(x-ox+guides['axisOffsetMm'][0],led['centerModelMm'][0],places=4)
                self.assertAlmostEqual(oy-y,led['centerModelMm'][1],places=4)
                for i in items:
                    if i['group']!=group or i['reference']==ref:
                        continue
                    a,b,c,d = i['envelopeMm']
                    self.assertLess(overlap([a-ox,oy-d,c-ox,oy-b],led['collarBoundsMm']),1e-6)

    def test_main_battery_rigid_holder_and_retention_candidates(self):
        main, battery = self.study['main'], self.study['battery']
        retention = main['retention']
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        holder = recipes['AOC940_UPS_5V']['parts']
        def bounds(p):
            x,y = zip(*p['poly'])
            return [min(x),min(y),max(x),max(y)]
        def inner(parts):
            left = [bounds(p)[2] for p in parts if p['name'].startswith('holder_end_') and p['name'].endswith('_-1')]
            right = [bounds(p)[0] for p in parts if p['name'].startswith('holder_end_') and p['name'].endswith('_1')]
            self.assertEqual((len(left),len(right)),(2,2))
            return min(right)-max(left)
        self.assertAlmostEqual(inner(holder),battery['holderInnerLengthMm'])
        self.assertGreaterEqual(inner(holder)-battery['maxCellLengthMm'],0.7-1e-6)
        self.assertAlmostEqual(battery['maxSizeCellToCellGapMm'],1.75)
        self.assertGreater(battery['minRailRadialGapMm'],0.22)
        clips = retention['boardClips']['clips']
        bridges = retention['batteryBridges']
        self.assertEqual(len(clips),32)
        self.assertEqual(len({c['ref'] for c in clips}),8)
        self.assertEqual(len(bridges['posts']),4)
        self.assertEqual(len(bridges['bars']),2)
        def overlap(a,b):
            return min(a[2],b[2])-max(a[0],b[0])>1e-6 and min(a[3],b[3])-max(a[1],b[1])>1e-6
        items,_ = main_preview_inventory(self.inventory['components'],main,battery)
        items = [i for i in items if i['group']=='MAIN']
        reserves = [a['boundsMm'] for a in self.study['connectorAccess'] if a['scope']=='MAIN']
        reserves += [c['boundsMm'] for c in main['base']['cutouts']]
        reserves += [w['boundsMm'] for w in main['walls']['sections']]
        for s in main['supports']['points']+main['auxiliarySupports']['points']:
            x,y = s['centerMm']
            h = s.get('halfWidthMm',s.get('outerRadiusMm'))
            reserves.append([x-h,y-h,x+h,y+h])
        for i,c in enumerate(clips):
            b = c['lipBoundsMm']
            self.assertAlmostEqual(c['lipBottomZMm']-c['boardTopZMm'],0.2)
            self.assertFalse(any(overlap(b,r) for r in reserves+[q['envelopeMm'] for q in items if q['reference']!=c['ref']]+[q['lipBoundsMm'] for q in clips[i+1:]]))
        for post in bridges['posts']:
            self.assertFalse(any(overlap(post['boundsMm'],r) for r in reserves+[q['envelopeMm'] for q in items]+[q['lipBoundsMm'] for q in clips]))
        def validate_bars(bars):
            for bar in bars:
                self.assertGreaterEqual(bar['bottomZMm']-battery['maxSizeCellTopZMm'],0.5-1e-6)
        validate_bars(bridges['bars'])
        bad = deepcopy(bridges['bars'])
        bad[0]['bottomZMm'] = 20
        with self.assertRaises(AssertionError):
            validate_bars(bad)
        for entry,count in ((retention['boardClips'],64),(bridges,30)):
            self.assertEqual(len(recipes[Path(entry['model']).stem]['parts']),count)

    def test_main_ld1117_guard_feet_and_thermal_screen(self):
        main = self.study['main']
        u4 = main['ld1117Protection']
        guard, sink, feet, thermal = (u4[k] for k in ('guard','heatsink','feet','thermal'))
        recipes = json.loads((ROOT/'model_recipes.json').read_text(encoding='utf-8'))
        def bounds(p):
            x,y = zip(*p['poly'])
            ox,oy = main['base']['positionMm']
            return [ox+min(x),oy-max(y),ox+max(x),oy-min(y)]
        def overlap(a,b):
            return min(a[2],b[2])-max(a[0],b[0])>1e-6 and min(a[3],b[3])-max(a[1],b[1])>1e-6
        def validate_floor(top,ground):
            self.assertGreaterEqual(u4['leadTipZMm']-top,2-1e-6)
            self.assertGreaterEqual(guard['bottomZMm']-ground,1.25-1e-6)
        validate_floor(guard['floorTopZMm'],feet['groundZMm'])
        with self.assertRaises(AssertionError):
            validate_floor(-10,feet['groundZMm'])
        with self.assertRaises(AssertionError):
            validate_floor(guard['floorTopZMm'],-13)
        self.assertGreaterEqual(guard['minSideGapMm'],2)
        g = recipes[Path(guard['model']).stem]['parts']
        self.assertEqual(len(g),5)
        floor = next(p for p in g if p['name']=='closed_dielectric_floor')
        self.assertEqual(floor['h'],2)
        self.assertAlmostEqual(floor['z']+floor['h'],guard['floorTopZMm'])
        for p in g:
            if p is not floor:
                self.assertFalse(overlap(bounds(p),guard['innerBoundsMm']))
                self.assertAlmostEqual(p['z']+p['h'],main['base']['bottomZMm'])
        f = recipes[Path(feet['model']).stem]['parts']
        self.assertEqual(len(f),4)
        for p in f:
            self.assertEqual(p['h'],9)
            self.assertAlmostEqual(p['z']+p['h'],main['base']['bottomZMm'])
            self.assertFalse(any(overlap(bounds(p),c['boundsMm']) for c in main['base']['cutouts']))
        self.assertTrue(sink['optional'])
        self.assertGreaterEqual(sink['padThicknessMm'],0.5)
        self.assertEqual(thermal['tabNet'],thermal['outputNet'])
        self.assertIsNone(thermal['heatSinkRthCPerW'])
        def validate_isolation(parts):
            for p in parts:
                if p['kind']!='isolating_pad':
                    self.assertLessEqual(p['boundsMm'][3],sink['metalMaxPcbYmm']+1e-6)
                b = p['boundsMm']
                self.assertFalse(overlap([b[0],p['zRangeMm'][0],b[2],p['zRangeMm'][1]],sink['fastenerReserveXzMm']))
        validate_isolation(sink['parts'])
        bad = deepcopy(sink['parts'])
        next(p for p in bad if p['kind']=='sink_backplate')['boundsMm'][3] += 0.5
        with self.assertRaises(AssertionError):
            validate_isolation(bad)
        for row in thermal['scenarios']:
            power=(thermal['vinV']-thermal['voutV'])*row['outputCurrentA']+thermal['vinV']*thermal['assumedIqA']
            junction=row['ambientC']+power*thermal['rthJaCPerW']
            self.assertAlmostEqual(row['powerW'],power)
            self.assertAlmostEqual(row['junctionC'],junction)
            self.assertEqual(row['aboveOperatingLimit'],junction>thermal['maxOperatingJunctionC'])
        self.assertAlmostEqual(thermal['scenarios'][-1]['junctionC'],140.5)

if __name__ == "__main__":
    unittest.main()
