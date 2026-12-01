import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_sensor_approaches as g
import search_remote_sensor_grid as grid
import generate_remote_xiao_clamp as clamp


def mount_hardware():
    out=[]
    for name,axis,sign,u,z,_ in g.MOUNTS:
        wall=27 if axis=='x' else 40;inner=wall-2
        def along(radius,depth,outer):
            xyz=(sign*outer,u,z) if axis=='x' else (u,sign*outer,z)
            d=(-sign,0,0) if axis=='x' else (0,-sign,0)
            return cq.Solid.makeCylinder(radius,depth,g.vec(xyz),g.vec(d))
        lo,hi=sorted((sign*inner,sign*(inner-1.75)));w=2.95/2
        b=(lo,u-w,z-w,hi,u+w,z+w) if axis=='x' else (u-w,lo,z-w,u+w,hi,z+w)
        insert=g.one(g.box(b).cut(along(1,1.75,inner)))
        screw=g.one(along(1,4,wall+.5).fuse(along(1.9,2,wall+2.5)))
        washer=g.one(along(2,.5,wall+.5).cut(along(1.1,.5,wall+.5)))
        out.extend([(name+':insert',insert),(name+':screw',screw),(name+':washer',washer)])
    return out


def material_interface(shape,start,kind,prior):
    for name,s in prior:
        if not name.startswith('REMOTE_36_terminal_'+kind):continue
        b=g.bb(s)
        if any(start[i]<b[i]-1e-6 or start[i]>b[i+3]+1e-6 for i in range(3)):continue
        if s.distance(shape)>1e-6 or g.common(s,shape)>g.TOL:continue
        union=s.fuse(shape)
        if union.isValid() and len(union.Solids())==1:return name
    return None


