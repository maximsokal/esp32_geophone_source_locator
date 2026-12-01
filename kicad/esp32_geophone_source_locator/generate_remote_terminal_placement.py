import argparse
import hashlib
import itertools
import json
import math
from pathlib import Path
import cadquery as cq
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as c

BASELINE='fb8f47386c5473737d7a815428b73a0e5e7c23ac'
SOURCE_SHA={'remote_stage_5_5_16_report.json':'bc4e4061d4284b687e99a15728a76363a7e5a1e1','remote_pcb_partition_contract.json':'a8bd4ef4b682f4e7db4f2e4f719495d35084306d','generate_remote_socket_housing.py':'88da9fe3ebfbb9b08b80d88b7a8ffb4078ff8160','generate_remote_terminal_crimp.py':'fa96832e418798bb22d72e80fc6457715d58c617','generate_remote_terminal_sleeve.py':'655a641ccd461cbdce2051ee70845898c4993adb'}
TARGETS=(('U301',('1','2','3','4','5','6','12','13','14','17','18','26')),('U18',('3V3','GND','CS','SAO','SCL','SDA')),('U120',('VCC','GND','CSB','SDO','SCL','SDA')),('GEO1',('G+','G-')),('U301',('1','2','3','4','13')),('U301',('1','2','3','4','13')))
PATTERNS=((2,6),(1,6),(1,6),(1,2),(5,1),(5,1))
SLOT=.98
AXIS_Z=6.85
STUB_END=1.65
RADIUS=3.


def pin_manifest():
    result=[]
    for ((ref,b),(cols,rows),(target,pins)) in zip(h.SOCKETS,PATTERNS,TARGETS):
        for row,col in itertools.product(range(rows),range(cols)):
            pin=row*cols+col+1
            side=(-1 if col==0 else 1) if ref=='JX1' else -1 if ref=='JG1' or ref=='JB1' and pin not in (1,6) else 0
            result.append({'ref':ref,'pin':pin,'targetRef':target,'targetPin':pins[pin-1],'origin':[round(b[0]+1.25+col*h.PITCH,5),round(b[1]+1.25+row*h.PITCH,5),b[2]],'side':side,'row':row,'col':col})
    return result


def verify_sources(root):
    checked={}
    for name,expected in SOURCE_SHA.items():
        path=root/name
        if not path.exists():
            if name.endswith('.json'):continue
            raise ValueError('Missing generator '+name)
        data=path.read_bytes();sha=hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
        if sha!=expected:raise ValueError('Source changed '+name)
        checked[name]=sha
    if (root/'remote_stage_5_5_16_report.json').exists():
        source=json.loads((root/'remote_stage_5_5_16_report.json').read_text())
        expected=[(s['ref'],p['pin'],p['target']['ref'],p['target']['pin'],[round(p['center'][0],5),round(p['center'][1],5),s['body'][2]]) for s in source['sockets'] for p in s['pinMap']]
        actual=[(p['ref'],p['pin'],p['targetRef'],p['targetPin'],p['origin']) for p in pin_manifest()]
        if actual!=expected:raise ValueError('Pin mapping mismatch')
    if (root/'remote_pcb_partition_contract.json').exists():
        source=json.loads((root/'remote_pcb_partition_contract.json').read_text())
        expected=[(s['ref'],i+1,p['ref'],p['pin']) for s in source['connectors'] for i,p in enumerate(s['pins'])]
        if expected!=[(p['ref'],p['pin'],p['targetRef'],p['targetPin']) for p in pin_manifest()]:raise ValueError('Electrical contract mismatch')
    return checked


def horizontal(shape):
    return shape.rotate((0,0,0),(0,1,0),90).translate((-6.28,0,AXIS_Z))


