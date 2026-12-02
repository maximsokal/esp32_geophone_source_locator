import argparse,itertools,json,math
from pathlib import Path

import cadquery as cq
import generate_remote_wire_routes as l
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as c
import generate_remote_integrated_sensor_wires as w
import verify_remote_clamp_continuous_motion as motion
import verify_remote_xiao_angled_targets as cl
import generate_remote_xiao_relocation as m
import generate_remote_terminal_placement as p

def make(angle,azimuth):
 if not all(math.isfinite(v) for v in (angle,azimuth)):raise ValueError("Invalid angle")
 x=l.DROP_X; pivot=(x,0,6.72);phi=math.radians(azimuth);axis=(x+math.cos(phi),math.sin(phi),6.72)
 def rot(s):return s.rotate(pivot,axis,angle)
 def down(s):return s.rotate((0,0,0),(1,0,0),180).translate((x,0,12.93))
 neck=[h.box(.35,-.15,5.60,.44,.15,6.14),h.box(-.44,-.15,5.60,-.35,.15,6.14)];bridge=h.box(-.44,-.37,6.12,.44,.37,6.30);riser=h.box(-.40,-.10,6.29,-.12,.10,6.78);arm=h.box(x-.16,-.16,6.70,-.20,.16,6.88);root=h.box(x-.23,-.16,6.64,x+.23,.16,6.76)
 metal=h.one(h.build_contact(.32).fuse(*neck,bridge,riser,arm,root,*[rot(down(s)) for s in (c.barrel(.16,.26,6.28,6.82),c.spine(.35),c.barrel(.35,.43,6.92,7.52))]))
 copper=rot(down(c.cylinder(.16,6.30,12.93-l.DROP_Z)));insulation=h.one(rot(down(c.cylinder(.35,6.92,12.93-l.DROP_Z).cut(c.cylinder(.16,6.91,12.94-l.DROP_Z)))))
 metal=h.one(metal.cut(copper,insulation));outer=rot(c.cylinder(.58,5.35,6.96).translate((x,0,0)));bore=rot(c.cylinder(.45,5.34,6.76).translate((x,0,0)));cover=rot(h.box(x-.28,-.27,6.57,-1.25,.27,6.99));boot=h.one(outer.fuse(cover).cut(bore,metal,copper,insulation));parts={'metal':metal,'copper':copper,'insulation':insulation,'boot':boot}
 for (n,s),(k,t) in itertools.combinations(parts.items(),2):
  if w.common(s,t)>w.TOL:raise ValueError('material overlap '+n+':'+k)
 joined=w.join_contact(metal,copper);area=(metal.Area()+copper.Area()-joined.Area())/2
 if area<=w.TOL:raise ValueError('no conductive interface')
 v=rot(cq.Vertex.makeVertex(x,0,l.DROP_Z)).Center();t=rot(cq.Vertex.makeVertex(x,0,l.DROP_Z-1)).Center()-v
 return parts,v,t.normalized(),area

ASSIGNMENT={1:180,3:180,5:180,7:0,9:0,11:0}
LEAD=.5
KINDS=('metal','copper','insulation','boot')


def baseline():
 old=l.drop_parts();new,*_=make(0,0)
 for k,s in new.items():
  if abs(w.common(s,old[k])-old[k].Volume())>w.TOL or abs(s.Volume()-old[k].Volume())>w.TOL:raise ValueError('Baseline drift '+k)
 return old


