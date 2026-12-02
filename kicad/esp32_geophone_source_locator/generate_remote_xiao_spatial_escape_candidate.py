import argparse,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_sensor_approaches as g
import verify_remote_xiao_angled_targets as c
import verify_remote_clamp_continuous_motion as motion

PARAMETERS={'pin':3,'leadMm':.1,'azimuthDeg':180,'tiltDeg':60,'twistDeg':-60,'spanMm':0.}

def bend(edges,a,t,v,r=3.):
    if not math.isfinite(r) or r<3:raise ValueError('Invalid radius')
    t=t.normalized();v=v.normalized();dot=max(-1.,min(1.,t.dot(v)));angle=math.acos(dot)
    if not 1e-5<angle<math.pi-1e-5:raise ValueError('Degenerate bend')
    q=(v-t*dot).normalized();b=a+t*(r*math.sin(angle))+q*(r*(1-math.cos(angle)));mid=a+t*(r*math.sin(angle/2))+q*(r*(1-math.cos(angle/2)))
    e=cq.Edge.makeThreePointArc(a,mid,b)
    if abs(e.radius()-r)>w.TOL:raise ValueError('Radius drift')
    edges.append(e);return b

def path(start,lead,azimuth,tilt,twist,span):
    if not all(map(math.isfinite,[lead,azimuth,tilt,twist,span])) or lead<.1 or span<0:raise ValueError('Invalid straight')
    a=cq.Vector(*start);t=cq.Vector(0,0,-1);up=-t;phi=math.radians(azimuth);q=cq.Vector(math.sin(phi),math.cos(phi),0);n=cq.Vector(math.cos(phi),-math.sin(phi),0)
    edges=[];b=w.line(edges,a,a+t*lead);b=bend(edges,b,t,q);b=w.line(edges,b,b+q*span)
    tilt,twist=map(math.radians,(tilt,twist));v=(up*math.cos(tilt)+(q*math.cos(twist)+n*math.sin(twist))*math.sin(tilt)).normalized()
    b=bend(edges,b,q,v);b=bend(edges,b,v,up)
    for e,f in zip(edges,edges[1:]):
        if (e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1)-f.tangentAt(0)).Length>w.TOL:raise ValueError('Non-tangent route')
    return a,t,edges,b

def build(root):
    fixed,_=motion.scene(root);omit={f'wires:{o+p-1}' for o in (0,31) for p in m.ODD}|{f'hardware:{i}' for i in range(42,48)};fixed=[(n,s) for n,s in fixed if n not in omit];sources={}
    for kind in ('copper','insulation'):
        name=f'REMOTE_outer_JX1_drop_{kind}_candidate.step';src=w.load_step(root/m.MECH/name,g.PRIOR_MODELS[name],6)
        for pin,s in zip(m.ODD,src):sources[pin,kind]=s;fixed.append((f'source:{pin}:{kind}',s))
    p=PARAMETERS;pin=p['pin'];launch=m.pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes'];start=next(r['start'] for r in launch if r['key']==['JX1',pin]);a,t,edges,d=path(start,*(p[k] for k in ('leadMm','azimuthDeg','tiltDeg','twistDeg','spanMm')))
    env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core));cache=c.ClearanceCache();gaps=[];hits=[]
    for name,s in fixed:
        if w.common(env,s)>w.TOL:hits.append({'obstacle':name,'reason':'overlap'})
        if name.startswith(('wires:','source:')) and not name.startswith(f'source:{pin}:'):
            gap=cache.gap(env,s);gaps.append(gap)
            if gap<.1-w.TOL:hits.append({'obstacle':name,'reason':'gap','gapLowerBoundMm':gap})
    parts={kind:w.join_contact(sources[pin,kind],s) for kind,s in [('copper',core),('insulation',jacket)]}
    report={'status':'escape_candidate_blocked' if hits else 'escape_candidate_native_screen_pass_not_installed','parameters':p,'startMm':start,'endMm':d.toTuple(),'lengthMm':sum(e.Length() for e in edges),'staticChecks':len(fixed),'retainedWireGapChecks':len(gaps),'minimumRetainedWireGapLowerBoundMm':min(gaps),'hits':hits,'completeRoutesAdded':0,'allSixCompatible':False,'omittedOldBodies':sorted(omit)}
    return parts,report

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,report=build(a.root.resolve());a.out.mkdir(parents=True,exist_ok=False);dst=a.out/'REMOTE_XIAO_JX1_3_spatial_escape_candidate.step';cq.Compound.makeCompound(list(parts.values())).exportStep(str(dst),precision_mode=1);matches=w.verify_roundtrip(parts,cq.importers.importStep(str(dst)).val().Solids());report.update(stepMatches=len(matches),stepBlob=w.git_blob(dst));(a.out/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2));return 2 if report['hits'] else 0
if __name__=='__main__':raise SystemExit(main())
