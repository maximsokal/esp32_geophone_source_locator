import argparse
import json
import math
from pathlib import Path
import cadquery as cq
from OCP.IFSelect import IFSelect_RetDone
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import verify_remote_xiao_angled_targets as target
import search_remote_sensor_grid as grid
import generate_remote_case_xiao_revision as case
import verify_remote_cad as cad
import generate_remote_sensor_approaches as g

POINTS=((-17.81, 23.62, 15.35), (-17.5, 23.62, 15.35), (-14.5, 26.62, 15.35), (-14.5, 31.4165, 15.35), (-17.5, 34.4165, 15.35), (-20.5, 34.4165, 15.35), (-23.5, 34.4165, 18.35), (-23.5, 34.4165, 22.428302), (-23.5, 31.4165, 25.428302), (-23.5, 28.4165, 25.428302), (-23.5, 25.4165, 22.428302))
DIRECTIONS=(0, 0, 2, 2, 1, 1, 4, 4, 3, 3, 5)
PAD_SHA='29fcec3d87a2a79b2ee574667495de71fd82155d'
PAD_REPORT_SHA='f0fc643217cf92e9fa55db2c2c478d16647728bd'


def route_segments():
    return [{'kind':'line' if d==e else 'arc','a':list(a),'b':list(b),'d0':d,'d1':e} for a,b,d,e in zip(POINTS,POINTS[1:],DIRECTIONS,DIRECTIONS[1:])]


