import argparse
import itertools
import json
import math
from pathlib import Path
import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_wire_routes as launch
import generate_remote_xiao_service_revision as x
import generate_remote_case_xiao_revision as case
import generate_remote_sensor_approaches as g
import verify_remote_cad as cad

MECH=Path('3dmodels/mechanical')
ODD=(1,3,5,7,9,11)
PLACEHOLDERS=('REMOTE_curved_harness_corridors_candidate','REMOTE_female_socket_housings_candidate','REMOTE_terminal_wire_stubs_candidate')
OLD_MODELS={'wires':('REMOTE_integrated_partial_harness_wires_candidate.step','b42608929f85da296d275e1185db8c7a464fbfb8',68),'sockets':('REMOTE_integrated_harness_sockets_candidate.step','269889e267e01c674ce127d3a0ce03c9c53eed4b',24),'hardware':('REMOTE_integrated_harness_hardware_candidate.step','9be2196e9aceb3b198495bb038eee4e4378cb7d5',48)}

def pinned(path,sha):
    if w.git_blob(path)!=sha:raise ValueError('Source changed: '+str(path))
    return json.loads(path.read_text())

def shortened(record):
    r=dict(record);r['end']=list(r['end']);r['end'][1]=11.1;r['lengthMm']+=.4
    return r

def clamp(records,groove=.35):
    if not .30<=groove<=.36:raise ValueError('Invalid groove')
    y0,y1,z0,z1=11.1,14.6,12.65,16.25;axis=-23.95
    base=x.box((-25,y0,6.2,axis,y1,z0)).fuse(x.box((-25,5.3,z0,-22.7,y1,z1)))
    cap=x.box((axis,y0,6.2,-22.7,y1,z0)).fuse(x.box((-22.7,5.3,z0,-21.2,y1,z1)),x.box((axis,y0,z0-.15,-21.2,y1,z0)))
    holes=[]
    for pin in ODD:
        r=shortened(records[pin]);r['end'][1]-=.01;r['lengthMm']+=.01;holes.append(launch.route_shape(r,groove))
    base=w.one(base.cut(*holes));cap=w.one(cap.cut(*holes));parts={}
    for i,y in enumerate((7.,11.1)):
        z=14.45;pocket=x.cyl(1.35,1.75,(-22.7,y,z),(-1,0,0));base=w.one(base.cut(pocket));cap=w.one(cap.cut(x.cyl(1.1,1.52,(-21.19,y,z),(-1,0,0))))
        parts[f'insert{i}']=w.one(pocket.cut(x.cyl(1.,1.77,(-22.69,y,z),(-1,0,0))));parts[f'screw{i}']=w.one(x.cyl(1.,3.,(-21.2,y,z),(-1,0,0)).fuse(x.cyl(1.9,1.25,(-21.2,y,z),(1,0,0))))
    return dict(base=base,cover=cap,**parts)

def angled_path(center):
    p=cq.Vector(*center);a=cq.Vector(-14.31,16,18.35);edges=[];up=cq.Vector(0,0,1);left=cq.Vector(-1,0,0);yp=cq.Vector(0,1,0);right=-left;ym=-yp
    b=w.line(edges,a,cq.Vector(a.x,a.y,24.));b=w.arc(edges,b,up,ym);b=w.line(edges,b,cq.Vector(b.x,9.,b.z));b=w.arc(edges,b,ym,left);b=w.line(edges,b,cq.Vector(-20.5,b.y,b.z));b=w.arc(edges,b,left,yp);b=w.line(edges,b,cq.Vector(b.x,p.y-3,b.z));b=w.arc(edges,b,yp,up)
    ang=math.pi/6;direction=up*math.cos(ang)+right*math.sin(ang);dx=p.x-b.x;straight=(dx-3*(1-math.cos(ang)))/math.sin(ang);z0=p.z-straight*math.cos(ang)-3*math.sin(ang)
    if b.z>z0:raise ValueError('Insufficient angled approach room')
    b=w.line(edges,b,cq.Vector(b.x,b.y,z0));mid=b+up*(3*math.sin(ang/2))+right*(3*(1-math.cos(ang/2)));c=b+up*(3*math.sin(ang))+right*(3*(1-math.cos(ang)));edges.append(cq.Edge.makeThreePointArc(b,mid,c));bare=.8;end=p-direction*bare;w.line(edges,c,end)
    for e in edges:
        if e.geomType()=='CIRCLE' and abs(e.radius()-3)>w.TOL:raise ValueError('Bend radius drift')
    for e,f in zip(edges,edges[1:]):
        if (e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1).normalized()-f.tangentAt(0).normalized()).Length>w.TOL:raise ValueError('Discontinuous path')
    outer=w.sweep(edges,a,up,.35);core=w.sweep(edges,a,up,.16);jacket=w.one(outer.cut(core));tip=w.one(cq.Solid.makeCylinder(.16,bare+.4,end,direction).intersect(x.box((-25,-38,2,p.x,38,44))))
    return outer,w.join_contact(core,tip),jacket,tip,sum(e.Length() for e in edges)+bare

