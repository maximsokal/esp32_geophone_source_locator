import argparse
import itertools
import json
import math
from pathlib import Path

import cadquery as cq
import generate_insulated_service_mounts as prior
import generate_service_mounts as baseline
from generate_service_mounts import box, cyl, one, overlap
from verify_remote_cad import audit

TOL = 1e-6
MECH = prior.MECH
SOURCE_SHA = ('ea1bc8467eb7a54537bb99c7b83159cf5514db77', '91fb75849100acd45d6760ca7b1915a8b8b74f26', '5ec5e6ed2d6df300d2e7f5410d0388d4c3733d05', 'd4da2c75176c5cf015b08fdbcec686c5341f974b')
FIXTURE = 'remote_reinforced_solder_fixture.json'
FIXTURE_SHA = 'e1b6da8dda985303b23396dccfc5111540967757'
NAMES = ('REMOTE_reinforced_dielectric_brackets_candidate', 'REMOTE_reinforced_M2_inserts_candidate', 'REMOTE_spaced_M2_hex_fasteners_candidate', 'REMOTE_M2_spacing_washers_candidate')


def tolerance_stack(overrides=None):
    # Proposed acceptance bands in mm, NOT supplier or production measurements.
    bands = {'screw': (3.95, 4.05), 'wall': (1.95, 2.05), 'washer': (.45, .55), 'seating': (-.05, .05), 'pocket_depth': (1.85, 1.95), 'body_depth': (2.35, 2.45), 'body_width': (4.35, 4.45), 'pocket_width': (3.05, 3.15), 'insert_depth': (1.725, 1.775), 'insert_width': (2.925, 2.975)}
    if overrides:
        if not set(overrides)<=set(bands):raise ValueError('Unknown tolerance parameter')
        bands.update(overrides)
    if any(len(v)!=2 or not all(map(math.isfinite,v)) or v[0]>v[1] for v in bands.values()):raise ValueError('Invalid tolerance band')
    values = []
    for v in itertools.product(*bands.values()):
        b = dict(zip(bands, v))
        penetration = b['screw'] - b['wall'] - b['washer'] + b['seating']
        values.append((penetration, b['pocket_depth'] - penetration, min(penetration, b['insert_depth']) - .2, (b['body_width']-b['pocket_width'])/2, b['body_depth']-b['pocket_depth'], b['pocket_depth']-b['insert_depth'], b['pocket_width']-b['insert_width']))
    names = ('penetrationMm', 'tipClearanceMm', 'effectiveEngagementMm', 'sideBarrierMm', 'backBarrierMm', 'insertDepthFitMm', 'insertWidthFitMm')
    result = {n: [min(v[i] for v in values), max(v[i] for v in values)] for i,n in enumerate(names)}
    return {'assumedBandsMm': bands, 'corners': len(values), 'ranges': result, 'leadAllowanceMm': .2, 'status': 'blocked_tolerance_stack' if min(v[0] for v in result.values()) <= TOL else 'dimensional_screen_only'}


def source(root):
    shapes=[]
    for n,sha,count in zip(prior.NAMES,SOURCE_SHA,(1,18,18,18)):
        p=root/MECH/(n+'.step')
        if prior.sha(p)!=sha: raise ValueError('Source blob changed: '+n)
        q=cq.Compound.makeCompound(cq.importers.importStep(str(p)).vals())
        if not q.isValid() or len(q.Solids())!=count:raise ValueError('Invalid source: '+n)
        shapes.append(q)
    return shapes


def finger_centers(name):
    return (13.5865,16.1265) if name.endswith('_0') else (23.7465,26.2865)


def bracket_parts(name,a,sign,u,z,seat):
    inner=(27 if a=='x' else 40)-2
    block=prior.block(a,sign,u,z,inner,2.4,4.4)
    parts=[block,box(seat)]
    if name.startswith('XIAO_'):
        c=finger_centers(name)
        lower='lower' in name
        za,zb=(17,18) if lower else (36.08,37.08)
        parts=[block,box((-25,min(u-2.2,c[0]-.15),za,-22.5,max(u+2.2,c[-1]+.15),za+.5))]
        parts += [box((-22.5,v-.15,za,-20.4,v+.15,zb)) for v in c]
        if lower:
            parts += [box((-22.5,v-.45,16.5,-20.4,v+.45,17)) for v in c]
            parts.append(box((-25,min(u-2.2,c[0]-.15),16.5,-22.5,max(u+2.2,c[-1]+.15),17.5)))
    elif name.startswith('indicator_upper'):
        l,r=(-15.7,-11.5) if name.endswith('L') else (11.5,15.7)
        parts.append(box((l,37,22.9,r,38,23.9)))
    elif name.startswith('indicator_rear'):
        l,r=(-15.15,-13.85) if name.endswith('L') else (13.85,15.15)
        parts.append(box((l,18,16.3,r,19.3,21)))
    return parts


