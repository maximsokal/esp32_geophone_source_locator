import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_split_launches as split
import generate_remote_xiao_spatial_escape_candidate as spatial
import generate_remote_integrated_sensor_wires as w
import generate_remote_terminal_placement as p
import generate_remote_terminal_crimp as c
import generate_remote_socket_housing as h
import generate_remote_xiao_relocation as m
import verify_remote_clamp_continuous_motion as motion
import verify_remote_xiao_angled_targets as cl

HEIGHT_ANGLES={1:90,3:45,5:120,7:45,9:120,11:90}
LEAD=.5

def extension(a,t,angle,plane):
 if angle not in (0,15,30,45,60) or plane not in (0,90,180,270):raise ValueError('Unsupported bend')
 b=a+t*LEAD;edges=[cq.Edge.makeLine(a,b)];v=t
 if angle:
  qx=cq.Vector(1,0,0);qz=t.cross(qx).normalized();qz=qz if qz.z>=0 else -qz
  phi,d=map(math.radians,(plane,angle));v=(t*math.cos(d)+(qx*math.cos(phi)+qz*math.sin(phi))*math.sin(d)).normalized();b=spatial.bend(edges,b,t,v)
 return edges,b,v

def make(pin,angle,plane):
 az=split.ASSIGNMENT[pin];parts,a,t,area=split.make(HEIGHT_ANGLES[pin],az)
 stem_clip=h.box(-1.4,-2,0,2,2,8);old=w.one(split.baseline()['metal'].intersect(stem_clip));new=w.one(parts['metal'].intersect(stem_clip));check=c.pin_screen(parts)
 if old.cut(new).Volume()>w.TOL or new.cut(old).Volume()>w.TOL or check['metalPinOverlapMm3']>w.TOL or check['copperPinOverlapMm3']>w.TOL or check['metalPinDistanceMm']>w.TOL:raise ValueError('Mating geometry changed')
 rec=next(r for r in p.pin_manifest() if r['ref']=='JX1' and r['pin']==pin);shift=cq.Vector(*rec['origin']);a=a+shift;parts={k:s.translate(shift) for k,s in parts.items()};edges,end,v=extension(a,t,angle,plane);env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core))
 # No crossing own metal or boot; fusion requires a touching, non-overlapping interface.
 if any(w.common(env,parts[k])>w.TOL for k in ('metal','boot')):raise ValueError('Self collision')
 parts['copper']=w.join_contact(parts['copper'],core);parts['insulation']=w.join_contact(parts['insulation'],jacket)
 if w.common(parts['copper'],parts['insulation'])>w.TOL:raise ValueError('Material overlap')
 return parts,{'pin':pin,'crimpAngle':HEIGHT_ANGLES[pin],'azimuth':az,'bendAngle':angle,'bendPlane':plane,'start':a.toTuple(),'end':end.toTuple(),'tangent':v.toTuple(),'lengthMm':sum(e.Length() for e in edges),'metalContactAreaMm2':area}

def pair(a,b):
 cache=cl.ClearanceCache();gaps=[]
 for k,s in a.items():
  for n,t in b.items():
   d=w.bbox_gap(s,t)
   if d<=w.TOL and s.distance(t)<=w.TOL and w.common(s,t)>w.TOL:raise ValueError('Inter-contact overlap')
   if (k in ('copper','insulation') and n in ('copper','insulation')) or (k in ('metal','copper') and n in ('metal','copper')):
    if d<.1:d=cache.gap(s,t)
    if d<.1-w.TOL:raise ValueError('Inter-contact clearance')
    gaps.append(d)
 return min(gaps)

def retained(root):
 fixed,_=motion.scene(root);omit={f'wires:{o+pin-1}' for o in (0,31) for pin in m.ODD}|{f'hardware:{pin-1}' for pin in m.ODD}|{f'hardware:{36+i}' for i in range(6)}|{f'hardware:{i}' for i in range(42,48)}
 return [(n,s,w.bbox(s)) for n,s in fixed if n not in omit]

def check_retained(parts,fixed):
 cache=cl.ClearanceCache();gaps=[];checks=0
 for kind,s in parts.items():
  bb=w.bbox(s)
  for n,t,tb in fixed:
   checks+=1;d=cl.bound_gap(bb,tb)
   if d<=w.TOL and s.distance(t)<=w.TOL and w.common(s,t)>w.TOL:raise ValueError('Retained overlap '+n)
   if (kind in ('copper','insulation') and n.startswith('wires:')) or (kind in ('copper','metal') and (n.startswith('wires:') and int(n.split(':')[1])<31 or n.startswith('hardware:') and int(n.split(':')[1])<36)):
    if d<.1:d=cache.gap(s,t)
    if d<.1-w.TOL:raise ValueError('Retained clearance '+n)
    gaps.append(d)
 return checks,min(gaps)

def build(root):
 fixed=retained(root);groups={pin:make(pin,0,0) for pin in HEIGHT_ANGLES}
 for a,b in itertools.combinations(groups,2):pair(groups[a][0],groups[b][0])
 for pin,(parts,r) in groups.items():check_retained(parts,fixed)
 trials=[]
 for pin in (3,5,7,9,1,11):
  for angle,plane in itertools.product((30,15),(90,0,270,180)):
   try:
    parts,r=make(pin,angle,plane);checks,gap=check_retained(parts,fixed)
    pg=min(pair(parts,v[0]) for k,v in groups.items() if k!=pin);groups[pin]=parts,r;trials.append({'pin':pin,'angle':angle,'plane':plane,'status':'accepted','checks':checks,'gapLowerBoundMm':min(gap,pg)});break
   except Exception as e:trials.append({'pin':pin,'angle':angle,'plane':plane,'status':'rejected','reason':str(e)})
  print('PIN',pin,groups[pin][1],flush=True)
 final_pairs=[pair(groups[a][0],groups[b][0]) for a,b in itertools.combinations(groups,2)];checks=[];gaps=[]
 for parts,r in groups.values():n,d=check_retained(parts,fixed);checks.append(n);gaps.append(d)
 return {f'JX1:{pin}:{k}':s for pin,(parts,r) in groups.items() for k,s in parts.items()},{'status':'staggered_launch_candidates_not_installed','records':[r for _,r in groups.values()],'trials':trials,'retainedChecks':sum(checks),'retainedGapLowerBoundMm':min(gaps),'pairChecks':len(final_pairs),'pairGapLowerBoundMm':min(final_pairs),'completeRoutesAdded':0,'finalClampDesigned':False}

def main():
 p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,r=build(a.root.resolve());a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_staggered_bent_launch_candidates.step';cq.Compound.makeCompound(list(parts.values())).exportStep(str(path),precision_mode=1);rest=cq.importers.importStep(str(path)).val();matches=m.verify_delta_roundtrip(list(parts.values()),rest.Solids(),set(range(len(parts))));r.update(stepMatches=len(matches),stepBlob=w.git_blob(path));(a.out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