def build():
 old=baseline();clip=h.box(-1.4,-2,0,2,2,8);stem=w.one(old['metal'].intersect(clip));templates={az:make(90,az) for az in (0,180)}
 for az,(parts,_,_,_) in templates.items():
  new=w.one(parts['metal'].intersect(clip))
  if stem.cut(new).Volume()>w.TOL or new.cut(stem).Volume()>w.TOL:raise ValueError('Mating geometry changed')
  pin=c.pin_screen(parts)
  if pin['metalPinOverlapMm3']>w.TOL or pin['copperPinOverlapMm3']>w.TOL or pin['metalPinDistanceMm']>w.TOL:raise ValueError('Pin contact changed')
 records={r['pin']:r for r in p.pin_manifest() if r['ref']=='JX1' and r['pin'] in m.ODD};groups={};envs={};report=[]
 for pin,az in ASSIGNMENT.items():
  parts,a,t,area=templates[az];v=cq.Vector(*records[pin]['origin']);a=a+v;parts={k:s.translate(v) for k,s in parts.items()};edges=[cq.Edge.makeLine(a,a+t*LEAD)];env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core));parts['copper']=w.join_contact(parts['copper'],core);parts['insulation']=w.join_contact(parts['insulation'],jacket);groups[pin]=parts;envs[pin]=w.one(parts['copper'].fuse(parts['insulation']))
  report.append({'pin':pin,'azimuth':az,'start':a.toTuple(),'end':(a+t*LEAD).toTuple(),'tangent':t.toTuple(),'metalContactAreaMm2':area})
 cache=cl.ClearanceCache();hits=[];gaps=[];checks=0;conductive=math.inf
 for (pin,parts),(q,other) in itertools.combinations(groups.items(),2):
  for k,s in parts.items():
   for n,v in other.items():
    checks+=1;vol=w.common(s,v)
    if vol>w.TOL:hits.append([pin,k,q,n,vol])
    if k in ('metal','copper') and n in ('metal','copper'):conductive=min(conductive,cache.gap(s,v))
  gap=cache.gap(envs[pin],envs[q]);gaps.append({'a':pin,'b':q,'gapLowerBoundMm':gap})
 minimum=min(r['gapLowerBoundMm'] for r in gaps)
 if hits or min(minimum,conductive)<.1-w.TOL:raise ValueError('Split launch pair blocked')
 return {f'JX1:{pin}:{k}':s for pin,parts in groups.items() for k,s in parts.items()},{'records':report,'pairMaterialChecks':checks,'hits':hits,'gaps':gaps,'minimumWireGapLowerBoundMm':minimum,'minimumConductiveGapLowerBoundMm':conductive}


def screen(root,parts):
 fixed,_=motion.scene(root);omit={f'wires:{o+p-1}' for o in (0,31) for p in m.ODD}|{f'hardware:{p-1}' for p in m.ODD}|{f'hardware:{36+i}' for i in range(6)}|{f'hardware:{i}' for i in range(42,48)}
 fixed=[(n,s,w.bbox(s)) for n,s in fixed if n not in omit];cache=cl.ClearanceCache();hits=[];gaps=[];checks=near=0
 for name,s in parts.items():
  kind=name.rsplit(':',1)[1];bb=w.bbox(s)
  for n,t,tb in fixed:
   checks+=1;d=cl.bound_gap(bb,tb)
   if d<=w.TOL:
    near+=1
    if s.distance(t)<=w.TOL and (vol:=w.common(s,t))>w.TOL:hits.append([name,n,'overlap',vol])
   if (kind in ('copper','insulation') and n.startswith('wires:')) or (kind in ('copper','metal') and (n.startswith('wires:') and int(n.split(':')[1])<31 or n.startswith('hardware:') and int(n.split(':')[1])<36)):
    if d<.1:d=cache.gap(s,t)
    gaps.append(d)
    if d<.1-w.TOL:hits.append([name,n,'gap',d])
  print('SCREEN',name,checks,near,len(hits),flush=True)
 return {'sceneBodies':len(fixed),'staticChecks':checks,'nearChecks':near,'retainedGapChecks':len(gaps),'minimumRetainedGapLowerBoundMm':min(gaps),'hits':hits,'omittedOldBodies':sorted(omit)}


def main():
 parser=argparse.ArgumentParser();parser.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);parser.add_argument('--out',type=Path,required=True);a=parser.parse_args();parts,report=build();a.out.mkdir(parents=True,exist_ok=False);dst=a.out/'REMOTE_XIAO_two_corridor_launches_candidate.step'
 cq.Compound.makeCompound(list(parts.values())).exportStep(str(dst),precision_mode=1);restored=cq.importers.importStep(str(dst)).val();matches=m.verify_delta_roundtrip(list(parts.values()),restored.Solids(),set(range(len(parts))))
 # Do not assume reimport ordering; uniquely match by the checked properties.
 pool=list(restored.Solids());exact={}
 for name,s in parts.items():
  ids=[i for i,t in enumerate(pool) if max(abs(x-y) for x,y in zip(w.bbox(s),w.bbox(t)))<=1e-5 and abs(s.Volume()-t.Volume())<=1e-5 and abs(s.Area()-t.Area())<=1e-5 and (s.Center()-t.Center()).Length<=1e-5]
  if len(ids)!=1:raise ValueError('Reimport identity mismatch '+name)
  exact[name]=pool.pop(ids[0])
 result=screen(a.root.resolve(),exact);report.update(status='candidate_blocked' if result['hits'] else 'split_launches_native_screen_pass_not_installed',scene=result,stepMatches=len(matches),stepBlob=w.git_blob(dst),roundtrip=matches,completeRoutesAdded=0,finalClampDesigned=False)
 (a.out/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2));return 2 if result['hits'] else 0

if __name__=='__main__':raise SystemExit(main())
