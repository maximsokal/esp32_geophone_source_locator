import argparse
import itertools
import hashlib
import json
import math
from pathlib import Path

import cadquery as cq
import generate_remote_socket_housing as h

BRIDGE_START = 6.12
CORE_START = 6.30
JACKET_START = 6.92
CRIMP_END = 7.52
WIRE_END = 8.6
CORE_RADIUS = .16
WING_WALL = .08
DEFAULT_JACKET = .70
BEND_RADIUS = 3.0
STRAIGHT_EXIT = .5
BASELINE = 'c2c116434879e38abd125a76e0d2ea6ad205562f'


def cylinder(radius,z0,z1):
    return cq.Solid.makeCylinder(radius,z1-z0,cq.Vector(0,0,z0))


def barrel(inner,outer,z0,z1):
    ring=cylinder(outer,z0,z1).cut(cylinder(inner,z0-.01,z1+.01))
    wing_a=ring.intersect(h.box(-outer-.01,0,z0-.01,outer+.01,outer+.01,z1+.01))
    wing_b=ring.intersect(h.box(-outer-.01,-outer-.01,z0-.01,outer+.01,0,z1+.01))
    return h.one(wing_a.fuse(wing_b))


def spine(radius):
    xz=[(-.25,6.76),(-.18,6.76),(-.18,6.82),(-radius-.005,JACKET_START),(-radius-.005,6.98),(-radius-.075,6.98),(-radius-.075,JACKET_START),(-.25,6.82)]
    pts=[cq.Vector(x,-.06,z) for x,z in xz]
    return cq.Solid.extrudeLinear(cq.Wire.makePolygon(pts+[pts[0]]),[],cq.Vector(0,.12,0))


def build_termination(jacket_diameter=DEFAULT_JACKET,pin_width=.64):
    if not math.isfinite(jacket_diameter) or not .60<=jacket_diameter<=.85:
        raise ValueError('Invalid jacket diameter')
    if not math.isfinite(pin_width) or not .63<=pin_width<=.65:
        raise ValueError('Invalid pin width')
    radius=jacket_diameter/2
    neck=[h.box(.35,-.15,5.60,.44,.15,6.14),h.box(-.44,-.15,5.60,-.35,.15,6.14)]
    bridge=h.box(-.44,-.37,BRIDGE_START,.44,.37,CORE_START)
    core_crimp=barrel(CORE_RADIUS,.26,6.28,6.82)
    jacket_crimp=barrel(radius,radius+WING_WALL,JACKET_START,CRIMP_END)
    metal=h.one(h.build_contact(pin_width/2).fuse(*neck,bridge,core_crimp,spine(radius),jacket_crimp))
    copper=cylinder(CORE_RADIUS,CORE_START,WIRE_END)
    insulation=h.one(cylinder(radius,JACKET_START,WIRE_END).cut(cylinder(CORE_RADIUS,JACKET_START-.01,WIRE_END+.01)))
    return {'metal':metal,'copper':copper,'insulation':insulation}


def continuity(parts):
    metal,copper=parts['metal'],parts['copper']
    united=h.one(metal.fuse(copper))
    area=(metal.Area()+copper.Area()-united.Area())/2
    if h.overlap(metal,copper)>h.TOL or not math.isfinite(area) or area<=h.TOL:
        raise ValueError('Missing geometric metal-to-copper contact')
    return {'unionSolids':len(united.Solids()),'interfaceAreaMm2':area,'unionVolumeMm3':united.Volume(),'status':'geometry_only_not_electrical_resistance'}


def pin_screen(parts,width=.64,depth=6.1):
    pin=h.make_pin(width,depth)
    return {'metalPinOverlapMm3':h.overlap(parts['metal'],pin),'copperPinOverlapMm3':h.overlap(parts['copper'],pin),'metalPinDistanceMm':parts['metal'].distance(pin),'tipBridgeGapMm':BRIDGE_START-depth}