def side_termination():
    neck=[h.box(.35,-.15,5.60,.44,.15,6.14),h.box(-.44,-.15,5.60,-.35,.15,6.14)]
    bridge=h.box(-.44,-.37,c.BRIDGE_START,.44,.37,c.CORE_START)
    riser=h.box(.12,-.08,6.29,.40,.08,6.64)
    core_crimp=horizontal(c.barrel(c.CORE_RADIUS,.26,6.28,6.82))
    jacket_crimp=horizontal(c.barrel(.35,.43,6.92,c.CRIMP_END))
    spine=horizontal(c.spine(.35))
    metal=h.one(h.build_contact(.32).fuse(*neck,bridge,riser,core_crimp,spine,jacket_crimp))
    copper=horizontal(c.cylinder(.16,6.30,6.28+STUB_END))
    jacket=h.one(horizontal(c.cylinder(.35,6.92,6.28+STUB_END).cut(c.cylinder(.16,6.91,6.29+STUB_END))))
    return {'metal':metal,'copper':copper,'insulation':jacket}


def local_parts(side):
    if not side:
        parts=c.build_termination()
        trim=h.box(-2,-2,0,2,2,h.HEIGHT)
        return {n:h.one(s.intersect(trim)) for n,s in parts.items()}
    parts=side_termination()
    if side==-1:return {n:s.rotate((0,0,0),(0,0,1),180) for n,s in parts.items()}
    if side!=1:raise ValueError('Invalid side')
    return parts


def socket_housing(cols,rows,pins):
    if not any(p['side'] for p in pins):return h.build_housing(cols,rows)
    left,right=-1.25,(cols-1)*h.PITCH+1.25
    front,back=-1.25,(rows-1)*h.PITCH+1.25
    base=h.box(left,front,0,right,back,h.CAP_START)
    cap=h.box(left,front,h.CAP_START,right,back,h.HEIGHT)
    base_cuts=[];cap_cuts=[];tongues=[];holes=[];locks=[]
    for p in pins:
        x,y=p['col']*h.PITCH,p['row']*h.PITCH
        base_cuts.extend((h.square_void(x,y,h.APERTURE,-.01,.21),h.square_void(x,y,h.CAVITY,.2,h.CAP_START+.01)))
        cap_cuts.extend((h.square_void(x,y,h.APERTURE,h.CAP_START-.01,h.CHAMBER_START+.01),h.square_void(x,y,h.CHAMBER,h.CHAMBER_START,h.HEIGHT+.01)))
        if p['side']:
            xa,xb=(left-.01,x+.01) if p['side']==-1 else (x-.01,right+.01)
            cap_cuts.append(h.box(xa,y-SLOT/2,h.CAP_START-.01,xb,y+SLOT/2,h.HEIGHT+.01))
    ylock=h.PITCH/2
    for edge,direction in ((left,1),(right,-1)):
        def local_box(a,b,y0,y1,z0,z1):
            xa,xb=sorted((edge+direction*a,edge+direction*b))
            return h.box(xa,y0+ylock,z0,xb,y1+ylock,z1)
        base_cuts.append(local_box(.14,.46,-.28,.28,4.95,h.CAP_START+.01))
        tongues.append(local_box(.16,.44,-.24,.24,5.,h.CAP_START+.02))
        axis=cq.Vector(direction,0,0)
        holes.append(cq.Solid.makeCylinder(.14,.57,cq.Vector(edge-direction*.01,ylock,5.35),axis))
        locks.append(cq.Solid.makeCylinder(.12,.55,cq.Vector(edge,ylock,5.35),axis))
    return h.one(base.cut(*base_cuts,*holes)),h.one(cap.fuse(*tongues).cut(*cap_cuts,*holes)),locks


def build_assembly():
    pins=pin_manifest();parts=[];housings=[]
    templates={side:local_parts(side) for side in (-1,0,1)}
    for p in pins:
        parts.extend((f"{p['ref']}:{p['pin']}:{n}",s.translate(p['origin'])) for n,s in templates[p['side']].items())
    for (ref,b),(cols,rows) in zip(h.SOCKETS,PATTERNS):
        group=[p for p in pins if p['ref']==ref];base,cap,locks=socket_housing(cols,rows,group)
        offset=group[0]['origin']
        housings.extend((ref+':'+n,s.translate(offset)) for n,s in [('base',base),('cap',cap),('lock0',locks[0]),('lock1',locks[1])])
    return pins,parts,housings


