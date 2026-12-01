import argparse
import hashlib
import itertools
import json
import math
from pathlib import Path
import cadquery as cq

FIXTURE_SHA='ab89a790af75fee9a4081bcecc6b25803dc6fb24'
SENSOR_SHA='5df54864198828d5982f34bb9cd6f7064b8b32a3'
BMP_SHA='92ab47ed290516a9943344f73e52953e861265fb'
XIAO_SHA='af693d8075a3d132eb413e131d9fc978fd4036f3'
TOL=1e-6
R=3.
DIRS=[(1,0,0),(-1,0,0),(0,1,0),(0,-1,0),(0,0,1),(0,0,-1)]
EXPECTED={f'JB1:{i}' for i in range(1,7)}|{'JG1:2','JG1:3','JGE1:1','JGE1:2'}


def git_blob(path):
    data=path.read_bytes()
    return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()


def one(s):
    s=s.clean()
    if len(s.Solids())!=1 or not s.isValid() or s.Volume()<=0:raise ValueError('Invalid single solid')
    return s


def load_step(path,sha,count):
    if git_blob(path)!=sha:raise ValueError('STEP changed: '+str(path))
    s=cq.importers.importStep(str(path)).val();parts=s.Solids()
    if not s.isValid() or len(parts)!=count or any(not t.isValid() or t.Volume()<=0 for t in parts):raise ValueError('Invalid source STEP')
    return parts


def line(edges,a,b):
    if (b-a).Length>1e-7:edges.append(cq.Edge.makeLine(a,b))
    return b


def arc(edges,a,t,q):
    b=a+(t+q)*R;m=a+t*(R*math.sqrt(.5))+q*(R*(1-math.sqrt(.5)))
    e=cq.Edge.makeThreePointArc(a,m,b)
    if abs(e.radius()-R)>TOL:raise ValueError('Bad radius')
    edges.append(e);return b


def path_edges(record):
    key,kind,start,end,target,pin,group,params=record
    a=cq.Vector(*start);e=cq.Vector(*end);edges=[]
    if kind=='U':
        lead,prefix,tangent=params;t=cq.Vector(*tangent);initial=t
        if prefix:
            a=line(edges,a,a+t*prefix);q=cq.Vector(-1,0,0);a=arc(edges,a,t,q);t=q
        diff=e-a;axial=diff.dot(t);v=diff-t*axial;d=v.Length
        if d<2*R-1e-7 or lead<max(.1,axial+.1)-1e-7:raise ValueError('No U bend room')
        q=v.normalized();a=line(edges,a,a+t*lead);a=arc(edges,a,t,q);a=line(edges,a,a+q*(d-2*R));a=arc(edges,a,q,t*-1);line(edges,a,e)
    elif kind=='grid':
        initial=cq.Vector(*DIRS[params[0][3]])
        for typ,p,q,d0,d1 in params:
            p,q=cq.Vector(*p),cq.Vector(*q)
            if (a-p).Length>TOL:raise ValueError('Discontinuous segment')
            if typ=='line':a=line(edges,p,q)
            elif typ=='arc':a=arc(edges,p,cq.Vector(*DIRS[d0]),cq.Vector(*DIRS[d1]))
            else:raise ValueError('Unknown segment')
            if (a-q).Length>TOL:raise ValueError('Wrong arc end')
    else:raise ValueError('Unknown path')
    if not edges or (edges[-1].positionAt(1)-e).Length>TOL:raise ValueError('Wrong endpoint')
    for a,b in zip(edges,edges[1:]):
        if (a.positionAt(1)-b.positionAt(0)).Length>TOL or (a.tangentAt(1).normalized()-b.tangentAt(0).normalized()).Length>TOL:raise ValueError('Non-tangent joint')
    return edges,initial


def sweep(edges,start,tangent,radius):
    return one(cq.Solid.sweep(cq.Wire.makeCircle(radius,start,tangent),[],cq.Wire.assembleEdges(edges),True,False))


