import argparse
import hashlib
import itertools
import json
import math
from pathlib import Path
import cadquery as cq
import generate_remote_wire_routes as g
import generate_remote_terminal_placement as p
import generate_remote_socket_housing as h

BASELINE='0ef3e19fc1d04342333a2ff6d1de6966c45132ca'
SOURCE_SHA={'generate_remote_wire_routes.py':'c0ce9784b342d0ac3c92c09c31ff710832d8da1a','generate_remote_terminal_placement.py':'e20541beffe5781eb2005e6af7cace1249ce2315','generate_remote_socket_housing.py':'88da9fe3ebfbb9b08b80d88b7a8ffb4078ff8160','generate_remote_terminal_crimp.py':'fa96832e418798bb22d72e80fc6457715d58c617','generate_remote_terminal_sleeve.py':'655a641ccd461cbdce2051ee70845898c4993adb','remote_stage_5_5_17_4_5_report.json':'386bfef4452a4552ae822d7e8f41e0de76b1b954'}
D=[cq.Vector(*v) for v in ((1,0,0),(-1,0,0),(0,1,0),(0,-1,0),(0,0,1),(0,0,-1))]
NETS=('REMOTE_LED_BLUE','REMOTE_LED_GREEN','REMOTE_LED_YELLOW','REMOTE_LED_RED','REMOTE_GND')


def blob(path):
    b=path.read_bytes();return hashlib.sha1(b'blob '+str(len(b)).encode()+b'\0'+b).hexdigest()


def verify_sources(root):
    for name,expected in SOURCE_SHA.items():
        if blob(root/name)!=expected:raise ValueError('Source changed: '+name)
    return SOURCE_SHA


def near(a,b):return (a-b).Length<1e-6


def build_route(record):
    pin=record['pin']
    if type(pin) is not int or not 1<=pin<=5:raise ValueError('Invalid pin')
    start=cq.Vector(11+2.54*(pin-1),34,16.1);end=cq.Vector(-5.08+2.54*(pin-1),19.5,32.7)
    previous,tangent=start,D[4];edges=[];arcs=0
    for seg in record['segments']:
        d0,d1=seg['d0'],seg['d1']
        if any(type(d) is not int or not 0<=d<6 for d in (d0,d1)):raise ValueError('Invalid direction')
        a,b=cq.Vector(*seg['a']),cq.Vector(*seg['b'])
        if not all(math.isfinite(v) for v in (*a.toTuple(),*b.toTuple())) or not near(a,previous) or not near(D[d0],tangent):raise ValueError('Discontinuous route or tangent')
        if seg['kind']=='line':
            if d0!=d1 or (b-a).Length<1e-6 or not near((b-a).normalized(),D[d0]):raise ValueError('Invalid straight segment')
            edge=cq.Edge.makeLine(a,b)
        elif seg['kind']=='arc':
            if abs(D[d0].dot(D[d1]))>1e-8 or not near(b,a+(D[d0]+D[d1])*3):raise ValueError('Invalid quarter circle')
            mid=a+D[d0]*(3*math.sqrt(.5))+D[d1]*(3*(1-math.sqrt(.5)))
            edge=cq.Edge.makeThreePointArc(a,mid,b)
            if abs(edge.radius()-3)>1e-6:raise ValueError('Radius changed')
            arcs+=1
        else:raise ValueError('Unknown segment kind')
        edges.append(edge);previous,tangent=b,D[d1]
    if not near(previous,end) or not near(tangent,D[5]):raise ValueError('Endpoint mismatch')
    path=cq.Wire.assembleEdges(edges)
    outer=h.one(cq.Solid.sweep(cq.Wire.makeCircle(.35,start,D[4]),[],path,True,False))
    core=h.one(cq.Solid.sweep(cq.Wire.makeCircle(.16,start,D[4]),[],path,True,False))
    jacket=h.one(outer.cut(core))
    if h.overlap(core,jacket)>h.TOL or abs(core.Volume()+jacket.Volume()-outer.Volume())>1e-5:raise ValueError('Material partition')
    return {'pin':pin,'net':NETS[pin-1],'lengthMm':path.Length(),'arcs':arcs,'outer':outer,'copper':core,'insulation':jacket}