def check_fit(diameter=DEFAULT_JACKET):
    parts=build_termination(diameter)
    base,cap,locks=h.build_housing(1,2)
    objects=[('base',base),('cap',cap)]+[(f'lock{i}',s) for i,s in enumerate(locks)]
    hits=[]
    for name,s in parts.items():
        for other,t in objects:
            volume=h.overlap(s,t)
            if volume>h.TOL:hits.append({'a':name,'b':other,'commonMm3':volume})
    upper_width=max(.88,diameter+2*WING_WALL)
    motion=[]
    for delta in (.05,.15,.3,.5,.7,1.0,1.3,1.6,2.,2.8):
        moved=cap.translate((0,0,delta))
        for name,s in parts.items():
            volume=h.overlap(s,moved)
            if volume>h.TOL:motion.append({'liftMm':delta,'part':name,'commonMm3':volume})
    chamber=h.square_void(0,0,h.CHAMBER,h.CHAMBER_START,h.HEIGHT)
    clip=h.box(-1,-1,h.CHAMBER_START,1,1,h.HEIGHT)
    crimp=parts['metal'].intersect(clip)
    crimp_outside=crimp.Volume()-h.overlap(crimp,chamber)
    return {'jacketMm':diameter,'staticFit':not hits and crimp_outside<=h.TOL,'staticHits':hits,'crimpOutsideChamberMm3':crimp_outside,'crimpLengthMm':CRIMP_END-h.CHAMBER_START,'minNominalApertureClearanceMm':h.APERTURE-upper_width,'capPassage':upper_width<=h.APERTURE and not motion,'capMotionHits':motion,'capMotionSampleCount':10,'capPassageProofScope':'Centered upper termination envelope fits aperture; sampled straight cap motion, not full harness insertion'}


def check_adjacent(diameter=DEFAULT_JACKET):
    parts=build_termination(diameter)
    cells=[(f'{i},{j}',{n:s.translate((i*h.PITCH,j*h.PITCH,0)) for n,s in parts.items()}) for i,j in itertools.product(range(2),range(6))]
    hits=[];gaps=[]
    for (a,sa),(b,sb) in itertools.combinations(cells,2):
        gaps.append(sa['metal'].distance(sb['metal']))
        for na,pa in sa.items():
            for nb,pb in sb.items():
                v=h.overlap(pa,pb)
                if v>h.TOL:hits.append({'a':a+':'+na,'b':b+':'+nb,'commonMm3':v})
    return {'checkedPairs':len(gaps),'materialPairChecks':len(gaps)*9,'minMetalGapMm':min(gaps),'hits':hits}


def tolerance_stack():
    bands={'aperture':(.90,.94),'jacket':(.68,.72),'wall':(.075,.085),'bridge_width':(.87,.89),'bridge_start':(6.11,6.13),'pin_tip':(5.9,6.1),'height':(7.58,7.62),'crimp_end':(7.50,7.54),'chamber':(1.63,1.67)}
    values=[]
    for v in itertools.product(*bands.values()):
        p=dict(zip(bands,v));width=max(p['bridge_width'],p['jacket']+2*p['wall'])
        values.append((p['aperture']-width,p['bridge_start']-p['pin_tip'],p['height']-p['crimp_end'],p['chamber']-width))
    keys=('minApertureClearanceMm','minPinTipGapMm','minChamberTopGapMm','minChamberWidthClearanceMm')
    return {'corners':len(values),'assumedBandsMm':bands,**{k:min(v[i] for v in values) for i,k in enumerate(keys)}}


def bend_shape(diameter=DEFAULT_JACKET):
    r=BEND_RADIUS;s=STRAIGHT_EXIT
    origin=cq.Vector(0,0,0);start=cq.Vector(0,0,s);mid=cq.Vector(r*(1-math.sqrt(.5)),0,s+r*math.sqrt(.5));end=cq.Vector(r,0,s+r)
    path=cq.Wire.assembleEdges([cq.Edge.makeLine(origin,start),cq.Edge.makeThreePointArc(start,mid,end)])
    profile=cq.Wire.makeCircle(diameter/2,origin,cq.Vector(0,0,1))
    return h.one(cq.Solid.sweep(profile,[],path,True,False))


def socket_centers():
    patterns=((2,6),(1,6),(1,6),(1,2),(5,1),(5,1))
    for (ref,b),(cols,rows) in zip(h.SOCKETS,patterns):
        for row,col in itertools.product(range(rows),range(cols)):
            yield ref,row*cols+col+1,(b[0]+1.25+col*h.PITCH,b[1]+1.25+row*h.PITCH,b[2]+h.HEIGHT)


