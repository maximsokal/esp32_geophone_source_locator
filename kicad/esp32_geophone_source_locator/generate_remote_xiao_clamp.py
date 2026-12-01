import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_sensor_approaches as g

LANES=[10.75-.8*i for i in range(6)]
AXIS_X=-23.95
BOLTS=[(7.,13.1),(11.1,13.1)]


def cylinder(radius,length,xyz,direction):return cq.Solid.makeCylinder(radius,length,g.vec(xyz),g.vec(direction))


def clamp(groove=.35):
    if not .30<=groove<=.36:raise ValueError('Invalid groove')
    base=g.box((-25,9.2,6.2,AXIS_X,12.6,11.3)).fuse(g.box((-25,5.3,11.3,-22.7,12.6,15.0)))
    cap=g.box((AXIS_X,9.2,6.2,-23.2,12.6,11.3)).fuse(g.box((-22.7,5.3,11.3,-21.2,12.6,15.0)),g.box((AXIS_X,9.2,11.15,-21.2,12.6,11.3)))
    holes=[cylinder(groove,3.42,(AXIS_X,9.19,z),(0,1,0)) for z in LANES]
    base=g.one(base.cut(*holes));cap=g.one(cap.cut(*holes));inserts=[];screws=[]
    for y,z in BOLTS:
        pocket=cylinder(1.35,1.75,(-22.7,y,z),(-1,0,0));base=g.one(base.cut(pocket))
        bore=cylinder(1.1,1.52,(-21.19,y,z),(-1,0,0));cap=g.one(cap.cut(bore))
        insert=g.one(pocket.cut(cylinder(1.,1.77,(-22.69,y,z),(-1,0,0))))
        screw=g.one(cylinder(1.,3.,(-21.2,y,z),(-1,0,0)).fuse(cylinder(1.9,1.25,(-21.2,y,z),(1,0,0))))
        inserts.append(insert);screws.append(screw)
    return [('base',base),('cover',cap)]+[(f'insert{i}',s) for i,s in enumerate(inserts)]+[(f'screw{i}',s) for i,s in enumerate(screws)]


def witnesses():return [(f'lane{i}',cylinder(.35,3.4,(AXIS_X,9.2,z),(0,1,0))) for i,z in enumerate(LANES)]


def screen(root):
    parts=clamp();wires=witnesses();old=json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text());routes=[(f"{r['key'][0]}:{r['key'][1]}",g.old_route(r)) for r in old['routes'] if r['key'][0]=='JX1']
    obstacles=[(n,s) for n,s in g.imports(root) if not n.startswith('REMOTE_initial_wire_drop_guide')]+g.module_obstacles()+g.mount_obstacles()+routes
    pairs=[];external=[];witness_hits=[]
    for (n,a),(m,b) in itertools.combinations(parts,2):
        if (v:=g.common(a,b))>g.TOL:pairs.append([n,m,v])
    for n,s in parts:
        for m,t in obstacles:
            if (v:=g.common(s,t))>g.TOL:external.append([n,m,v])
        for m,t in wires:
            if (v:=g.common(s,t))>g.TOL:witness_hits.append([n,m,v])
    free=clamp(.33);interference=[sum(g.common(s,w) for _,s in free[:2]) for _,w in wires]
    wall_contact=3.4*5.1+7.3*3.7
    return {'parts':parts,'pairHits':pairs,'obstacleHits':external,'witnessHits':witness_hits,'checks':len(parts)*len(obstacles),'nominalChannelDiameterMm':.7,'freeChannelDiameterMm':.66,'freeStateRadialCompressionMm':.02,'freeStateWitnessOverlapMm3':interference,'nominalWebMm':.1,'mountPlaneXmm':-25.,'wallMatingAreaMm2':wall_contact,'threadEngagementMm':1.5,'insertDepthMm':1.75,'bottomReserveMm':.25,'wallBossThicknessMm':2.3,'screwCount':2,'mountInterface':'Base flange intended to integrate into inner wall; case modification not performed','limits':['Nominal grooves and screw/insert envelopes, not mechanical material, pullout or fatigue qualification','Only 1.1 mm of the 3.4 mm guide is covered by current six launch paths; downstream routing must extend through guide','Actual case mounting and installation motions unverified']}


def access(root):
    contract=json.loads((root/'remote_endpoint_contract_candidate.json').read_text());prior=json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text());items=g.imports(root)+g.module_obstacles()+g.mount_obstacles()+[(f"{r['key'][0]}:{r['key'][1]}",g.old_route(r)) for r in prior['routes'] if r['key'][0]=='JX1'];obs=g.cached([(n,s) for n,s in items if n!='XIAO']);result=[]
    for wire in contract['wires']:
        if not wire['id'].startswith('JX1:'):continue
        pad=wire['destination'];center=pad['nominalWorldCenterMm'];short=cylinder(.5,2.9,center,(-1,0,0));long=cylinder(.5,6.,center,(-1,0,0));hit=[[n,v] for n,s,b in obs if g.overlap(g.bb(short),b) and (v:=g.common(short,s))>g.TOL];result.append({'id':wire['id'],'pin':pad['symbolPin'],'center':center,'shortToolHits':hit,'longToolCrossesWall':g.bb(long)[0]<-25.,'electricalBlocked':pad.get('seriesLink') is not None})
    return result


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();a.out.mkdir(parents=True,exist_ok=False);j=screen(a.root);parts=j.pop('parts');j['xiaoAccess']=access(a.root)
    if j['pairHits'] or j['obstacleHits'] or j['witnessHits']:print('BLOCKED',j,flush=True)
    else:
        compound=cq.Compound.makeCompound([s for _,s in parts]);path=a.out/'REMOTE_XIAO_drop_strain_relief_candidate.step';cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val();assert restored.isValid() and len(restored.Solids())==6 and abs(compound.Volume()-restored.Volume())<1e-5;j['model']={'solids':6,'volumeMm3':compound.Volume()}
    (a.out/'remote_xiao_access_and_clamp_report.json').write_text(json.dumps(j,indent=2)+'\n');print('REPORT',json.dumps({k:v for k,v in j.items() if k!='xiaoAccess'}),flush=True)

if __name__=='__main__':main()
