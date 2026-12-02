import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_staggered_launches as st
import generate_remote_xiao_split_launches as split
import generate_remote_xiao_spatial_escape_candidate as spatial
import generate_remote_integrated_sensor_wires as w
import generate_remote_terminal_placement as placement
import generate_remote_xiao_relocation as m
import generate_remote_xiao_route12 as route12

OLD_SHA='35b145b364f9f8f14198d8ae9e1eba6c9145d9e1'

def short_bend(a,t):
    b=a+t*.1;edges=[cq.Edge.makeLine(a,b)];q=t.cross(cq.Vector(1,0,0)).normalized();q=q if q.z>=0 else -q;v=(t*math.cos(math.radians(5))+q*math.sin(math.radians(5))).normalized();end=spatial.bend(edges,b,t,v)
    return edges,end,v

def revised(pin):
    if pin not in (5,9):raise ValueError('Unexpected pin')
    parts,a,t,area=split.make(120,split.ASSIGNMENT[pin]);r=next(r for r in placement.pin_manifest() if r['ref']=='JX1' and r['pin']==pin);shift=cq.Vector(*r['origin']);a=a+shift;edges,end,v=short_bend(a,t);parts={k:s.translate(shift) for k,s in parts.items()};env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core))
    if any(w.common(env,parts[k])>w.TOL for k in ('metal','boot')):raise ValueError('Own metal or boot overlap')
    parts['copper']=w.join_contact(parts['copper'],core);parts['insulation']=w.join_contact(parts['insulation'],jacket)
    if any(w.common(s,t)>w.TOL for s,t in itertools.combinations(parts.values(),2)):raise ValueError('Material overlap')
    return parts,{'pin':pin,'start':a.toTuple(),'end':end.toTuple(),'tangent':v.toTuple(),'lengthMm':sum(e.Length() for e in edges),'leadMm':.1,'bendDeg':5,'contactAreaMm2':area}

def build(root,prior,route_path,route_sha):
    old=w.load_step(prior,OLD_SHA,24);groups={p:dict(zip(split.KINDS,old[i*4:i*4+4])) for i,p in enumerate(m.ODD)};records=[]
    for pin in (5,9):groups[pin],r=revised(pin);records.append(r)
    fixed,_=route12.scene(root);replacement=w.load_step(route_path,route_sha,2);fixed=[(n,s) for n,s in fixed if n not in ('wires:11','wires:42')]+list(zip(('wires:11','wires:42'),replacement))
    omit={f'wires:{o+p-1}' for o in (0,31) for p in m.ODD}|{f'hardware:{p-1}' for p in m.ODD}|{f'hardware:{36+i}' for i in range(6)}|{f'hardware:{i}' for i in range(42,48)};fixed=[(n,s,w.bbox(s)) for n,s in fixed if n not in omit]
    pairs=[st.pair(a,b) for a,b in itertools.combinations(groups.values(),2)];checks=[];gaps=[]
    for pin,parts in groups.items():
        count,gap=st.check_retained(parts,fixed);checks.append(count);gaps.append(gap);print('PIN',pin,count,gap,flush=True)
    return [s for group in groups.values() for s in group.values()],{'status':'six_bent_launch_candidates_not_installed','records':records,'pairChecks':len(pairs),'pairGapLowerBoundMm':min(pairs),'retainedChecks':sum(checks),'retainedGapLowerBoundMm':min(gaps),'completeRoutesAdded':0,'finalClampDesigned':False}

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--prior',type=Path,required=True);p.add_argument('--route12',type=Path,required=True);p.add_argument('--route12-sha',required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,r=build(a.root.resolve(),a.prior,a.route12,a.route12_sha);a.out.mkdir(parents=True,exist_ok=False);dst=a.out/'REMOTE_XIAO_six_bent_launch_candidates.step';cq.Compound.makeCompound(parts).exportStep(str(dst),precision_mode=1);matches=m.verify_delta_roundtrip(parts,cq.importers.importStep(str(dst)).val().Solids(),set(range(24)));r.update(stepMatches=len(matches),stepBlob=w.git_blob(dst));(a.out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
