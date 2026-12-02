import argparse,json,math
from pathlib import Path
import cadquery as cq
from OCP.IFSelect import IFSelect_RetDone
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_sensor_approaches as g
import generate_remote_xiao_route6 as r6
import generate_remote_xiao_spatial_escape_candidate as spatial
import verify_remote_clamp_continuous_motion as motion
import verify_remote_xiao_angled_targets as target
import search_remote_sensor_grid as grid

WIRE13='REMOTE_xiao_five_routes_wires_candidate.step'
SHA13='00e1bd2171fbbb7250bab0dad6c62e9faf1e679e'

def scene(root):
    fixed,groups=motion.scene(root)
    groups['wires']=w.load_step(root/m.MECH/WIRE13,SHA13,68)
    fixed=[(n,s) for n,s in fixed if not n.startswith('wires:')]+[(f'wires:{i}',s) for i,s in enumerate(groups['wires'])]
    return fixed,groups

def geometry(center,start):
    if (cq.Vector(*start)-cq.Vector(-17.81,28.7,15.35)).Length>w.TOL:raise ValueError('Source endpoint drift')
    a,t,te,tip=r6.terminal(center,135,-23.5);rev=[];b=spatial.bend(rev,a,-t,cq.Vector(0,1,0));e=rev[0];transition=cq.Edge.makeThreePointArc(e.positionAt(1),e.positionAt(.5),e.positionAt(0));te=[transition]+te
    z=b.z;points=[tuple(start),(-14.81,28.7,12.35),(-14.81,31.7,9.35),(-14.81,32.7,9.35),(-14.81,35.7,12.35),(-17.81,35.7,15.35),(-20.5,35.7,15.35),(-23.5,35.7,18.35),(-23.5,35.7,z-3),(-23.5,32.7,z),b.toTuple()];ds=[0,5,2,2,4,1,1,4,4,3,3]
    segs=[{'kind':'line' if d==e else 'arc','a':list(p),'b':list(q),'d0':d,'d1':e} for p,q,d,e in zip(points,points[1:],ds,ds[1:])];(_,length),edges=grid.build_segments(segs,start,grid.DIRS[0]);edges+=te
    if len(edges)!=14:raise ValueError('Segment count drift')
    for e,f in zip(edges,edges[1:]):
        if (e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1)-f.tangentAt(0)).Length>w.TOL:raise ValueError('Discontinuous route')
    if any(abs(e.radius()-3)>w.TOL for e in edges if e.geomType()=='CIRCLE'):raise ValueError('Radius drift')
    return edges,tip,sum(e.Length() for e in edges)+.8

def build(root,pads_path,pad_report):
    pads=w.load_step(pads_path,r6.PAD_SHA,17);records=m.pinned(pad_report,r6.PAD_REPORT_SHA)['records'];rec=next(r for r in records if r['id']=='JX1:12');launch=m.pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes'];start=next(r['start'] for r in launch if r['key']==['JX1',12]);edges,tip,length=geometry(rec['candidateContactCenterMm'],start)
    sources={k:w.load_step(root/m.MECH/f'REMOTE_36_terminal_{k}_candidate.step',g.PRIOR_MODELS[f'REMOTE_36_terminal_{k}_candidate.step'],36)[11] for k in ('copper','insulation')}
    core,jacket=sources.values()
    for section in (edges[:10],edges[10:]):
        a=section[0].positionAt(0);t=section[0].tangentAt(0);env=w.sweep(section,a,t,.35);c=w.sweep(section,a,t,.16);j=w.one(env.cut(c));core=w.join_contact(core,c);jacket=w.join_contact(jacket,j)
    core=w.join_contact(core,tip);parts=[core,jacket]
    if w.common(core,jacket)>w.TOL or any(not s.isValid() or len(s.Solids())!=1 for s in parts):raise ValueError('Invalid materials')
    if rec['sourcePad']!='TP3:1':raise ValueError('Pad identity drift')
    pad=pads[16];joined=w.join_contact(pad,tip);area=(pad.Area()+tip.Area()-joined.Area())/2
    if abs(area-math.pi*.16**2/.5)>w.TOL:raise ValueError('Contact area')
    fixed,_=scene(root);fixed=[(n,s) for n,s in fixed if n not in ('wires:11','wires:42')];fixed.extend(('pad:'+str(i),s) for i,s in enumerate(pads))
    for r in records:
        pin=int(r['id'].split(':')[1])
        if pin not in m.ODD:continue
        outer,bare,*_=target.target(r['candidateContactCenterMm'],1 if pin<=6 else -1);fixed.extend([(f'target:{pin}:env',outer),(f'target:{pin}:tip',bare)])
    cache=target.ClearanceCache();obs=[(n,s,cache.box(s)) for n,s in fixed];checks=0;gaps=[]
    segments=[w.sweep([e],e.positionAt(0),e.tangentAt(0),.35) for e in edges]+[tip]
    for i,s in enumerate(segments):
        bb=cache.box(s)
        for n,t,tb in obs:
            checks+=1;d=target.bound_gap(bb,tb)
            if d<=w.TOL and w.common(s,t)>w.TOL:raise ValueError('Native overlap '+str(i)+' '+n)
            if n.startswith(('wires:','target:')):
                if d<.1:d=cache.gap(s,t)
                if d<.1-w.TOL:raise ValueError('Wire gap '+str(i)+' '+n)
                gaps.append(d)
        print('SEGMENT',i,'PASS',flush=True)
    return parts,{'status':'nominal_source_to_pad_candidate_not_release','pin':12,'approachLengthMm':length,'segmentChecks':checks,'minimumWireGapLowerBoundMm':min(gaps),'contactAreaMm2':area,'precisionMode':1,'construction':'two_tangent_sweeps_fused','fullAssemblyVerified':False}

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--pads',type=Path,required=True);p.add_argument('--pad-report',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,r=build(a.root.resolve(),a.pads,a.pad_report);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_JX1_12_source_connected_candidate.step'
    if cq.Compound.makeCompound(parts).exportStep(str(path),precision_mode=1)!=IFSelect_RetDone:raise ValueError('STEP export')
    matches=m.verify_delta_roundtrip(parts,cq.importers.importStep(str(path)).val().Solids(),{0,1});r.update(stepMatches=len(matches),stepBlob=w.git_blob(path),roundtrip=matches);(a.out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