def partition_screen(cap,cols,rows):
    checks=[]
    for x,y in itertools.product(range(cols),range(rows)):
        for dx,dy in ((1,0),(0,1)):
            if x+dx>=cols or y+dy>=rows:continue
            cx=(x+dx/2)*h.PITCH;cy=(y+dy/2)*h.PITCH
            width=h.PITCH-h.CHAMBER
            wx,wy=(width,.5) if dx else (.5,width)
            witness=h.box(cx-wx/2,cy-wy/2,6.3,cx+wx/2,cy+wy/2,7.5)
            lost=witness.Volume()-h.overlap(witness,cap)
            checks.append({'between':[[x,y],[x+dx,y+dy]],'nominalWallMm':width,'missingWitnessVolumeMm3':max(0.,lost)})
    return checks


def mount_hardware():
    result=[]
    def along(axis,sign,u,z,outer,depth,radius):
        return cq.Solid.makeCylinder(radius,depth,cq.Vector(*( (sign*outer,u,z) if axis=='x' else (u,sign*outer,z))),cq.Vector(*((-sign,0,0) if axis=='x' else (0,-sign,0))))
    for name,axis,sign,u,z,_ in h.MOUNTS:
        wall=27 if axis=='x' else 40;inner=wall-2;lo,hi=sorted((sign*inner,sign*(inner-1.75)));w=2.95/2
        blank=h.box(*( (lo,u-w,z-w,hi,u+w,z+w) if axis=='x' else (u-w,lo,z-w,u+w,hi,z+w)))
        insert=h.one(blank.cut(along(axis,sign,u,z,inner,1.75,1.)))
        screw=h.one(along(axis,sign,u,z,wall+.5,4,1).fuse(along(axis,sign,u,z,wall+2.5,2,1.9)))
        washer=h.one(along(axis,sign,u,z,wall+.5,.5,2).cut(along(axis,sign,u,z,wall+.5,.5,1.1)))
        result.extend([(name+':insert',insert),(name+':screw_envelope',screw),(name+':washer',washer)])
    return result


def mount_obstacles():
    return h.mount_shapes()+mount_hardware()+[(n,h.box(*b)) for n,b in h.MODULES.items()]


def housing_screen():
    pins=pin_manifest();results=[];templates={side:local_parts(side) for side in (-1,0,1)}
    for (ref,_),(cols,rows) in zip(h.SOCKETS,PATTERNS):
        group=[p for p in pins if p['ref']==ref];base,cap,locks=socket_housing(cols,rows,group)
        hits=[];stop=[];motion=[]
        for p in group:
            xyz=(p['col']*h.PITCH,p['row']*h.PITCH,0)
            placed={n:s.translate(xyz) for n,s in templates[p['side']].items()}
            for name,shape in placed.items():
                for other,obstacle in [('base',base),('cap',cap),('lock0',locks[0]),('lock1',locks[1])]:
                    v=h.overlap(shape,obstacle)
                    if v>h.TOL:hits.append([p['pin'],name,other,v])
                for dz in (.1,.3,.5,1.,1.5,2.,3.):
                    v=h.overlap(shape,cap.translate((0,0,dz)))
                    if v>h.TOL:motion.append([p['pin'],name,dz,v])
            stop.append(h.overlap(placed['metal'].translate((0,0,.2)),cap))
        for a,b in itertools.combinations([base,cap,*locks],2):
            v=h.overlap(a,b)
            if v>h.TOL:hits.append(['housing',v])
        results.append({'ref':ref,'partitionWitnesses':partition_screen(cap,cols,rows),'hits':hits,'sampledCapMotionHits':motion,'minWallMm':h.PITCH-h.CHAMBER,'minSideSlotWebMm':h.PITCH-SLOT,'minStopCommonMm3':min(stop),'axialStopOverlapMm':(1.12-(SLOT if any(p['side'] for p in group) else h.APERTURE))/2,'sidePins':sum(bool(p['side']) for p in group)})
    return results