def bbox(s):
    b=s.BoundingBox();return (b.xmin,b.ymin,b.zmin,b.xmax,b.ymax,b.zmax)


def bbox_gap(a,b):
    p,q=bbox(a),bbox(b)
    return math.sqrt(sum(max(0.,p[i]-q[i+3],q[i]-p[i+3])**2 for i in range(3)))


def common(a,b):
    p,q=bbox(a),bbox(b)
    if any(min(p[i+3],q[i+3])-max(p[i],q[i])<=1e-7 for i in range(3)):return 0.
    return a.intersect(b).Volume()


def match_shape(expected,pool):
    match=[i for i,s in enumerate(pool) if max(abs(a-b) for a,b in zip(bbox(s),bbox(expected)))<TOL and abs(s.Volume()-expected.Volume())<TOL and abs(common(s,expected)-expected.Volume())<TOL]
    if len(match)!=1:raise ValueError('Missing or ambiguous contact body')
    return pool.pop(match[0])


def join_contact(core,tip):
    if core.distance(tip)>TOL or common(core,tip)>TOL:raise ValueError('Invalid contact interface')
    joined=one(core.fuse(tip))
    if abs(joined.Volume()-core.Volume()-tip.Volume())>TOL:raise ValueError('Contact volume mismatch')
    return joined


def integrate(fixture,sensor_step,bmp_step,xiao_step):
    if git_blob(fixture)!=FIXTURE_SHA:raise ValueError('Route fixture changed')
    records=json.loads(fixture.read_text())['routes']
    if len(records)!=10 or {r[0] for r in records}!=EXPECTED:raise ValueError('Unexpected wire identities')
    sensor=load_step(sensor_step,SENSOR_SHA,4);bmp=load_step(bmp_step,BMP_SHA,12);xiao=load_step(xiao_step,XIAO_SHA,22)
    parts={};groups={};report=[]
    for record in records:
        key,_,start,end,target,pin,_,_=record;edges,t=path_edges(record);start,end,target=map(lambda p:cq.Vector(*p),(start,end,target));axis=edges[-1].tangentAt(1).normalized()
        length=sum(e.Length() for e in edges);bare=(target-end).dot(axis)+(.3 if key.startswith('JB1:') else 0.)
        if bare<=TOL:raise ValueError('Nonpositive bare extension')
        outer=sweep(edges,start,t,.35);core=sweep(edges,start,t,.16);jacket=one(outer.cut(core))
        expected=cq.Solid.makeCylinder(.16,bare,end,axis);pool=bmp if key.startswith('JB1:') else sensor
        tip=match_shape(expected,pool);joined=join_contact(core,tip)
        if common(joined,jacket)>TOL or abs(outer.Volume()-core.Volume()-jacket.Volume())>TOL:raise ValueError('Invalid insulation partition')
        parts[key+':copper']=joined;parts[key+':insulation']=jacket;group=[joined,jacket]
        if key.startswith('JB1:'):
            solder=match_shape(cq.Solid.makeCylinder(.60,.3,target,axis).cut(expected),pool)
            join_contact(joined,solder);parts[key+':solder_candidate']=solder;group.append(solder)
        groups[key]=cq.Compound.makeCompound(group)
        report.append({'id':key,'pin':pin,'lengthMm':length+bare,'bareLengthMm':bare,'arcCount':sum(e.geomType()=='CIRCLE' for e in edges),'coreSolids':len(joined.Solids()),'status':'continuous_candidate_from_prior_launch_not_qualified'})
    if sensor or bmp:raise ValueError('Unused contact bodies')
    pairs=[]
    for (k,a),(q,b) in itertools.combinations(groups.items(),2):
        gap=a.distance(b)
        if gap<.1-TOL or common(a,b)>TOL:raise ValueError('Wire pair conflict '+k+' '+q)
        pairs.append({'a':k,'b':q,'gapMm':gap})
    checks=[]
    for k,s in groups.items():
        for i,t in enumerate(xiao):
            gap=bbox_gap(s,t)
            if gap<.1-TOL:gap=s.distance(t)
            if common(s,t)>TOL or gap<.1-TOL:raise ValueError('XIAO candidate conflict '+k+' '+str(i))
            checks.append(gap)
    return {'stage':'5.5.17.4.5.4','status':'integrated_sensor_wire_candidates_not_full_assembly','cadquery':cq.__version__,'routes':report,'wirePairChecks':len(pairs),'minimumWireGapMm':min(p['gapMm'] for p in pairs),'wirePairs':pairs,'xiaoCandidateChecks':len(checks),'minimumXiaoCandidateGapLowerBoundMm':min(checks),'qualifiedFullWires':0,'fullAssemblyVerified':False,'limits':['Source endpoints start at previous approach launch interfaces, prior terminal copper not imported','Exact prior contact STEP artifacts imported; reconstructed published approach paths','XIAO local revision candidate imported, not active complete assembly','No actual solder/metal plating, case, other launches, missing BMI routes or electrical verification']},parts


