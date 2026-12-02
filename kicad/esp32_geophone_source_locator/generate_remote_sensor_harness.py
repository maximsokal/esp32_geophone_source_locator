import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_sensor_approaches as g
MECH=Path('3dmodels/mechanical')
KINDS=('copper','insulation')
INDEX={k:i for i,k in enumerate([f'JG1:{j}' for j in range(1,7)]+[f'JB1:{j}' for j in range(1,7)]+[f'JGE1:{j}' for j in range(1,3)],12)}
NAMES={k:f'REMOTE_36_terminal_{k}_candidate.step' for k in KINDS}
OUTPUT={k:f'REMOTE_36_terminal_{k}_sensor_harness_candidate.step' for k in KINDS}
ARTIFACTS=(('REMOTE_integrated_sensor_wires_candidate.step','15dfb3f14242e3e602c830b11f11c23f85aea1e5',26),('REMOTE_BMI_three_source_connected_candidates.step','2bcf9930d2ec3b5e4bc3bd3e339be45269060445',6),('REMOTE_BMI_3V3_source_connected_candidate.step','95e99b86f361028e73a95e6c63d03eb836a05d4b',2))

def pinned(path,sha):
    if w.git_blob(path)!=sha:raise ValueError('Source changed: '+str(path))
    return json.loads(path.read_text())

def select_at(pool,point):
    v=cq.Vertex.makeVertex(*point.toTuple())
    matches=[i for i,s in enumerate(pool) if w.bbox_gap(s,v)<=w.TOL and s.distance(v)<=w.TOL]
    if len(matches)!=1:raise ValueError('Missing or ambiguous solid: '+str(point.toTuple())+str(matches))
    return pool.pop(matches[0])

def probe(start,direction,kind):
    a=cq.Vector(*start);t=cq.Vector(*direction).normalized();r=t.cross(cq.Vector(0,0,1) if abs(t.z)<.9 else cq.Vector(1,0,0)).normalized()
    return a+t*.01+r*(.25 if kind=='insulation' else 0.)

