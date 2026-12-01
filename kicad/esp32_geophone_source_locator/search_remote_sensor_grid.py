import argparse,heapq,itertools,json,math
from pathlib import Path
import numpy as np
import cadquery as cq
import generate_remote_sensor_approaches as g

DIRS=np.array([(1,0,0),(-1,0,0),(0,1,0),(0,-1,0),(0,0,1),(0,0,-1)],dtype=float)
RES=.25


def occupancy(region,items,wire_samples,source):
    lo=np.array(region[:3]);hi=np.array(region[3:]);dims=np.ceil((hi-lo)/RES).astype(int)+1;occ=np.zeros(dims,dtype=bool)
    def mark(a,b):
        a=np.maximum(0,np.ceil((np.array(a)-lo)/RES-1e-8).astype(int));b=np.minimum(dims-1,np.floor((np.array(b)-lo)/RES+1e-8).astype(int))
        if np.all(a<=b):occ[tuple(slice(x,y+1) for x,y in zip(a,b))]=True
    for name,shape in items:
        if name.startswith('REMOTE_JL1_JL2'):continue
        b=np.array(g.bb(shape));distance=np.linalg.norm(np.maximum(0,np.maximum(b[:3]-source,source-b[3:])))
        if name.startswith('REMOTE_36_terminal') and distance<1e-6:continue
        mark(b[:3]-.36,b[3:]+.36)
    for p in wire_samples:mark(p-.71,p+.71)
    return lo,occ


def samples(edges):
    return np.array([e.positionAt(i/n).toTuple() for e in edges for n in [max(1,math.ceil(e.Length()/.25))] for i in range(n+1)])


def old_samples(rec):
    a,b,m,c,d=[g.vec(rec[k]) for k in ('start','arcStart','arcMid','arcEnd','end')];edges=[];g.line(edges,a,b);edges.append(cq.Edge.makeThreePointArc(b,m,c));g.line(edges,c,d);return samples(edges)


def jl_samples(root):
    j=json.loads((root/'remote_interboard_route_contract.json').read_text());result=[]
    for r in j['routes']:
        edges=[]
        for s in r['segments']:
            a,b=g.vec(s['a']),g.vec(s['b'])
            if s['kind']=='line':g.line(edges,a,b)
            else:g.arc(edges,a,g.vec(DIRS[s['d0']]),g.vec(DIRS[s['d1']]))
        result.extend(samples(edges))
    return np.array(result)


def search(start,end,ds,de,region,items,wires):
    start=np.array(start);end=np.array(end);origin,occ=occupancy(region,items,wires,start)
    axes=[];lookup=[]
    for i in range(3):
        vals=sorted(set(round(float(b+n),6) for b in (start[i],end[i]) for n in range(-100,101) if region[i]+.35<=b+n<=region[i+3]-.35));axes.append(vals);lookup.append({v:j for j,v in enumerate(vals)})
    def index(p):
        try:return tuple(lookup[i][round(float(p[i]),6)] for i in range(3))
        except KeyError:return None
    si=index(start);ei=index(end)
    if si is None or ei is None:return None,0
    def free(points):
        z=np.rint((points-origin)/RES).astype(int)
        if np.any(z<0) or np.any(z>=occ.shape):return False
        return not occ[z[:,0],z[:,1],z[:,2]].any()
    def coord(s):return np.array([axes[i][s[i]] for i in range(3)])
    startstate=(*si,ds);goal=(*ei,de);dist={startstate:0.};prev={};queue=[(float(np.linalg.norm(end-start)),0.,startstate)];nodes=0
    while queue and nodes<90000:
        _,cost,s=heapq.heappop(queue)
        if cost>dist.get(s,math.inf)+1e-9:continue
        nodes+=1
        if s==goal:
            path=[]
            while s!=startstate:
                old,kind=prev[s];path.append((old,s,kind));s=old
            path.reverse();segments=[]
            for a,b,kind in path:
                av,bv=coord(a),coord(b)
                if kind=='line' and segments and segments[-1]['kind']=='line' and segments[-1]['d1']==a[3]:segments[-1]['b']=bv.tolist()
                else:segments.append({'kind':kind,'a':av.tolist(),'b':bv.tolist(),'d0':a[3],'d1':b[3]})
            return segments,nodes
        a=coord(s);d=s[3];t=DIRS[d];axis=d//2;sign=1 if d%2==0 else -1
        choices=[];idx=list(s[:3]);idx[axis]+=sign
        if 0<=idx[axis]<len(axes[axis]):
            q=coord(idx);length=float(np.linalg.norm(q-a));choices.append((tuple(idx)+(d,), 'line',length,np.linspace(a,q,max(2,math.ceil(length/.2)+1))[1:]))
        for nd,n in enumerate(DIRS):
            if abs(float(t@n))>.1:continue
            q=a+3*(t+n);idx=index(q)
            if idx is None:continue
            ang=np.linspace(0,math.pi/2,25)[1:];pts=a+3*np.sin(ang)[:,None]*t+3*(1-np.cos(ang))[:,None]*n
            choices.append((idx+(nd,),'arc',1.5*math.pi,pts))
        for ns,kind,l,pts in choices:
            nc=cost+l
            if nc>=dist.get(ns,math.inf)-1e-9 or not free(pts):continue
            dist[ns]=nc;prev[ns]=(s,kind);heur=float(np.linalg.norm(end-coord(ns)))
            heapq.heappush(queue,(nc+1.55*heur,nc,ns))
    return None,nodes


