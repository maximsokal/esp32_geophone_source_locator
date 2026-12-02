import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_relocation as m
import generate_remote_integrated_sensor_wires as w
import generate_remote_case_xiao_revision as case
import generate_remote_sensor_approaches as g
import verify_remote_cad as cad
import verify_remote_xiao_angled_targets as clearance

SELECTED={3:(.1,180),5:(.1,0),11:(4.1,185)}


def upturn(start,lead,phi):
    if not math.isfinite(lead) or not .1<=lead<=4.1 or not math.isfinite(phi):raise ValueError('Invalid upturn parameters')
    a=cq.Vector(*start);t=cq.Vector(0,0,-1);q=cq.Vector(math.sin(math.radians(phi)),math.cos(math.radians(phi)),0);edges=[]
    b=w.line(edges,a,a+t*lead);c=w.arc(edges,b,t,q);d=w.arc(edges,c,q,-t)
    return a,t,edges,d


def build(root,relocated):
    manifest=m.pinned(root/'remote_stage_5_5_17_3_4_report.json','7ae08b1f95c35e0ff597f7180bebe53dd28db410')['preview']['models'];revision=json.loads((root/'remote_case_xiao_revision_report.json').read_text());fixed=[]
    for r in manifest:
        if r['ref'] in m.PLACEHOLDERS:continue
        q=dict(r)
        for k,(name,sha) in case.SOURCE.items():
            if r['ref']==name:
                p=revision['models'][k];q['model']=p['path']
                if w.git_blob(root/q['model'])!=p['gitBlob']:raise ValueError('Revised geometry changed')
                break
        s=cad.load_model(root,q,cq);fixed.extend((r['ref']+':'+str(i),t) for i,t in enumerate(s.Solids()))
    omitted={f'wires:{o+p-1}' for o in (0,31) for p in m.ODD}|{f'hardware:{i}' for i in range(42,48)}
    for k,(name,sha,count) in m.OLD_MODELS.items():
        path=relocated/('REMOTE_xiao_relocated_'+k+'_candidate.step');solids=w.load_step(path,clearance.RELOCATED_BLOBS[k],count)
        fixed.extend((k+':'+str(i),s) for i,s in enumerate(solids) if k+':'+str(i) not in omitted)
    sources={}
    for kind in ('copper','insulation'):
        name=f'REMOTE_outer_JX1_drop_{kind}_candidate.step';src=w.load_step(root/m.MECH/name,g.PRIOR_MODELS[name],6)
        for pin,s in zip(m.ODD,src):sources[pin,kind]=s;fixed.append((f'source:{kind}:{pin}',s))
    records={r['key'][1]:r for r in m.pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes'] if r['key'][0]=='JX1'}
    cache=clearance.ClearanceCache();parts={};envs={};result=[];checks=0
    for pin,(lead,phi) in SELECTED.items():
        a,t,edges,d=upturn(records[pin]['start'],lead,phi);env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core))
        for name,s in fixed:
            checks+=1
            if w.common(env,s)>w.TOL:raise ValueError('Upturn collision '+str(pin)+' '+name)
        for kind,s in [('copper',core),('insulation',jacket)]:parts[f'JX1:{pin}:{kind}']=w.join_contact(sources[pin,kind],s)
        envs[pin]=env;result.append({'pin':pin,'leadMm':lead,'azimuthDeg':phi,'startMm':a.toTuple(),'endMm':d.toTuple(),'lengthMm':sum(e.Length() for e in edges),'endTangent':(0,0,1)})
    gaps=[]
    for (p,a),(q,b) in itertools.combinations(envs.items(),2):
        gap=cache.gap(a,b)
        if gap<.1-w.TOL:raise ValueError('Upturn pair clearance')
        gaps.append({'a':p,'b':q,'gapLowerBoundMm':gap})
    return parts,{'status':'partial_alternative_not_installed','records':result,'staticChecks':checks,'gaps':gaps,'minimumPairGapLowerBoundMm':min(r['gapLowerBoundMm'] for r in gaps),'omittedOldBodies':sorted(omitted),'allSixCompatible':False,'completeRoutesAdded':0}


def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--relocated',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,report=build(a.root.resolve(),a.relocated);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_three_upturn_candidates.step';cq.exporters.export(cq.Compound.makeCompound(list(parts.values())),str(path));restored=cq.importers.importStep(str(path)).val();report['stepMatches']=len(w.verify_roundtrip(parts,restored.Solids()));report['stepBlob']=w.git_blob(path);(a.out/'remote_xiao_upturn_candidates_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))


if __name__=='__main__':main()