def assemble(root,artifacts):
    prior=pinned(root/'remote_stage_5_5_17_4_5_3_report.json','dcc9194f422ef1bce9bf211e24750ab6053d0eab')
    records=pinned(root/'contacts_fixture.json',w.FIXTURE_SHA)['routes'];old={r['id']:r for r in prior['selected']}
    if len(old)!=10 or set(old)!={r[0] for r in records}:raise ValueError('Identity mismatch')
    originals={k:w.load_step(root/MECH/n,g.PRIOR_MODELS[n],36) for k,n in NAMES.items()};groups={k:list(v) for k,v in originals.items()}
    pool,three,one=[w.load_step(artifacts/n,sha,c) for n,sha,c in ARTIFACTS];solders={};routes={};info=[]
    launch={f"{r['key'][0]}:{r['key'][1]}":r for r in pinned(root/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')['routes']}
    for rec in records:
        key,_,start,end,target,*_=rec;edges,t=w.path_edges(rec);idx=INDEX[key];parts={};extensions={}
        for k in KINDS:
            if old[key]['terminalMaterialInterfaces'][k]!=NAMES[k]+':'+str(idx):raise ValueError('Wrong interface '+key)
            part=select_at(pool,probe(start,t.toTuple(),k));extensions[k]=part;groups[k][idx]=w.join_contact(originals[k][idx],part);parts[k]=groups[k][idx]
        for a,b in [(originals['copper'][idx],originals['insulation'][idx]),(originals['copper'][idx],extensions['insulation']),(originals['insulation'][idx],extensions['copper'])]:
            if w.common(a,b)>w.TOL:raise ValueError('Source/extension material conflict '+key)
        if key.startswith('JB1:'):
            solders[key]=select_at(pool,cq.Vector(*target)+cq.Vector(.15,.45,0));parts['solder']=solders[key];w.join_contact(parts['copper'],parts['solder'])
        routes[key]=cq.Compound.makeCompound(list(parts.values()));info.append({'id':key,'index':idx,'mode':'native_fusion'});print('FUSED',key,flush=True)
    for key in INDEX:
        if key in old:continue
        idx=INDEX[key];parts={};p=one if key=='JG1:1' else three;r=launch[key];start=r['start'];t=(cq.Vector(*r['arcStart'])-cq.Vector(*start)).normalized()
        for k in KINDS:
            s=select_at(p,probe(start,t.toTuple(),k));source=originals[k][idx];delta=source.cut(s).Volume()
            if not math.isfinite(delta) or delta>w.TOL or s.Volume()<=source.Volume():raise ValueError('Missing source material '+key+':'+k)
            groups[k][idx]=s;parts[k]=s
        routes[key]=cq.Compound.makeCompound(list(parts.values()));info.append({'id':key,'index':idx,'mode':'verified_prior_fusion'});print('PRESERVED',key,flush=True)
    if pool or three or one or len(solders)!=6 or set(routes)!=set(INDEX):raise ValueError('Incomplete harness')
    for k in KINDS:
        if len(groups[k])!=36 or any(groups[k][i] is not originals[k][i] for i in range(36) if i not in INDEX.values()):raise ValueError('Unrelated terminals modified')
    return groups,solders,routes,info

def solid_gap(a,b):
    # AABB separation is a rigorous lower bound. Use individual native solids,
    # not a compound-to-compound boundary distance, for close pairs.
    gap=w.bbox_gap(a,b)
    if gap<.1:gap=a.distance(b)
    if not math.isfinite(gap):raise ValueError('Invalid distance')
    return gap

def screen(groups,routes):
    pairs=[];hits=[]
    for (a,s),(b,t) in itertools.combinations(routes.items(),2):
        gap=min(solid_gap(u,v) for u in s.Solids() for v in t.Solids())
        if gap<.1-w.TOL:hits.append([a,b,gap])
        pairs.append({'a':a,'b':b,'gapLowerBoundMm':gap});print('PAIR',a,b,round(gap,6),flush=True)
    unchanged=[(k+':'+str(i),s) for k,values in groups.items() for i,s in enumerate(values) if i not in INDEX.values()]
    for key,s in routes.items():
        for name,t in unchanged:
            for u in s.Solids():
                if solid_gap(u,t)<=w.TOL and (v:=w.common(u,t))>w.TOL:hits.append([key,name,v])
    return {'sensorPairChecks':len(pairs),'sensorPairGapLowerBoundMm':min(p['gapLowerBoundMm'] for p in pairs),'sensorPairs':pairs,'sourceAndCrossMaterialChecks':30,'unmodifiedTerminalChecks':len(routes)*len(unchanged),'hits':hits}

def export(root,artifacts,out):
    groups,solders,routes,records=assemble(root,artifacts);result=screen(groups,routes);print('SCREEN',len(result['hits']),flush=True)
    out.mkdir(parents=True,exist_ok=False);(out/MECH).mkdir(parents=True);models={}
    for name,parts in [(OUTPUT[k],{str(i):s for i,s in enumerate(groups[k])}) for k in KINDS]+[('REMOTE_sensor_solder_candidates.step',solders)]:
        path=out/MECH/name;compound=cq.Compound.makeCompound(list(parts.values()));cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val()
        if not restored.isValid() or abs(restored.Volume()-compound.Volume())>1e-5:raise ValueError('STEP roundtrip '+name)
        matches=w.verify_roundtrip(parts,restored.Solids());models[name]={'solids':len(parts),'individualMatches':len(matches),'gitBlob':w.git_blob(path)};print('EXPORTED',name,len(matches),flush=True)
    result.update(status='candidate_blocked' if result['hits'] else 'sensor_harness_material_integration_pass_not_release',records=records,models=models,sourceReplacements=28,retainedOriginalBodies=44,nominalSensorWires=14,qualifiedFullWires=0,fullAssemblyVerified=False)
    (out/'remote_sensor_harness_report.json').write_text(json.dumps(result,indent=2)+'\n');return result

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();r=export(a.root,a.artifacts,a.out);print(json.dumps(r,indent=2));raise SystemExit(2 if r['hits'] else 0)