def side_exit_screen():
    obstacles=h.mount_shapes()+[(n,h.box(*b)) for n,b in h.MODULES.items()]
    obstacles.extend((ref,h.box(*b[:5],b[2]+h.HEIGHT)) for ref,b in h.SOCKETS)
    obstacles=[(name,obstacle,obstacle.BoundingBox()) for name,obstacle in obstacles]
    bend=bend_shape();result=[]
    variants={label:bend.rotate((0,0,0),(0,0,1),angle) for label,angle in (('+X',0),('+Y',90),('-X',180),('-Y',270))}
    variant_bounds={label:shape.BoundingBox() for label,shape in variants.items()}
    for ref,pin,origin in socket_centers():
        choices=[]
        for label,shape in variants.items():
            q=variant_bounds[label]
            lo=(q.xmin+origin[0],q.ymin+origin[1],q.zmin+origin[2]);hi=(q.xmax+origin[0],q.ymax+origin[1],q.zmax+origin[2])
            hits=[];candidate=None
            for name,obstacle,b in obstacles:
                if any(min(a,c)-max(d,e)<=1e-7 for a,c,d,e in zip(hi,(b.xmax,b.ymax,b.zmax),lo,(b.xmin,b.ymin,b.zmin))):continue
                if candidate is None:candidate=shape.translate(origin)
                v=candidate.intersect(obstacle).Volume()
                if not math.isfinite(v) or v < -h.TOL:raise ValueError('Invalid bend intersection')
                if v>h.TOL:hits.append({'obstacle':name,'commonMm3':v})
            if lo[0]< -25-h.TOL or hi[0]>25+h.TOL or lo[1]< -38-h.TOL or hi[1]>38+h.TOL or hi[2]>44+h.TOL:
                hits.append({'obstacle':'case_inner_envelope'})
            choices.append({'direction':label,'hits':hits})
        result.append({'ref':ref,'pin':pin,'originMm':origin,'directions':choices,'clearDirections':[v['direction'] for v in choices if not v['hits']]})
    return result


def source_hashes():
    expected={'generate_remote_socket_housing.py':'88da9fe3ebfbb9b08b80d88b7a8ffb4078ff8160','generate_remote_terminal_sleeve.py':'655a641ccd461cbdce2051ee70845898c4993adb'}
    root=Path(__file__).resolve().parent
    actual={}
    for name,sha in expected.items():
        data=(root/name).read_bytes()
        actual[name]=hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
        if actual[name]!=sha:raise ValueError('Source changed: '+name)
    return actual


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--out',type=Path,required=True);args=parser.parse_args()
    args.out.mkdir(parents=True,exist_ok=False)
    parts=build_termination();models={}
    names={'metal':'REMOTE_spring_terminal_crimp_candidate','copper':'REMOTE_terminal_copper_core_candidate','insulation':'REMOTE_terminal_wire_insulation_candidate'}
    for key,s in parts.items():
        name=names[key];h.export_checked(s,args.out/(name+'.step'));models[name]={'volumeMm3':s.Volume(),'solids':len(s.Solids())}
    pairs=[{'a':a,'b':b,'commonMm3':h.overlap(parts[a],parts[b]),'distanceMm':parts[a].distance(parts[b])} for a,b in itertools.combinations(parts,2)]
    nominal=check_fit();thick=check_fit(.8);adjacent=check_adjacent();bends=side_exit_screen();tol=tolerance_stack()
    if not nominal['staticFit'] or not nominal['capPassage'] or thick['capPassage'] or adjacent['hits'] or any(p['commonMm3']>h.TOL or p['distanceMm']>h.TOL for p in pairs) or any(v<=0 for k,v in tol.items() if k.startswith('min')):
        raise ValueError('Candidate checks blocked')
    report={'stage':'5.5.17.4.3','baselineCommit':BASELINE,'status':'geometry_candidate_release_blocked','cadquery':cq.__version__,'sourceBlobSha':source_hashes(),'dimensions':{'coreDiameterMm':CORE_RADIUS*2,'jacketDiameterMm':DEFAULT_JACKET,'wingWallMm':WING_WALL,'conductorWingLengthMm':.54,'conductorContactLengthMm':.52,'insulationWingLengthMm':CRIMP_END-JACKET_START,'strippedLengthMm':JACKET_START-CORE_START,'bridgeStartMm':BRIDGE_START,'metalTopMm':CRIMP_END,'bendRadiusMm':BEND_RADIUS,'straightExitMm':STRAIGHT_EXIT},'models':models,'materialPairs':pairs,'continuity':continuity(parts),'pin':pin_screen(parts),'fit':nominal,'thickerJacketFit':thick,'adjacent':adjacent,'tolerance':tol,'sideExit':{'screenedPins':len(bends),'directions':len(bends)*4,'pinsWithClearDirection':sum(bool(x['clearDirections']) for x in bends),'clearDirections':sum(len(x['clearDirections']) for x in bends),'blockedPins':[{'ref':x['ref'],'pin':x['pin']} for x in bends if not x['clearDirections']],'results':bends},'limits':['Ideal fused closed crimp wing envelope, no metal deformation, strands, seam, pull-off or resistance validation','Assumed thin jacket, not selected cable SKU or vendor terminal; compact axial lengths are not qualified','Centered cap clearance and sampled motion only, no complete harness sequence or lock pin retention','Single-wire external 90-degree bend screen against reconstructed obstacles only; no simultaneous wire routes or actual STEP assembly','Direct lateral opening inside chamber would interrupt existing housing walls and is not implemented','No PCB or spatial assembly changes; do not fabricate or energize']}
    (args.out/'remote_stage_5_5_17_4_3_report.json').write_text(json.dumps(report,indent=2)+'\n')


if __name__=='__main__':
    main()