def make_bracket(name,a,sign,u,z,seat):
    inner=(27 if a=='x' else 40)-2
    parts=bracket_parts(name,a,sign,u,z,seat)
    solid=one(parts[0].fuse(*parts[1:]).clean())
    if name=='indicator_rear_L':
        solid=one(solid.cut(box((-22.5,16.4,17,-19.9,20.9,18))).clean())
    pocket=prior.block(a,sign,u,z,inner,1.9,3.1)
    if abs(overlap(solid,pocket)-pocket.Volume())>TOL:raise ValueError('Incomplete pocket '+name)
    return one(solid.cut(pocket).clean())


def build(root):
    originals=source(root);case=originals[0]
    brackets=[];inserts=[];screws=[];washers=[]
    for name,a,s,u,z,seat in prior.mounts():
        wall=27 if a=='x' else 40;inner=wall-2
        brackets.append((name,make_bracket(name,a,s,u,z,seat)))
        inserts.append((name,one(prior.block(a,s,u,z,inner,1.75,2.95).cut(cyl(1,1.75,a,s,u,z,inner)).clean())))
        screw=one(cyl(1,4,a,s,u,z,wall+.5).fuse(cyl(1.9,2,a,s,u,z,wall+2.5)).cut(prior.hex_socket(a,s,u,z,wall+.5)).clean())
        washer=one(cyl(2,.5,a,s,u,z,wall+.5).cut(cyl(1.1,.5,a,s,u,z,wall+.5)).clean())
        screws.append((name,screw));washers.append((name,washer))
    return case,brackets,inserts,screws,washers