def validate(contract,previous):
    if contract['radiusMm']!=3 or contract['indicatorGuardZmm']!=.6 or [x['pin'] for x in contract['routes']]!=list(range(1,6)):raise ValueError('Contract changed')
    routes=[build_route(r) for r in contract['routes']];pins,parts,housings=g.assembly();by=dict(parts)
    old=[(f"{r['key'][0]}:{r['key'][1]}:old_route",g.route_shape(r)) for r in previous['routes'] if r['key'][0] not in ('JL1','JL2')]
    if len(old)!=26:raise ValueError('Old route count')
    obs=g.obstacles(parts,housings)+p.cached(g.guide_parts()+old+[('indicator_solder_guard',h.box(-16,17.5,20.4,16,36.5,23.2))])
    pairs=[];interfaces=[];hits=[]
    for r in routes:
        i=r['pin'];s=r['outer'];bb=p.bounds(s)
        if any(bb[k]<(-25,-38,2)[k]-h.TOL or bb[k+3]>(25,38,44)[k]+h.TOL for k in range(3)):hits.append([i,'case_inner'])
        for name,t,tb in obs:
            v=p.common_if_needed(s,bb,t,tb)
            if v>h.TOL:hits.append([i,name,v])
        for ref in ('JL1','JL2'):
            for kind in ('copper','insulation'):
                a,b=by[f'{ref}:{i}:{kind}'],r[kind];union=a.fuse(b)
                if not union.isValid() or len(union.Solids())!=1 or h.overlap(a,b)>h.TOL:raise ValueError(f'Material interface {ref}:{i}:{kind}')
                interfaces.append([ref,i,kind])
    for a,b in itertools.combinations(routes,2):
        s,t=a['outer'],b['outer'];v=h.overlap(s,t);d=s.distance(t)
        pairs.append({'a':a['pin'],'b':b['pin'],'distanceMm':d,'commonMm3':v})
        if v>h.TOL or d<=h.TOL:hits.append([a['pin'],b['pin'],v])
    if hits:raise ValueError('Route collisions: '+json.dumps(hits))
    return routes,{'obstacles':len(obs),'staticChecks':len(obs)*5,'staticHits':hits,'pairChecks':len(pairs),'pairs':pairs,'minimumPairGapMm':min(x['distanceMm'] for x in pairs),'materialInterfaces':interfaces,'preservedInitialSegments':len(old)}


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();root=Path(__file__).resolve().parent
    verify_sources(root)
    routes,screen=validate(json.loads((root/'remote_interboard_route_contract.json').read_text()),json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text()))
    a.out.mkdir(parents=True,exist_ok=False);models={}
    for kind in ('copper','insulation'):
        name=f'REMOTE_JL1_JL2_wire_{kind}_candidate.step';models[name]=p.export_group([r[kind] for r in routes],a.out/name)
    data=[{k:v for k,v in r.items() if k not in ('outer','copper','insulation')} for r in routes]
    report={'stage':'5.5.17.4.5.2','baseline':BASELINE,'status':'partial_release_blocked','sourceHashes':SOURCE_SHA,'cadquery':cq.__version__,'routes':data,'totalCenterlineMm':sum(r['lengthMm'] for r in routes),'screen':screen,'models':models,'remainingPhysicalWires':26,'limits':['Five complete interboard wires between ideal crimp exits, 26 component-side wires still unverified','Replaces ten old JL launch segments, not additive','Reconstructed obstacles with 0.6 mm Z guard, not full STEP or populated PCB assembly','No production cut length, pullout, electrical resistance, or physical qualification']}
    (a.out/'remote_stage_5_5_17_4_5_2_report.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({k:report[k] for k in ('routes','totalCenterlineMm','screen','models')},indent=2))

if __name__=='__main__':main()