def route_geometry(center,start):
    if (cq.Vector(*start)-cq.Vector(*POINTS[0])).Length>w.TOL:raise ValueError('Source endpoint drift')
    (outer,length),edges=grid.build_segments(route_segments(),start,grid.DIRS[0]);a=cq.Vector(*start);t=cq.Vector(1,0,0)
    p=cq.Vector(*center);v=cq.Vector(0,0,-1);right=cq.Vector(1,0,0);ang=math.pi/6;direction=v*math.cos(ang)+right*math.sin(ang);straight=(p.x+23.5-3*(1-math.cos(ang)))/math.sin(ang);bare=.8
    b=cq.Vector(-23.5,p.y,p.z+(straight*math.cos(ang)+3*math.sin(ang)));c0=b-v*.5;mid=b+v*(3*math.sin(ang/2))+right*(3*(1-math.cos(ang/2)));c=b+v*(3*math.sin(ang))+right*(3*(1-math.cos(ang)));end=p-direction*bare;te=[cq.Edge.makeLine(c0,b),cq.Edge.makeThreePointArc(b,mid,c),cq.Edge.makeLine(c,end)]
    for e,f in zip(edges+te,(edges+te)[1:]):
        if (e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1)-f.tangentAt(0)).Length>w.TOL:raise ValueError('Discontinuous route')
    tip=w.one(cq.Solid.makeCylinder(.16,bare+.4,end,direction).intersect(case.x.box((-25,-38,2,p.x,38,44))))
    env=w.sweep(te,c0,v,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(outer.cut(core));tc=w.sweep(te,c0,v,.16);tj=w.one(env.cut(tc))
    return (outer,env,tip),core,jacket,tc,tj,length+sum(e.Length() for e in te)+bare


def export_checked(parts,path):
    status=cq.Compound.makeCompound(parts).exportStep(str(path),write_pcurves=True,precision_mode=-1)
    if status!=IFSelect_RetDone:raise ValueError('STEP write failed')
    restored=cq.importers.importStep(str(path)).val()
    if not restored.isValid():raise ValueError('STEP invalid')
    return m.verify_delta_roundtrip(parts,restored.Solids(),set(range(len(parts))))


def build(root,pads_path,pad_report,relocated,route4):
    pads=w.load_step(pads_path,PAD_SHA,17);records=m.pinned(pad_report,PAD_REPORT_SHA)['records'];rec=next(r for r in records if r['id']=='JX1:8')
    launch=m.pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes'];start=next(r['start'] for r in launch if r['key']==['JX1',8]);shapes,core,jacket,tc,tj,length=route_geometry(rec['candidateContactCenterMm'],start)
    outer,env,tip=shapes;groups={k:w.load_step(relocated/('REMOTE_xiao_relocated_'+k+'_candidate.step'),target.RELOCATED_BLOBS[k],count) for k,(_,_,count) in m.OLD_MODELS.items()}
    source={k:w.load_step(root/m.MECH/f'REMOTE_36_terminal_{k}_candidate.step',g.PRIOR_MODELS[f'REMOTE_36_terminal_{k}_candidate.step'],36)[7] for k in ('copper','insulation')}
    route4_parts=w.load_step(route4,'7a81f4bbba00597bd5ddab14c15c1edea101faca',2)
    fixed=[];manifest=m.pinned(root/'remote_stage_5_5_17_3_4_report.json','7ae08b1f95c35e0ff597f7180bebe53dd28db410')['preview']['models'];revision=json.loads((root/'remote_case_xiao_revision_report.json').read_text())
    for r in manifest:
        if r['ref'] in m.PLACEHOLDERS:continue
        q=dict(r)
        for k,(name,sha) in case.SOURCE.items():
            if r['ref']==name:
                p=revision['models'][k];q['model']=p['path']
                if w.git_blob(root/q['model'])!=p['gitBlob']:raise ValueError('Revised geometry changed')
                break
        fixed.extend((r['ref']+':'+str(i),s) for i,s in enumerate(cad.load_model(root,q,cq).Solids()))
    for k,values in groups.items():fixed.extend((k+':'+str(i),s) for i,s in enumerate(values) if k!='wires' or i not in (3,7,34,38))
    fixed.extend([('wires:3',route4_parts[0]),('wires:34',route4_parts[1]),('source:8:copper',source['copper']),('source:8:insulation',source['insulation'])])
    fixed.extend(('pad:'+str(i),s) for i,s in enumerate(pads))
    for r in records:
        pin=int(r['id'].split(':')[1])
        if pin in (2,4,8):continue
        e,t,*_=target.target(r['candidateContactCenterMm'],1 if pin<=6 else -1,-24.1 if pin==12 else -23.5);fixed.extend([(f'target:{pin}:envelope',e),(f'target:{pin}:tip',t)])
    # Existing launch joins and prepared targets are kept distinct. Reject any positive overlap even with own source.
    checks=0;gaps=[];cache=target.ClearanceCache();bounds=[(n,s,cache.box(s)) for n,s in fixed]
    segments=[grid.build_segments([r],r['a'],grid.DIRS[r['d0']])[0][0] for r in route_segments()]+[env,tip]
    for i,part in enumerate(segments):
        bb=cache.box(part)
        for n,s,tb in bounds:
            checks+=1
            if target.bound_gap(bb,tb)<=w.TOL and w.common(part,s)>w.TOL:raise ValueError('Collision '+n+' '+str(i))
            if n.startswith(('wires:','target:')) :
                gap=cache.gap(part,s)
                if gap<.1-w.TOL:raise ValueError('Wire gap '+n+' '+str(i))
                gaps.append(gap)
        print('SEGMENT',i,'PASS',flush=True)
    copper=w.join_contact(w.join_contact(source['copper'],core),w.join_contact(tc,tip));insulation=w.join_contact(w.join_contact(source['insulation'],jacket),tj)
    if w.common(copper,insulation)>w.TOL:raise ValueError('Material overlap')
    pad=pads[12];joined=w.join_contact(pad,tip);area=(pad.Area()+tip.Area()-joined.Area())/2
    if abs(area-math.pi*.16**2/.5)>w.TOL:raise ValueError('Contact area')
    return [copper,insulation],{'status':'nominal_source_to_pad_candidate_not_release','pin':8,'approachLengthMm':length,'staticAndGapChecks':checks,'minimumGapLowerBoundMm':min(gaps),'nativeFaceChecks':cache.nativeFaceChecks,'contactAreaMm2':area,'precisionMode':-1,'fullAssemblyVerified':False}


def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--pads',type=Path,required=True);p.add_argument('--pad-report',type=Path,required=True);p.add_argument('--relocated',type=Path,required=True);p.add_argument('--route4',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,report=build(a.root,a.pads,a.pad_report,a.relocated,a.route4);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_JX1_8_source_connected_candidate.step';matches=export_checked(parts,path);report.update(stepMatches=len(matches),stepBlob=w.git_blob(path),roundtrip=matches);(a.out/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))
if __name__=='__main__':main()