def scan(parts,obstacles):
    obs=g.cached(obstacles);hits=[];checked=0;near=0
    for n,s in parts.items():
        b=g.bb(s)
        for k,t,tb in obs:
            checked+=1
            if not g.overlap(b,tb):continue
            near+=1
            if s.distance(t)>w.TOL:continue
            v=w.common(s,t)
            if v>w.TOL:hits.append([n,k,v]);print('HIT',n,k,v,flush=True)
        print('SCAN',n,checked,near,len(hits),flush=True)
    return {'pairs':checked,'near':near,'hits':hits}

def build(root,pad_path):
    prev=pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954');records={r['key'][1]:r for r in prev['routes'] if r['key'][0]=='JX1'}
    old={k:w.load_step(root/MECH/n,sha,count) for k,(n,sha,count) in OLD_MODELS.items()};base={k:list(v) for k,v in old.items()}
    fixed=[];manifest=pinned(root/'remote_stage_5_5_17_3_4_report.json','7ae08b1f95c35e0ff597f7180bebe53dd28db410')['preview']['models'];revision=json.loads((root/'remote_case_xiao_revision_report.json').read_text())
    for m in manifest:
        if m['ref'] in PLACEHOLDERS:continue
        q=dict(m)
        for k,(name,sha) in case.SOURCE.items():
            if m['ref']==name:
                r=revision['models'][k];q['model']=r['path']
                if w.git_blob(root/q['model'])!=r['gitBlob']:raise ValueError('Revised geometry changed')
                break
        s=cad.load_model(root,q,cq);fixed.extend((m['ref']+':'+str(i),t) for i,t in enumerate(s.Solids()))
    changed={};sources={};routes={}
    for kind,offset in [('copper',0),('insulation',31)]:
        n=f'REMOTE_outer_JX1_drop_{kind}_candidate.step';src=w.load_step(root/MECH/n,g.PRIOR_MODELS[n],6)
        for j,pin in enumerate(ODD):
            idx=offset+pin-1;new=launch.route_materials(shortened(records[pin]))[0 if kind=='copper' else 1];sources[f'drop:{kind}:{pin}']=src[j];base['wires'][idx]=w.join_contact(src[j],new)
            changed[f'JX1:{pin}:{kind}']=new
    cl=clamp(records)
    base['hardware'][42:]=list(cl.values())
    # fixed excludes the replaced old six pairs and six clamp parts; preserve remaining 128 bodies.
    for k,values in old.items():
        for i,s in enumerate(values):
            if (k=='wires' and i in [o+p-1 for o in (0,31) for p in ODD]) or (k=='hardware' and i>=42):continue
            fixed.append((k+':'+str(i),s))
    fixed+=list(sources.items());env={f'JX1:{p}':launch.route_shape(shortened(records[p])) for p in ODD}
    # use route envelope for screening the changed wires, avoiding redundant copper/jacket checks
    clcheck=scan({**env,**{'clamp:'+k:v for k,v in cl.items()}},fixed)
    paircheck=scan({'clamp:'+k:v for k,v in cl.items()},list(env.items()))
    for (a,s),(b,t) in itertools.combinations(cl.items(),2):
        if w.common(s,t)>w.TOL:paircheck['hits'].append([a,b,w.common(s,t)])
    for (a,s),(b,t) in itertools.combinations(env.items(),2):
        if s.distance(t)<.1-w.TOL or w.common(s,t)>w.TOL:paircheck['hits'].append([a,b,'wire clearance'])
    if clcheck['hits'] or paircheck['hits']:raise ValueError('Clamp delta blocked '+str(clcheck['hits']+paircheck['hits']))
    pads=w.load_step(pad_path,'29fcec3d87a2a79b2ee574667495de71fd82155d',17);center=(-22.035,25.4165,35.193)
    outer,core,jacket,tip,length=angled_path(center);target=pads[1]
    united=w.join_contact(target,tip);area=(target.Area()+tip.Area()-united.Area())/2
    if abs(area-math.pi*.16**2/.5)>1e-6:raise ValueError('Angled contact area mismatch '+str(area))
    otherpads=[('XIAO_pad:'+str(i),s) for i,s in enumerate(pads)]
    routecheck=scan({'JX1:2:approach':outer,'JX1:2:tip':tip},fixed+list(env.items())+list(cl.items())+otherpads)
    if routecheck['hits']:raise ValueError('Angled candidate blocked '+str(routecheck['hits']))
    base['wires'][1]=w.join_contact(old['wires'][1],core);base['wires'][32]=w.join_contact(old['wires'][32],jacket)
    gap=min(outer.distance(s) for n,s in env.items())
    report={'status':'partial_clamp_and_angled_route_candidate_not_release','clampScreen':clcheck,'clampRouteScreen':paircheck,'angledRouteScreen':routecheck,'oldExtensionMm':2.3,'newExtensionMm':.4,'guideProjectionMm':3.5,'newFastenerCenterZmm':14.45,'newRoute':'JX1:2','approachLengthMm':length,'contactAreaMm2':area,'gapToSixLaunchesMm':gap,'completeXiaoCandidates':1,'qualifiedFullWires':0,'fullAssemblyVerified':False,'limits':['Only changed geometry screened against native complete preview and retained harness bodies, not every unchanged pair','Six shortened launches remain incomplete, outlet points toward existing lower retention hardware','Angled target is source-derived pad candidate, not actual electrical/solder qualification','No clamp load, fatigue or populated installation-motion qualification']}
    return base,report