def validate(u_report,grid_report,root):
    prior=g.imports(root);obs=[(n,s) for n,s in prior if not n.startswith('REMOTE_initial_wire_drop_guide')]+g.module_obstacles()+g.mount_obstacles()+mount_hardware()+clamp.clamp()
    old=json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text());old={f"{r['key'][0]}:{r['key'][1]}":g.old_route(r) for r in old['routes'] if r['key'][0] not in ('JL1','JL2')}
    opts={};rejected=[]
    for kind,report in [('U',u_report),('grid',grid_report)]:
        for rec in report['routes']:
            k=rec['id'];start=rec['start']
            if kind=='U':
                outer,length,edges=g.make_candidate(start,rec['approachEnd'],rec['startTangent'],rec['leadMm'],rec['prefixMm']);tangent=rec['startTangent']
            else:
                tangent=grid.DIRS[rec['segments'][0]['d0']];(outer,length),edges=grid.build_segments(rec['segments'],start,tangent)
            hit=g.first_hit(outer,g.cached(obs+[(q,s) for q,s in old.items() if q!=k]))
            if hit:rejected.append({'id':k,'kind':kind,'reason':hit});continue
            core,_=g.sweep(edges,g.vec(start),g.vec(tangent),.16);jacket=g.one(outer.cut(core))
            if g.common(core,jacket)>g.TOL or abs(core.Volume()+jacket.Volume()-outer.Volume())>1e-5:raise ValueError('Material partition')
            interfaces={n:material_interface(s,start,n,prior) for n,s in [('copper',core),('insulation',jacket)]}
            if not all(interfaces.values()):rejected.append({'id':k,'kind':kind,'reason':'material_interface','details':interfaces});continue
            opts.setdefault(k,[]).append({'kind':kind,'record':rec,'outer':outer,'copper':core,'insulation':jacket,'interfaces':interfaces,'lengthMm':length,'arcs':sum(e.geomType()=='CIRCLE' for e in edges)})
            print(k,kind,'valid interfaces',flush=True)
    selected={};best={};best_length=math.inf;keys=sorted(opts,key=lambda k:len(opts[k]));checks=0;cache={}
    def search(i):
        nonlocal best,best_length,checks
        if len(selected)+len(keys)-i<len(best):return
        if i==len(keys):
            total=sum(opts[k][j]['lengthMm'] for k,j in selected.items())
            if len(selected)>len(best) or len(selected)==len(best) and total<best_length:best=dict(selected);best_length=total
            return
        k=keys[i]
        for j,c in enumerate(opts[k]):
            bad=False
            for q,v in selected.items():
                pair=tuple(sorted(((k,j),(q,v))))
                if pair not in cache:
                    other=opts[q][v]['outer'];a,b=g.bb(c['outer']),g.bb(other)
                    lower=math.sqrt(sum(max(0.,a[i]-b[i+3],b[i]-a[i+3])**2 for i in range(3)))
                    cache[pair]=lower<.1 and (g.common(c['outer'],other)>g.TOL or c['outer'].distance(other)<.1-1e-8);checks+=1
                if cache[pair]:bad=True;break
            if not bad:selected[k]=j;search(i+1);del selected[k]
        search(i+1)
    search(0);chosen={k:opts[k][j] for k,j in sorted(best.items())};pairs=[]
    for (a,s),(b,t) in itertools.combinations(chosen.items(),2):
        gap=s['outer'].distance(t['outer']);v=g.common(s['outer'],t['outer']);pairs.append({'a':a,'b':b,'gapMm':gap,'commonMm3':v})
        if v>g.TOL or gap<.1-1e-8:raise ValueError('Final pair overlap or insufficient jacket gap')
    records=[{'id':k,'source':v['kind'],'path':v['record'],'lengthMm':v['lengthMm'],'arcs':v['arcs'],'terminalMaterialInterfaces':v['interfaces'],'status':'approach_only'} for k,v in chosen.items()]
    allkeys=[f'{r}:{i}' for r,n in [('JG1',6),('JB1',6),('JGE1',2)] for i in range(1,n+1)]
    return {'stage':'5.5.17.4.5.3','status':'partial_release_blocked','cadquery':cq.__version__,'selected':records,'approachCount':len(chosen),'fullComponentWiresVerified':0,'unresolvedApproaches':sorted(set(allkeys)-set(chosen)),'totalApproachLengthMm':best_length,'pairs':pairs,'minWireGapMm':min((p['gapMm'] for p in pairs),default=None),'requiredCandidatePairGapMm':.1,'candidatePairChecks':checks,'staticObstacles':len(obs),'oldLaunchCount':len(old),'materialInterfaceCount':2*len(chosen),'rejectedAfterFinalScreen':rejected,'limits':['Approach paths terminate before nominal solder sites; no final component-side electrical joints','Exact prior terminal/socket/JL STEP blobs imported (housing STEP from verified earlier archive); reconstructed module/support/hardware keepouts, R14 provisional','Two finite searches, not proof of global optimum or no solution','No physical strain-relief qualification or actual soldered components']},chosen


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);ap.add_argument('--u',type=Path,required=True);ap.add_argument('--grid',type=Path,required=True);ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();a.out.mkdir(parents=True,exist_ok=False);report,selected=validate(json.loads(a.u.read_text()),json.loads(a.grid.read_text()),a.root);models={}
    for kind in ('copper','insulation'):
        if not selected:continue
        compound=cq.Compound.makeCompound([v[kind] for v in selected.values()]);path=a.out/f'REMOTE_sensor_approaches_{kind}_candidate.step';cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val()
        if not restored.isValid() or len(restored.Solids())!=len(selected) or abs(restored.Volume()-compound.Volume())>1e-5:raise ValueError('STEP roundtrip failed')
        models[path.name]={'solids':len(selected),'volumeMm3':compound.Volume()}
    report['models']=models;(a.out/'remote_sensor_approach_bundle_report.json').write_text(json.dumps(report,indent=2)+'\n');print('FINAL',len(selected),report['unresolvedApproaches'],report['totalApproachLengthMm'],report['minWireGapMm'],report['rejectedAfterFinalScreen'],flush=True)

if __name__=='__main__':main()
