"""Continuous centerline-set distance screen for two exact planar U-shaped JGE1 extensions.

A centerline swept by the specified lift is an edge or a planar face. Every
material point is at most r from that set. This is a conservative clearance
certificate for the specific idealized deformation; not wire dynamics, terminal
engagement or the complete assembly. Foreign bodies remain rigid.
"""
import argparse
import json
import math
import sys
from pathlib import Path
import cadquery as cq
OUT=Path(__file__).resolve().parent
root=OUT.parent.parent/'kicad/esp32_geophone_source_locator'
sys.path.insert(0,str(root))
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m

MAX_LIFT=6.1
ENVELOPE_RADIUS=.35
EPS=1e-6


def family(record,h):
    if record[1]!='U' or record[-1][1]!=0 or record[-1][2]!=[0,0,1] or not 0<=h<=6.1:raise ValueError('Unsupported route or lift')
    rec=json.loads(json.dumps(record));rec[2][2]+=h;rec[-1][0]-=h/2
    es,t=w.path_edges(rec);old,_=w.path_edges(record)
    if abs(sum(e.Length() for e in es)-sum(e.Length() for e in old))>w.TOL:raise ValueError('Length drift')
    if any(abs(e.radius()-3)>w.TOL for e in es if e.geomType()=='CIRCLE'):raise ValueError('Radius drift')
    return es,t

def swept_centerline(record):
    if record[1]!='U' or record[-1][1]!=0 or record[-1][2]!=[0,0,1]:
        raise ValueError('Not a simple vertical U route')
    initial,_=family(record,0)
    final,_=family(record,MAX_LIFT)
    # A zero horizontal line at exactly 2R is unsupported; fail closed.
    if [e.geomType() for e in initial]!=['LINE','CIRCLE','LINE','CIRCLE','LINE'] or len(final)!=5:
        raise ValueError('Unsupported U segmentation')
    up=cq.Vector(0,0,MAX_LIFT/2)
    sets=[]
    # Start line shrinks and its lower endpoint moves twice as far as its upper.
    # End line extends upward; the swept unions are exactly the longer line.
    for i in (0,4):
        a,b=initial[i],final[i]
        for e in (a,b):
            if abs(abs(e.tangentAt(0).normalized().z)-1)>EPS:
                raise ValueError('Nonvertical leg')
        pts=[e.positionAt(t) for e in (a,b) for t in (0.,1.)]
        if max(math.hypot(p.x-pts[0].x,p.y-pts[0].y) for p in pts)>EPS:
            raise ValueError('Leg projection drift')
        sets.append((f'leg:{i}',cq.Edge.makeLine(min(pts,key=lambda p:p.z),max(pts,key=lambda p:p.z))))
    for i in (1,2,3):
        a,b=initial[i],final[i]
        if max((a.positionAt(t)+up-b.positionAt(t)).Length for t in (0.,.25,.5,.75,1.))>EPS:
            raise ValueError('Bridge not translated rigidly')
        start,end=a.positionAt(0),a.positionAt(1)
        if math.hypot(end.x-start.x,end.y-start.y)<EPS:
            raise ValueError('Degenerate horizontal sweep')
        # OCCT planar face bounded by the exact source and lifted curve,
        # joined at the two endpoints. A quarter-circle is monotonic along
        # the horizontal direction, so the swept set fills this face.
        moved=a.translate(up)
        wire=cq.Wire.assembleEdges([a,cq.Edge.makeLine(end,end+up),moved,cq.Edge.makeLine(start+up,start)])
        face=cq.Face.makeFromWires(wire)
        if not face.isValid() or face.Area()<=0:
            raise ValueError('Invalid swept face')
        sets.append((f'bridge:{i}',face))
    # The fixed bare tip is bounded by the same conservative .35 envelope.
    # Exact pin target must lie along the -Z terminal tangent.
    end=initial[-1].positionAt(1)
    target=cq.Vector(*record[4]);axis=initial[-1].tangentAt(1).normalized()
    bare=(target-end).dot(axis)
    if bare<=EPS or abs(axis.z+1)>EPS:
        raise ValueError('Invalid bare tip')
    sets.append(('bare',cq.Edge.makeLine(end,end+axis*bare)))
    return sets


def bbox_gap(a,b):
    return math.sqrt(sum(max(0.,a[i]-b[i+3],b[i]-a[i+3])**2 for i in range(3)))


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--group',choices=['wires','case'],required=True);args=ap.parse_args()
    f=root/'contacts_fixture.json'
    if w.git_blob(f)!=w.FIXTURE_SHA:raise ValueError('Fixture identity drift')
    records=[r for r in json.loads(f.read_text())['routes'] if r[0].startswith('JGE1:')]
    if len(records)!=2:raise ValueError('Missing JGE1 routes')
    shapes=[(rec[0],name,s) for rec in records for name,s in swept_centerline(rec)]
    if args.group=='wires':
        p=root/m.MECH/'REMOTE_xiao_V21R_restored_routes_candidate.step';sha='134002d2fc11e28b8c8c9fbc6f7548de02c49742';count=68;skip={24,25,55,56};gap=.1
    else:
        p=OUT.parent/'root_and_access/REMOTE_V24R_case_with_axial_stops_candidate.step';sha='d90683e46425383e2b774ddabddba484b9eb6335';count=1;skip=set();gap=0.
    if w.git_blob(p)!=sha:raise ValueError('STEP identity drift')
    solids=cq.importers.importStep(str(p)).val().Solids()
    if len(solids)!=count:raise ValueError('Solid count drift')
    report={'status':'continuous_centerline_envelope_screen_only','sourceFixtureBlob':w.FIXTURE_SHA,'foreignGroup':args.group,'foreignBlob':sha,'sourceBodyCount':count,'excludedIndices':sorted(skip),'requiredClearanceMm':gap,'liftRangeMm':[0,MAX_LIFT],'envelopeRadiusMm':ENVELOPE_RADIUS,'checks':0,'nativeChecks':0,'unresolved':[],'minCertifiedGapMm':None,'complete':False,'fullAssemblyVerified':False}
    dest=OUT/f'jge_continuous_{args.group}.json'
    def save():dest.write_text(json.dumps(report,indent=2)+'\n')
    save();boxes=[w.bbox(s) for s in solids];validated=set();print('LOADED',args.group,len(solids),flush=True)
    for pin,name,s in shapes:
        bb=w.bbox(s)
        for i,t in enumerate(solids):
            if i in skip:continue
            report['checks']+=1;d=bbox_gap(bb,boxes[i]);kind='aabb'
            if d<ENVELOPE_RADIUS+gap+EPS:
                if i not in validated:
                    if not t.isValid() or t.Volume()<=0:raise ValueError('Invalid obstacle')
                    validated.add(i)
                report['nativeChecks']+=1;save()
                d=s.distance(t);kind='native'
            if not math.isfinite(d) or d<0:raise ValueError('Invalid distance')
            clearance=d-ENVELOPE_RADIUS-EPS
            if clearance<gap:
                report['unresolved'].append({'pin':pin,'segment':name,'obstacleIndex':i,'centerlineSetDistanceMm':d,'gapLowerBoundMm':clearance,'method':kind})
            else:
                old=report['minCertifiedGapMm'];report['minCertifiedGapMm']=clearance if old is None else min(old,clearance)
        save();print(pin,name,'checks',report['checks'],'near',report['nativeChecks'],'unresolved',len(report['unresolved']),flush=True)
    report['complete']=True;report['certified']=not report['unresolved'];save();print(json.dumps(report),flush=True)
if __name__=='__main__':main()