def verify_delta_roundtrip(values,restored,changed):
    pool=list(restored);records=[]
    if len(pool)!=len(values) or any(not s.isValid() for s in pool):raise ValueError('Invalid reimport')
    def properties(s):return (w.bbox(s),s.Volume(),s.Area(),s.Center())
    signatures=[properties(s) for s in pool]
    for i,s in enumerate(values):
        candidates=[]
        bounds,volume,area,center=properties(s)
        for j,(bb,v,ar,c) in enumerate(signatures):
            errors=(max(abs(a-b) for a,b in zip(bounds,bb)),abs(volume-v),abs(area-ar),(center-c).Length)
            if all(math.isfinite(v) and v<=1e-5 for v in errors):candidates.append((j,errors))
        if len(candidates)!=1:raise ValueError('Missing or ambiguous reimport body '+str(i))
        j,errors=candidates[0];t=pool.pop(j);signatures.pop(j);worst=None
        if i in changed:
            worst=0.
            for a,b in ((s,t),(t,s)):
                edges=a.Edges();boundary=cq.Compound.makeCompound(b.Shells())
                indices=sorted(set(round(q*(len(edges)-1)/7) for q in range(8)))
                for idx in indices:
                    for frac in (0.,.5,1.):
                        pt=edges[idx].positionAt(frac);gap=cq.Vertex.makeVertex(*pt.toTuple()).distance(boundary)
                        if not math.isfinite(gap) or gap>1e-5:raise ValueError('Boundary sample mismatch '+str(i))
                        worst=max(worst,gap)
        records.append({'index':i,'boundsErrorMm':errors[0],'volumeErrorMm3':errors[1],'areaErrorMm2':errors[2],'centroidErrorMm':errors[3],'changedBoundarySampleErrorMm':worst})
    return records

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--pads',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();base,report=build(a.root.resolve(),a.pads);a.out.mkdir(parents=True,exist_ok=False);report['models']={}
    for k,values in base.items():
        path=a.out/('REMOTE_xiao_relocated_'+k+'_candidate.step');shape=cq.Compound.makeCompound(values);cq.exporters.export(shape,str(path));restored=cq.importers.importStep(str(path)).val()
        if not restored.isValid():raise ValueError('STEP roundtrip '+k)
        changed=({o+p-1 for o in (0,31) for p in (*ODD,2)} if k=='wires' else set(range(42,48)) if k=='hardware' else set())
        matches=verify_delta_roundtrip(values,restored.Solids(),changed)
        aggregate=abs(restored.Volume()-shape.Volume())
        if aggregate>len(values)*1e-5:raise ValueError('Aggregate volume mismatch '+k)
        report['models'][k]={'file':path.name,'solids':len(values),'gitBlob':w.git_blob(path),'individualPropertyMatches':len(matches),'changedBoundarySampleMatches':len(changed),'volumeErrorMm3':aggregate,'bodyMatches':matches}
        print('EXPORTED',k,len(matches),len(changed),aggregate,flush=True)
    (a.out/'remote_xiao_relocation_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))
if __name__=='__main__':main()