def bend(side,direction):
    if side not in (-1,1) or direction not in ('up','down','+Y','-Y'):raise ValueError('Invalid bend direction')
    start=cq.Vector(side*STUB_END,0,AXIS_Z);tangent=cq.Vector(side,0,0);normal={'up':cq.Vector(0,0,1),'down':cq.Vector(0,0,-1),'+Y':cq.Vector(0,1,0),'-Y':cq.Vector(0,-1,0)}[direction]
    s=start+tangent*.5;mid=s+tangent*(RADIUS*math.sqrt(.5))+normal*(RADIUS*(1-math.sqrt(.5)));end=s+tangent*RADIUS+normal*RADIUS
    path=cq.Wire.assembleEdges([cq.Edge.makeLine(start,s),cq.Edge.makeThreePointArc(s,mid,end)])
    return h.one(cq.Solid.sweep(cq.Wire.makeCircle(.35,start,tangent),[],path,True,False))


def bounds(shape):
    b=shape.BoundingBox()
    return (b.xmin,b.ymin,b.zmin,b.xmax,b.ymax,b.zmax)


def broad_overlap(a,b):
    return all(min(a[i+3],b[i+3])-max(a[i],b[i])>1e-7 for i in range(3))


def box_distance(a,b):
    return math.sqrt(sum(max(0.,a[i]-b[i+3],b[i]-a[i+3])**2 for i in range(3)))


def cached(items):
    return [(n,s,bounds(s)) for n,s in items]


def common_if_needed(s,sb,t,tb):
    if not broad_overlap(sb,tb):return 0.
    volume=s.intersect(t).Volume()
    if not math.isfinite(volume) or volume< -h.TOL:raise ValueError('Invalid common volume')
    return volume


def static_screen(parts,housings):
    obstacles=cached(mount_obstacles())
    parts=cached(parts);housings=cached(housings)
    hits=[];checks=0;min_gap=float('inf');min_gap_pair=None
    for (a,s,sb),(b,t,tb) in itertools.combinations(parts,2):
        if a.rsplit(':',1)[0]==b.rsplit(':',1)[0]:continue
        checks+=1;v=common_if_needed(s,sb,t,tb)
        if v>h.TOL:hits.append([a,b,v])
        if a.endswith(':metal') and b.endswith(':metal') and box_distance(sb,tb)<min_gap:
            d=s.distance(t)
            if d<min_gap:min_gap=d;min_gap_pair=[a,b]
    external=[]
    for a,s,sb in parts+housings:
        for b,t,tb in obstacles:
            v=common_if_needed(s,sb,t,tb)
            if v>h.TOL:external.append([a,b,v])
    housing_hits=[]
    for a,s,sb in parts:
        for b,t,tb in housings:
            v=common_if_needed(s,sb,t,tb)
            if v>h.TOL:housing_hits.append([a,b,v])
    return {'interContactMaterialChecks':checks,'interContactHits':hits,'minMetalGapMm':min_gap,'nearestMetalPair':min_gap_pair,'mountAndEnvelopeChecks':len(parts+housings)*len(obstacles),'mountAndEnvelopeHits':external,'housingMaterialChecks':len(parts)*len(housings),'housingMaterialHits':housing_hits}


def route_screen(pins,parts,housings):
    obstacles=cached(mount_obstacles()+housings+parts)
    templates={(s,d):bend(s,d) for s,d in itertools.product((-1,1),('up','down','+Y','-Y'))}
    vertical=c.bend_shape()
    templates.update({(0,d):vertical.rotate((0,0,0),(0,0,1),angle).translate((0,0,h.HEIGHT)) for d,angle in (('+X',0),('+Y',90),('-X',180),('-Y',270))})
    template_bounds={key:bounds(s) for key,s in templates.items()}
    result=[]
    for p in pins:
        directions=[];side=p['side'];origin=p['origin'];own=f"{p['ref']}:{p['pin']}:"
        for d in ('up','down','+Y','-Y') if side else ('+X','+Y','-X','-Y'):
            key=side,d;bb=tuple(v+origin[i%3] for i,v in enumerate(template_bounds[key]));hits=[];shape=None
            if bb[0]< -25-h.TOL or bb[3]>25+h.TOL or bb[1]< -38-h.TOL or bb[4]>38+h.TOL or bb[2]<2-h.TOL or bb[5]>44+h.TOL:hits.append(['case_inner_envelope'])
            for name,obstacle,ob in obstacles:
                if name.startswith(own) or not broad_overlap(bb,ob):continue
                if shape is None:shape=templates[key].translate(origin)
                v=common_if_needed(shape,bb,obstacle,ob)
                if v>h.TOL:hits.append([name,v])
            directions.append({'direction':d,'hits':hits})
        result.append({'ref':p['ref'],'pin':p['pin'],'mode':'horizontal' if side else 'vertical','exit':[origin[0]+side*STUB_END,origin[1],origin[2]+(AXIS_Z if side else h.HEIGHT)],'clearDirections':[d['direction'] for d in directions if not d['hits']],'directions':directions})
    return result


