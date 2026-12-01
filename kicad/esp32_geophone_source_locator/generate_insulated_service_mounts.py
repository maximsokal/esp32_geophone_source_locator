import argparse
import hashlib
import json
import math
from pathlib import Path

import cadquery as cq
import generate_service_mounts as previous
from generate_service_mounts import box, cyl, overlap, one
from verify_remote_cad import audit

TOL = 1e-6
OLD = previous.MOUNTS.copy()
BASE_SHA = 'dd973854d962c11ac95a1d949239997f5800e297'
NAMES = ('REMOTE_case_insulated_mounts_candidate', 'REMOTE_dielectric_brackets_candidate', 'REMOTE_isolated_M2_inserts_candidate', 'REMOTE_M2_hex_socket_fasteners_candidate')
MECH = Path('3dmodels/mechanical')


def mounts():
    result = []
    for n, axis, sign, u, z, seat in OLD:
        if n == 'XIAO_lower_0':
            seat = (-25, 13.38, 17, -21.5, 13.72, 18)
        elif n == 'XIAO_lower_1':
            u = 26.28
            seat = (-25, 26.12, 17, -21.5, 26.44, 18)
        result.append((n, axis, sign, u, z, seat))
    return result


def block(axis, sign, u, z, offset, depth, width):
    lo, hi = sorted((sign*offset, sign*(offset-depth)))
    h = width/2
    return box((lo,u-h,z-h,hi,u+h,z+h) if axis == 'x' else (u-h,lo,z-h,u+h,hi,z+h))


def hex_socket(axis, sign, u, z, wall):
    radius = 1.55/math.sqrt(3)
    outer = wall + 2
    pts = []
    for i in range(6):
        a = math.pi/3*i
        q, h = u+radius*math.cos(a), z+radius*math.sin(a)
        pts.append(cq.Vector(sign*outer,q,h) if axis == 'x' else cq.Vector(q,sign*outer,h))
    wire = cq.Wire.makePolygon(pts+[pts[0]])
    return cq.Solid.extrudeLinear(wire, [], cq.Vector(-sign*1.1,0,0) if axis == 'x' else cq.Vector(0,-sign*1.1,0))


def sha(path):
    data = path.read_bytes()
    return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()


def native_build(base):
    old_mounts = previous.MOUNTS
    previous.MOUNTS = mounts()
    try:
        case, brackets, _, baseline = previous.build(base)
        previous.check_report(baseline)
    finally:
        previous.MOUNTS = old_mounts
    dielectric, inserts, screws, specs = [], [], [], []
    for (name, axis, sign, u, z, seat), (ref, b) in zip(mounts(), brackets):
        if name != ref:
            raise ValueError('Bracket order drift')
        wall = 27 if axis == 'x' else 40
        inner = wall-2
        # Pocket opens only toward enclosure wall. Previous through-bore must be filled first.
        bore = cyl(1,2.4,axis,sign,u,z,inner)
        solid = one(b.fuse(bore).clean())
        pocket = block(axis,sign,u,z,inner,2.1,3.1)
        if abs(overlap(solid,pocket)-pocket.Volume()) > TOL:
            raise ValueError('Incomplete captive pocket '+name)
        bracket = one(solid.cut(pocket).clean())
        insert_blank = block(axis,sign,u,z,inner,2,3)
        insert = one(insert_blank.cut(cyl(1,2,axis,sign,u,z,inner)).clean())
        # Thread envelope only; separate manufacturing definition: 1.6 mm pilot, M2x0.4 through tap.
        shaft = cyl(1,4,axis,sign,u,z,wall)
        head = cyl(1.9,2,axis,sign,u,z,wall+2)
        socket = hex_socket(axis,sign,u,z,wall)
        screw = one(shaft.fuse(head).cut(socket).clean())
        if abs(overlap(head,socket)-socket.Volume()) > TOL or overlap(screw,socket)>TOL:
            raise ValueError('Hex recess invalid '+name)
        dielectric.append((name,bracket));inserts.append((name,insert));screws.append((name,screw))
        specs.append({'name':name,'radialPocketWallMm':.45,'backWallMm':.3,'insertDepthMm':2,'pocketDepthMm':2.1,'nominalTipOvertravelMm':.1,'hexAcrossFlatsMm':1.55,'hexDepthMm':1.1,'hexVolumeMm3':socket.Volume(),'insertPilotMm':1.6,'thread':'M2x0.4 through, nominal envelope only'})
    return case,dielectric,inserts,screws,baseline,specs