def build_segments(segs,start,tangent,radius=.35):
    edges=[]
    for s in segs:
        a,b=g.vec(s['a']),g.vec(s['b'])
        if s['kind']=='line':g.line(edges,a,b)
        else:
            e=g.arc(edges,a,g.vec(DIRS[s['d0']]),g.vec(DIRS[s['d1']]))
            if (e-b).Length>1e-6:raise ValueError('Arc end')
    return g.sweep(edges,g.vec(start),g.vec(tangent),radius),edges


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();root=a.root;a.out.mkdir(parents=True,exist_ok=False)
    prior=json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text());old={f"{r['key'][0]}:{r['key'][1]}":r for r in prior['routes'] if r['key'][0] not in ('JL1','JL2')};oldpts={k:old_samples(r) for k,r in old.items()};oldshapes={k:g.old_route(r) for k,r in old.items()};jl=jl_samples(root);items=g.imports(root)+g.module_obstacles()+g.mount_obstacles();selected={};blocked=[]
    # Solve constrained BMI group first; preserve all unresolved launches in the collision test.
    ep=g.endpoint_contract();specs=[]
    for ref,mod in zip(('JG1','JB1','JGE1'),ep['modules']):
        for i,pad in enumerate(mod['pads'],1):
            k=f'{ref}:{i}';start=old[k]['start'];p=pad['world'];ds=4 if ref=='JGE1' or ref=='JB1' and i in (1,6) else 1;de=5 if ref=='JGE1' else 0
            end=[p[0]-.5,p[1],p[2]] if ref=='JG1' else [19.5,p[1],p[2]] if ref=='JB1' else [p[0]+(.8 if p[0]>0 else -.8),p[1],36.1]
            region=(8,11,7,24,35,36) if ref=='JG1' else (6,-37,7,24,-13,36) if ref=='JB1' else (-19,-27,13,17,7,43.5)
            specs.append((k,start,end,ds,de,region,pad))
    for k,start,end,ds,de,region,pad in specs:
        ws=np.concatenate([jl]+[v for q,v in oldpts.items() if q!=k]+[r['samples'] for r in selected.values()]);segs,nodes=search(start,end,ds,de,region,items,ws)
        if not segs:blocked.append({'id':k,'reason':'finite_lattice_no_route','nodes':nodes});print(k,'blocked',nodes,flush=True);continue
        try:(shape,length),edges=build_segments(segs,start,DIRS[ds]);obs=g.cached(items+[(q,s) for q,s in oldshapes.items() if q!=k]+[(q,r['shape']) for q,r in selected.items()]);hit=g.first_hit(shape,obs)
        except (ValueError,RuntimeError) as exc:blocked.append({'id':k,'reason':str(exc),'nodes':nodes});print(k,'invalid',exc,flush=True);continue
        if hit:blocked.append({'id':k,'reason':'native collision','obstacle':hit,'nodes':nodes});print(k,'hit',hit,nodes,flush=True);continue
        (core,_),_=build_segments(segs,start,DIRS[ds],.16);jacket=g.one(shape.cut(core));selected[k]={'shape':shape,'copper':core,'insulation':jacket,'samples':samples(edges),'record':{'id':k,'start':start,'approachEnd':end,'target':pad,'lengthMm':length,'nodes':nodes,'segments':segs,'qualified':False}};print(k,'PASS',round(length,3),nodes,flush=True)
    report={'stage':'5.5.17.4.5.3','status':'approach_candidates_only','candidateCount':len(selected),'routes':[v['record'] for v in selected.values()],'blocked':blocked,'minimumRadiusMm':3.,'obstacleCount':len(items),'limits':['Finite weighted lattice with voxel candidate pruning and native final intersection screen','No final solder joints or physical qualification; source model registration provisional','Prior JL shapes imported from exact blobs; remaining module and mount geometries reconstructed','No guarantee of optimality or impossibility for unresolved routes']};models={}
    for kind in ('copper','insulation'):
        if not selected:continue
        compound=cq.Compound.makeCompound([v[kind] for v in selected.values()]);path=a.out/f'REMOTE_sensor_grid_approach_{kind}_candidate.step';cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val();assert restored.isValid() and len(restored.Solids())==len(selected) and abs(restored.Volume()-compound.Volume())<1e-5;models[path.name]={'solids':len(selected),'volumeMm3':compound.Volume()}
    report['models']=models;report['pairHits']=[[a,b] for a,b in itertools.combinations(selected,2) if g.common(selected[a]['shape'],selected[b]['shape'])>g.TOL];assert not report['pairHits'];(a.out/'remote_sensor_grid_approaches_report.json').write_text(json.dumps(report,indent=2)+'\n');print('RESULT',len(selected),flush=True)

if __name__=='__main__':main()
