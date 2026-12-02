import argparse,json,math
from pathlib import Path
import cadquery as cq
from OCP.IFSelect import IFSelect_RetDone
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_sensor_approaches as g
import search_remote_sensor_grid as grid
import verify_remote_xiao_angled_targets as target
import verify_remote_clamp_continuous_motion as motion

PAD_SHA='29fcec3d87a2a79b2ee574667495de71fd82155d'
PAD_REPORT_SHA='f0fc643217cf92e9fa55db2c2c478d16647728bd'

def terminal(center,azimuth=270,corridor=-23.5):
 p=cq.Vector(*center);phi=math.radians(azimuth);t=cq.Vector(0,-math.sin(phi),math.cos(phi));right=cq.Vector(1,0,0);ang=math.pi/6;d=t*math.cos(ang)+right*math.sin(ang);straight=(p.x-corridor-3*(1-math.cos(ang)))/math.sin(ang);bare=.8
 if straight<=bare:raise ValueError('Insufficient straight contact')
 b=cq.Vector(corridor,p.y,p.z)-t*(straight*math.cos(ang)+3*math.sin(ang));a=b-t*.5;mid=b+t*(3*math.sin(ang/2))+right*(3*(1-math.cos(ang/2)));c=b+t*(3*math.sin(ang))+right*(3*(1-math.cos(ang)));end=p-d*bare
 edges=[cq.Edge.makeLine(a,b),cq.Edge.makeThreePointArc(b,mid,c),cq.Edge.makeLine(c,end)];tip=w.one(cq.Solid.makeCylinder(.16,bare+.4,end,d).intersect(g.box((-25,-38,2,p.x,38,44))))
 return a,t,edges,tip

def geometry(center,start):
 a,t,te,tip=terminal(center);z=a.z
 if (cq.Vector(*start)-cq.Vector(-17.81,26.16,15.35)).Length>w.TOL:raise ValueError('Source endpoint drift')
 points=[tuple(start),(-14.81,26.16,12.35),(-14.81,23.16,9.35),(-11.81,20.16,9.35),(-8.81,20.16,12.35),(-8.81,17.16,15.35),(-11.81,14.16,15.35),(-12.5,14.16,15.35),(-15.5,14.16,18.35),(-15.5,14.16,z-3),(-15.5,11.16,z),(-18.5,8.16,z),(-20.5,8.16,z),(-23.5,11.16,z),a.toTuple()]
 ds=[0,5,3,0,4,3,1,1,4,4,3,1,1,2,2];segs=[{'kind':'line' if d==e else 'arc','a':list(p),'b':list(q),'d0':d,'d1':e} for p,q,d,e in zip(points,points[1:],ds,ds[1:])];(_,length),edges=grid.build_segments(segs,start,grid.DIRS[0]);edges=edges[:-1]+[cq.Edge.makeLine(edges[-1].positionAt(0),te[0].positionAt(1))]+te[1:]
 for e,f in zip(edges,edges[1:]):
  if (e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1)-f.tangentAt(0)).Length>w.TOL:raise ValueError('Discontinuous route')
 sv=cq.Vector(*start);st=cq.Vector(1,0,0);env=w.sweep(edges,sv,st,.35);core=w.sweep(edges,sv,st,.16);jacket=w.one(env.cut(core));core=w.join_contact(core,tip)
 return edges,env,core,jacket,tip,sum(e.Length() for e in edges)+.8

def build(root,pad_path,pad_report,route6_path):
 pads=w.load_step(pad_path,PAD_SHA,17);records=m.pinned(pad_report,PAD_REPORT_SHA)['records'];rec=next(r for r in records if r['id']=='JX1:10');launch=m.pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes'];start=next(r['start'] for r in launch if r['key']==['JX1',10]);edges,env,core,jacket,tip,length=geometry(rec['candidateContactCenterMm'],start)
 sources={k:w.load_step(root/m.MECH/f'REMOTE_36_terminal_{k}_candidate.step',g.PRIOR_MODELS[f'REMOTE_36_terminal_{k}_candidate.step'],36)[9] for k in ('copper','insulation')};parts=[w.join_contact(sources['copper'],core),w.join_contact(sources['insulation'],jacket)]
 if w.common(*parts)>w.TOL:raise ValueError('Material overlap')
 joined=w.join_contact(pads[14],tip);area=(pads[14].Area()+tip.Area()-joined.Area())/2
 if abs(area-math.pi*.16**2/.5)>w.TOL:raise ValueError('Contact area')
 fixed,_=motion.scene(root);fixed=[(n,s) for n,s in fixed if n not in ('wires:5','wires:36','wires:9','wires:40')];r6=w.load_step(route6_path,'b1da80eb7f7d3de0131cc91d6f61925be387f830',2);fixed.extend([('wires:5',r6[0]),('wires:36',r6[1])]);fixed.extend(('pad:'+str(i),s) for i,s in enumerate(pads))
 for r in records:
  pin=int(r['id'].split(':')[1])
  if pin in (2,4,6,8,10):continue
  outer,bare,*_=target.target(r['candidateContactCenterMm'],1 if pin<=6 else -1,-24.1 if pin==12 else -23.5);fixed.extend([(f'target:{pin}:env',outer),(f'target:{pin}:tip',bare)])
 # Recheck the corrected continuous sweep by its actual tangent segments, including terminal tip.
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
 # The complete insulation and core partition also must remain a valid single body each.
 if any(not s.isValid() or len(s.Solids())!=1 for s in parts):raise ValueError('Invalid source-connected body')
 return parts,{'status':'nominal_source_to_pad_candidate_not_release','pin':10,'approachLengthMm':length,'segmentChecks':checks,'minimumWireGapLowerBoundMm':min(gaps),'contactAreaMm2':area,'precisionMode':1,'construction':'single_continuous_sweep_merged_terminal_straights','fullAssemblyVerified':False}

def main():
 p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--pads',type=Path,required=True);p.add_argument('--pad-report',type=Path,required=True);p.add_argument('--route6',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,r=build(a.root.resolve(),a.pads,a.pad_report,a.route6);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_JX1_10_source_connected_candidate.step'
 if cq.Compound.makeCompound(parts).exportStep(str(path),precision_mode=1)!=IFSelect_RetDone:raise ValueError('STEP export')
 matches=m.verify_delta_roundtrip(parts,cq.importers.importStep(str(path)).val().Solids(),{0,1});r.update(stepMatches=len(matches),stepBlob=w.git_blob(path),roundtrip=matches);(a.out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