ROUNDTRIP_TOL=1e-5


def boundary_error(source,target):
    boundary=cq.Compound.makeCompound(target.Shells())
    worst=0.
    for edge in source.Edges():
        for fraction in (0.,.25,.5,.75,1.):
            point=edge.positionAt(fraction)
            distance=cq.Vertex.makeVertex(*point.toTuple()).distance(boundary)
            if not math.isfinite(distance):raise ValueError('Invalid boundary distance')
            worst=max(worst,distance)
            if worst>ROUNDTRIP_TOL:return worst
    return worst


def verify_roundtrip(parts,restored):
    pool=list(restored);records=[]
    if len(pool)!=len(parts) or any(not s.isValid() or len(s.Solids())!=1 for s in pool):raise ValueError('Invalid imported solids')
    for key,s in parts.items():
        candidates=[]
        for i,t in enumerate(pool):
            bd=max(abs(a-b) for a,b in zip(bbox(s),bbox(t)));vd=abs(s.Volume()-t.Volume())
            ad=abs(s.Area()-t.Area());cd=(s.Center()-t.Center()).Length
            if max(bd,vd,ad,cd)>ROUNDTRIP_TOL:continue
            ed=max(boundary_error(s,t),boundary_error(t,s))
            if ed<=ROUNDTRIP_TOL:candidates.append((i,bd,vd,ad,cd,ed))
        if len(candidates)!=1:raise ValueError('Missing or ambiguous imported body: '+key)
        i,bd,vd,ad,cd,ed=candidates[0];pool.pop(i)
        records.append({'id':key,'boundsErrorMm':bd,'volumeErrorMm3':vd,'areaErrorMm2':ad,'centroidErrorMm':cd,'sampledBoundaryErrorMm':ed})
    if pool:raise ValueError('Unexpected imported solids')
    return records


def main():
    p=argparse.ArgumentParser();p.add_argument('--fixture',type=Path,required=True);p.add_argument('--sensor-step',type=Path,required=True);p.add_argument('--bmp-step',type=Path,required=True);p.add_argument('--xiao-step',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    report,parts=integrate(a.fixture,a.sensor_step,a.bmp_step,a.xiao_step);a.out.mkdir(parents=True,exist_ok=False)
    shape=cq.Compound.makeCompound(list(parts.values()));path=a.out/'REMOTE_integrated_sensor_wires_candidate.step';cq.exporters.export(shape,str(path));restored=cq.importers.importStep(str(path)).val()
    if not restored.isValid() or len(restored.Solids())!=len(parts) or abs(restored.Volume()-shape.Volume())>1e-5:raise ValueError('STEP roundtrip failed')
    body_matches=verify_roundtrip(parts,restored.Solids())
    report['stepRoundtrip']={'solids':len(parts),'volumeMm3':shape.Volume(),'individualGeometryMatches':len(parts),'bodyMatches':body_matches,'gitBlob':git_blob(path)}
    (a.out/'remote_integrated_sensor_wires_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps({k:v for k,v in report.items() if k not in ('wirePairs','routes')},indent=2))

if __name__=='__main__':main()