def screen(case, dielectric, inserts, screws):
    objects = [('case',case)]+[(f'{kind}:{n}',s) for kind,group in [('dielectric',dielectric),('insert',inserts),('screw',screws)] for n,s in group]
    hits=[]
    for i,(name,s) in enumerate(objects):
        for other,t in objects[:i]:
            v=overlap(s,t)
            if v>TOL:hits.append([name,other,v])
    if hits:raise ValueError('Static overlap '+json.dumps(hits))
    old=[]
    for sign in (-1,1):
        for y,z in [(-35,38.5),(35,38.5),(-33,9.8),(-6,9.8),(8,9.8),(33,9.8)]:
            old.append(('old_head',box((min(sign*27,sign*28.2),y-2,z-2,max(sign*27,sign*28.2),y+2,z+2))))
    old += [('antenna',box((-36,-27,14,-21,-21,113))),('USB',box(previous.ENV['USB_C'])),('RJ45',box(previous.ENV['RJ45']))]
    heads={n:cyl(1.99,2,a,s,u,z,(27 if a=='x' else 40)+2) for n,a,s,u,z,_ in mounts()}
    tool_hits=[];screw_motion_hits=[]
    for n,a,s,u,z,_ in mounts():
        wall=27 if a=='x' else 40
        tool=cyl(3,22,a,s,u,z,wall+22)
        obstacles=[('case',case)]+[(k,v) for k,v in heads.items() if k!=n]+old
        for k,v in obstacles:
            for kind,shape in [('tool',tool),('head',heads[n])]:
                vol=overlap(shape,v)
                if vol>TOL:tool_hits.append([n,k,kind,vol])
        sweep=cyl(1,9,a,s,u,z,wall+5).fuse(cyl(1.99,7,a,s,u,z,wall+7))
        for k,v in [('case',case)]+dielectric+inserts+[(m,t) for m,t in screws if m!=n]:
            vol=overlap(sweep,v)
            if vol>TOL:screw_motion_hits.append([n,k,vol])
    if tool_hits or screw_motion_hits:raise ValueError('Motion blocked '+json.dumps([tool_hits,screw_motion_hits]))
    return {'pairCount':len(objects)*(len(objects)-1)//2,'positiveVolumeHits':hits,'driverHits':tool_hits,'screwMotionHits':screw_motion_hits,'driverCount':18}


def pad8():
    # Nominal source U9.8 D7/RX castellated annulus clipped to straight board edge.
    origin=cq.Vector(-22.035,12.3165,18)
    ring=cq.Solid.makeCylinder(.635,.035,origin,cq.Vector(1,0,0)).cut(cq.Solid.makeCylinder(.35,.035,origin,cq.Vector(1,0,0)))
    return ring.intersect(box((-22.035,9,18,-21.999999,33,36)))


def check_contacts(dielectric,inserts,screws,fixture):
    pad=pad8()
    d=dict(dielectric)['XIAO_lower_0'].distance(pad)
    md=min(s.distance(pad) for _,s in inserts+screws)
    if d<.2 or md<.5:raise ValueError('D7/RX clearance regression')
    # The fixture contains a conservative broad-phase reduction of source copper AABBs.
    # Unlisted contacts were separated by the recorded bound; the fixture is not a full board import.
    if [s['tag'] for s in fixture['summary']] != ['MAIN','IND','XIAO','BMI160','BMP280'] or any(s['metalEnvelopeMinMm']<.5 for s in fixture['summary']):
        raise ValueError('Copper screening evidence incomplete or blocked')
    byname=dict(dielectric); candidates=[]
    for group in fixture['candidates']:
        for name,bounds in group['boxes']:
            shape=box(bounds)
            for n in group['brackets']:
                dist=byname[n].distance(shape)
                if dist<.25:candidates.append({'contact':name,'bracket':n,'distanceMm':dist,'commonMm3':overlap(shape,byname[n])})
    if candidates:raise ValueError('Unresolved copper envelope candidates '+json.dumps(candidates))
    # Straight portion of layout-derived XIAO outline: verify contact with both lower seats.
    substrate=box((-22,11.4275,18,-20.4,28.5725,35.78))
    support=[]
    for n in ('XIAO_lower_0','XIAO_lower_1'):
        shape=byname[n]; translated=substrate.translate((0,0,-.01))
        area=overlap(shape,translated)/.01
        if shape.distance(substrate)>TOL or overlap(shape,substrate)>TOL or area<=0:raise ValueError('Lower support contact blocked '+n)
        support.append({'name':n,'nominalSeatAreaMm2':area})
    return {'lowerSeatContact':support,'D7_RX_dielectricDistanceMm':d,'D7_RX_metalDistanceMm':md,'remainingConservativeCopperCandidates':candidates,'sourceBroadPhase':fixture['summary']}


def run(base,out,fixture):
    if out.exists():raise ValueError('Output must not exist')
    case,dielectric,inserts,screws,baseline,specs=native_build(cq.importers.importStep(str(base)).val())
    result=screen(case,dielectric,inserts,screws)
    result['contacts']=check_contacts(dielectric,inserts,screws,fixture)
    out.mkdir(parents=True)
    (out/MECH).mkdir(parents=True)
    result['models']=[]
    for name,shape,count in zip(NAMES,[case]+[cq.Compound.makeCompound([s for _,s in g]) for g in [dielectric,inserts,screws]],[1,18,18,18]):
        p=out/MECH/(name+'.step');cq.exporters.export(shape,str(p));q=cq.Compound.makeCompound(cq.importers.importStep(str(p)).vals())
        if not q.isValid() or len(q.Solids())!=count or abs(q.Volume()-shape.Volume())>TOL:raise ValueError('Roundtrip '+name)
        result['models'].append({'path':str(p.relative_to(out)),'solids':count,'sha':sha(p),'volumeDifferenceMm3':abs(q.Volume()-shape.Volume())})
    result['cadGate']=audit(out,[{'ref':n,'model':str(MECH/(n+'.step')),'origin':[0,0,0],'rotationDeg':[0,0,0]} for n in NAMES],cq)
    if result['cadGate']['status']!='native_geometry_screen_pass_not_release':raise ValueError('CAD gate blocked')
    result.update({'status':'candidate_release_blocked','mounts':specs,'baselineMotion':{k:baseline[k] for k in ['moduleMotion','bracketMotion','screwMotion','bareBoardSweepAfterRemovalMm3']},'limitations':['Nominal PEEK dielectric body and custom square brass insert; material selection, fit, strength, actual tap/thread and continuity not qualified','Source copper AABBs conservative; selected pad native check only; unmodeled zones, arcs, solder, actual module geometry and full assembly remain','Do not fabricate or energize']})
    (out/'report.json').write_text(json.dumps(result,indent=2)+'\n')
    return result


def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();root=a.root.resolve();out=a.out.resolve()
    if out.is_relative_to(root):raise ValueError('Output must be outside source')
    base=root/MECH/'REMOTE_case_service_alternate_candidate.step'
    if sha(base)!=BASE_SHA:raise ValueError('Base STEP changed')
    fixture=json.loads((root/'remote_insulated_copper_fixture.json').read_text())
    sources=[root/'remote_main_gnd_zone_candidate.kicad_pcb',root/'remote_indicator_routing_candidate.kicad_pcb',root.parent/'202004288;XIAO nRF54L15 v1.0_SCH&PCB'/'XIAO nRF54l15.kicad_pcb',root/'3dmodels/sensors/GY_BMI160.step',root/'3dmodels/sensors/BMP280_GY6_candidate.step']
    if any(sha(path)!=record['sha'] for path,record in zip(sources,fixture['summary'])):raise ValueError('Source copper geometry changed; re-run broad-phase screening')
    run(base,out,fixture)


if __name__=='__main__':main()