def validate_geometry(case,brackets,inserts,screws,washers):
    parts=[('case',case)]+[(kind+':'+n,s) for kind,group in [('bracket',brackets),('insert',inserts),('screw',screws),('washer',washers)] for n,s in group]
    hits=[]
    for (a,s),(b,t) in itertools.combinations(parts,2):
        v=overlap(s,t)
        if v>TOL:hits.append([a,b,v])
    for n,s in parts[1:]:
        for k,v in baseline.ENV.items():
            common=overlap(s,box(v))
            if common>TOL:hits.append([n,k,common])
    # Selected prior cable capsule corridor.
    for n,s in parts[1:]:
        for a,b in zip(baseline.CABLE_POINTS,baseline.CABLE_POINTS[1:]):
            v=cq.Vector(*(b[i]-a[i] for i in range(3)))
            for t in [cq.Solid.makeCylinder(.9,v.Length,cq.Vector(*a),v.normalized()),cq.Solid.makeSphere(.9,cq.Vector(*a),angleDegrees1=-90,angleDegrees2=90),cq.Solid.makeSphere(.9,cq.Vector(*b),angleDegrees1=-90,angleDegrees2=90)]:
                common=overlap(s,t)
                if common>TOL:hits.append([n,'selected cable corridor',common])
    # Existing hardware heads and external connector envelopes.
    old=[]
    for sign in (-1,1):
        for y,z in [(-35,38.5),(35,38.5),(-33,9.8),(-6,9.8),(8,9.8),(33,9.8)]:
            old.append(('old_head',box((min(sign*27,sign*28.2),y-2,z-2,max(sign*27,sign*28.2),y+2,z+2))))
    old += [('antenna',box((-36,-27,14,-21,-21,113))),('USB',box(baseline.ENV['USB_C'])),('RJ45',box(baseline.ENV['RJ45']))]
    tool_hits=[]
    for n,a,s,u,z,_ in prior.mounts():
        wall=27 if a=='x' else 40
        tool=cyl(3,22,a,s,u,z,wall+22)
        for k,v in [('case',case)]+[(k,t) for k,t in screws+washers if k!=n]+old:
            common=overlap(tool,v)
            if common>TOL:tool_hits.append([n,k,common])
        for k,v in old:
            common=overlap(dict(washers)[n],v)+overlap(dict(screws)[n],v)
            if common>TOL:tool_hits.append([n,k,'head_or_washer',common])
    # Sweep every constituent prism separately; a single large AABB is too
    # conservative for the forked support. This overapproximates the pocket/notch.
    remaining=dict(brackets); bracket_hits=[]
    order=sorted(prior.mounts(), key=lambda m: (0 if 'upper' in m[0] else 1 if m[0]=='indicator_rear_L' else 2))
    for mount in order:
        n=mount[0];del remaining[n]
        obstacles=[('case',case)]+list(remaining.items())
        if 'upper' in n:obstacles += [(k,box(baseline.ENV[k])) for k in ('XIAO','BMI','BMP','indicator_PCB')]
        for prism in bracket_parts(*mount):
            q=prism.BoundingBox();swept=box((q.xmin,q.ymin,q.zmin,q.xmax,q.ymax,46.4))
            for k,t in obstacles:
                common=overlap(swept,t)
                if common>TOL:bracket_hits.append([n,k,common])
    module_hits=[]
    for n in ('XIAO','BMI','BMP','indicator_PCB'):
        b=baseline.ENV[n];moving=box((*b[:3],b[3],b[4],46.4))
        for k,t in [('case',case)]+[(k,t) for k,t in brackets if 'upper' not in k]:
            common=overlap(moving,t)
            if common>TOL:module_hits.append([n,k,common])
    screw_hits=[]
    for n,a,s,u,z,_ in prior.mounts():
        wall=27 if a=='x' else 40
        swept=cyl(1,8.5,a,s,u,z,wall+5).fuse(cyl(2,7.5,a,s,u,z,wall+7.5))
        for k,t in [('case',case)]+brackets+inserts+[(k,t) for k,t in screws+washers if k!=n]:
            common=overlap(swept,t)
            if common>TOL:screw_hits.append([n,k,common])
    main_sweep=box((-24.5,-37.5,4.4,24.5,37.5,46.4)).cut(cq.Solid.makeCylinder(13,42,cq.Vector(0,0,4.4)))
    bare_board_overlap=overlap(case,main_sweep)
    if bracket_hits or module_hits or screw_hits or bare_board_overlap>TOL:
        raise ValueError('Service motion blocked: '+json.dumps([bracket_hits,module_hits,screw_hits,bare_board_overlap]))
    substrate=box((-22,11.4275,18,-20.4,28.5725,35.78))
    seats=[]
    for n,s in brackets:
        if n.startswith('XIAO_lower'):
            area=overlap(s,substrate.translate((0,0,-.01)))/.01
            if s.distance(substrate)>TOL or overlap(s,substrate)>TOL or area<.9:raise ValueError('Seat contact '+n)
            seats.append({'name':n,'areaMm2':area})
    pad=prior.pad8();md=min(s.distance(pad) for _,s in inserts+screws+washers);dd=dict(brackets)['XIAO_lower_0'].distance(pad)
    if hits or tool_hits:raise ValueError('Geometry blocked: '+json.dumps([hits,tool_hits]))
    return {'solidPairs':len(parts)*(len(parts)-1)//2,'staticHits':hits,'toolHits':tool_hits,'toolCorridors':18,'bracketSweeps':18,'moduleSweeps':4,'screwWasherSweeps':18,'motionHits':bracket_hits+module_hits+screw_hits,'bareBoardSweepOverlapMm3':bare_board_overlap,'bracketRemovalOrder':[m[0] for m in order],'seats':seats,'nominalD7DielectricMm':dd,'nominalD7MetalMm':md}


def check_solder(root, brackets, inserts, screws, washers):
    path=root/FIXTURE
    if prior.sha(path)!=FIXTURE_SHA:raise ValueError('Solder fixture changed; re-run source screening')
    fixture=json.loads(path.read_text())
    if [x['tag'] for x in fixture['summary']]!=['MAIN','IND','XIAO','BMI160','BMP280'] or sum(x['near'] for x in fixture['summary'])!=len(fixture['candidates']) or any(x['hits'] or x['metalMinMm']<=0 or x['bodyMinMm']<=0 for x in fixture['summary']):
        raise ValueError('Missing or blocked source broad-phase')
    results=[]
    for v in fixture['candidates']:
        shape=box(v['box']);name=v['bracket'];bracket=dict(brackets)[name]
        body=bracket.distance(shape)
        metal=min(s.distance(shape) for _,s in inserts+screws+washers)
        common=overlap(bracket,shape)
        if body+.000002<v['body'] or metal<=0 or common>TOL:
            raise ValueError('Native solder-envelope collision or broad-phase mismatch: '+v['contact'])
        results.append({'contact':v['contact'],'bracket':name,'distanceMm':body,'metalDistanceMm':metal,'commonMm3':common})
    body=min(min(v['distanceMm'] for v in results),min(v['bodyMinMm'] for v in fixture['summary']))
    metal=min(min(v['metalDistanceMm'] for v in results),min(v['metalMinMm'] for v in fixture['summary']))
    return {'candidateChecks':results,'bodyLowerBoundMm':body,'metalLowerBoundMm':metal,'assumedAdditionalRelativeDisplacementMm':.1,'bodyResidualMm':body-.1,'metalResidualMm':metal-.1,'summary':fixture['summary'],'status':'assumption_only_not_physical_isolation'}


def verify_source_copper(root):
    fixture=json.loads((root/FIXTURE).read_text())
    paths=[root/'remote_main_gnd_zone_candidate.kicad_pcb',root/'remote_indicator_routing_candidate.kicad_pcb',root.parent/'202004288;XIAO nRF54L15 v1.0_SCH&PCB'/'XIAO nRF54l15.kicad_pcb',root/'3dmodels/sensors/GY_BMI160.step',root/'3dmodels/sensors/BMP280_GY6_candidate.step']
    for path,record in zip(paths,fixture['summary']):
        if prior.sha(path)!=record['sha']:raise ValueError('Copper source changed: '+str(path))


def run(root,out):
    if out.exists() or out.is_relative_to(root):raise ValueError('New output directory outside root required')
    case,b,i,s,w=build(root);r=validate_geometry(case,b,i,s,w);r['tolerance']=tolerance_stack();r['solder']=check_solder(root,b,i,s,w)
    if r['tolerance']['status']!='dimensional_screen_only' or r['solder']['bodyResidualMm']<=TOL or r['solder']['metalResidualMm']<=TOL:raise ValueError('Tolerance screening blocked')
    (out/MECH).mkdir(parents=True)
    import shutil
    name=prior.NAMES[0];shutil.copyfile(root/MECH/(name+'.step'),out/MECH/(name+'.step'))
    for name,group in zip(NAMES,(b,i,s,w)):
        p=out/MECH/(name+'.step');shape=cq.Compound.makeCompound([q for _,q in group]);cq.exporters.export(shape,str(p));q=cq.Compound.makeCompound(cq.importers.importStep(str(p)).vals())
        if not q.isValid() or len(q.Solids())!=18 or abs(q.Volume()-shape.Volume())>TOL:raise ValueError('Roundtrip '+name)
    r['models']=[{'name':n,'sha':prior.sha(out/MECH/(n+'.step'))} for n in (prior.NAMES[0],)+NAMES]
    r['cadGate']=audit(out,[{'ref':n,'model':str(MECH/(n+'.step')),'origin':[0,0,0],'rotationDeg':[0,0,0]} for n in (prior.NAMES[0],)+NAMES],cq)
    if r['cadGate']['status']!='native_geometry_screen_pass_not_release':raise ValueError('CAD gate blocked')
    r['status']='candidate_release_blocked';r['limits']=['Assumed tolerance bands; insert fit and strength not qualified','Selected static envelopes, conservative constituent-prism service sweeps and tool screening only; populated main PCB motion and full assembly not checked','Assumed solder envelopes and 0.1 mm relative displacement, not full copper/physical isolation; residual 0.007 mm is marginal', 'Effective engagement 1.1 to 1.5 mm with assumed 0.2 mm lead allowance; no pullout/creep or torque qualification', 'Nominal tool envelope only; tolerance/actual handle and complete populated assembly unverified']
    (out/'report.json').write_text(json.dumps(r,indent=2)+'\n')
    return r


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();verify_source_copper(a.root.resolve());print(json.dumps(run(a.root.resolve(),a.out.resolve()),indent=2))