def export_group(shapes,path,instances=None):
    compound=cq.Compound.makeCompound(shapes)
    if instances is None:
        cq.exporters.export(compound,str(path))
    else:
        assembly=cq.Assembly(name=path.stem)
        for name,shape,origin in instances:assembly.add(shape,name=name,loc=cq.Location(cq.Vector(*origin)))
        assembly.export(str(path))
    restored=cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
    if not restored.isValid() or len(restored.Solids())!=len(shapes) or abs(compound.Volume()-restored.Volume())>1e-5:raise ValueError('STEP roundtrip '+str(path))
    expected=sorted(tuple(round(v,5) for v in bounds(s)) for s in shapes)
    actual=sorted(tuple(round(v,5) for v in bounds(s)) for s in restored.Solids())
    if expected!=actual:raise ValueError('STEP placement changed '+str(path))
    return {'solids':len(shapes),'placementBoundsVerified':True,'volumeMm3':compound.Volume(),'roundtripVolumeDeltaMm3':abs(compound.Volume()-restored.Volume())}


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--out',type=Path,required=True);a=parser.parse_args();a.out.mkdir(parents=True,exist_ok=False)
    pins,parts,housings=build_assembly();static=static_screen(parts,housings);housing=housing_screen();routes=route_screen(pins,parts,housings);models={}
    templates={side:local_parts(side) for side in (-1,0,1)}
    for kind in ('metal','copper','insulation'):
        name='REMOTE_36_terminal_'+kind+'_candidate.step';models[name]=export_group([s for n,s in parts if n.endswith(':'+kind)],a.out/name,[(p['ref']+'_'+str(p['pin']),templates[p['side']][kind],p['origin']) for p in pins])
    name='REMOTE_side_exit_socket_housings_candidate.step';models[name]=export_group([s for n,s in housings],a.out/name)
    if static['interContactHits'] or static['mountAndEnvelopeHits'] or static['housingMaterialHits'] or any(x['hits'] or x['sampledCapMotionHits'] or x['minStopCommonMm3']<=h.TOL or any(w['missingWitnessVolumeMm3']>h.TOL for w in x['partitionWitnesses']) for x in housing):raise ValueError('Static candidate validation failed')
    report={'stage':'5.5.17.4.4','baselineCommit':BASELINE,'status':'candidate_release_blocked','cadquery':cq.__version__,'sourceHashesVerifiedLocally':verify_sources(Path(__file__).resolve().parent),'sourceContractHashes':SOURCE_SHA,'pins':pins,'models':models,'static':static,'housing':housing,'routes':routes,'blockedPins':[{'ref':p['ref'],'pin':p['pin']} for p in routes if not p['clearDirections']],'sideContactContinuity':c.continuity(side_termination()),'limits':['Reconstructed conservative support prisms, insert and washer geometry, screw and module envelopes; not full STEP imports','Individual directions, no simultaneous routes; screen includes new side housings and all contact bodies','Open lateral slots and relocated lock tongues are unqualified; body side wall openings are intentional; no fully enclosed insulation barrier at lateral exits; no material strength, insulation safety, crimp force or electrical qualification','No electrical or spatial preview changes; no full checkout, DRC or ERC']}
    (a.out/'remote_stage_5_5_17_4_4_report.json').write_text(json.dumps(report,indent=2)+'\n')

if __name__=='__main__':main()
