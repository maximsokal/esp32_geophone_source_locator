import argparse
import itertools
import json
import math
from pathlib import Path
import cadquery as cq
from audit_remote_sensor_endpoints import SPECS, map_pads, transform, git_blob

R=3.
TOL=1e-6


def pad_groups():
    bmi={}
    for row,x,ys in [('A',-5,[-7.62,-5.08,-2.54,0,2.54,5.08,7.62]),('B',5,[-5.08,-2.54,0,2.54,5.08])]:
        for i,y in enumerate(ys,1):
            bmi[f'pad_row_{row}_{i}']={'center':[x,y,1.68],'bounds':[round(x-.825,6),round(y-.825,6),1.6,round(x+.825,6),round(y+.825,6),1.68],'parts':1,'radii':[.825]}
    bmp={}
    for i,(x,y,ri,ro) in enumerate([(-5.15,-3,1.4,1.68),(5.15,-3,1.4,1.68)]+[(x,4,.42,.78) for x in (-6.35,-3.81,-1.27,1.27,3.81,6.35)]):
        bmp[f'pad_ring_{i}']={'center':[x,y,1.68],'bounds':[round(x-ro,6),round(y-ro,6),1.6,round(x+ro,6),round(y+ro,6),1.68],'parts':16,'radii':[ri,ro]}
    geo={f'terminal_{s}':{'center':[x,0,33.3],'bounds':[x-1.5,-1.05,31.7,x+1.5,1.05,33.3],'parts':1,'radii':[1.830983]} for s,x in [('positive',5),('negative',-5)]}
    return [bmi,bmp,geo]


def endpoint_contract():
    return {'stage':'5.5.17.4.5.3','status':'nominal_model_geometry_only','modules':[{'ref':s[0],'step':s[1],'blob':s[2],'solidCount':n,'origin':list(s[3]),'rotationY':s[4],'pads':map_pads(s,q),'groups':q} for s,q,n in zip(SPECS,pad_groups(),(71,258,7))], 'sourceExtraction':'GitHub STEP entity vertex traversal; compact numeric fixture; not native source STEP import','limitations':['Unverified hardware electrical pin labels and solder geometry','BMI disks omit drilled holes, BMP rings omit plated barrel','R14 actual installed resistor/lead geometry unverified']}


def box(b):return cq.Solid.makeBox(b[3]-b[0],b[4]-b[1],b[5]-b[2],cq.Vector(*b[:3]))


def bb(s):
    b=s.BoundingBox();return (b.xmin,b.ymin,b.zmin,b.xmax,b.ymax,b.zmax)


def overlap(a,b):return all(min(a[i+3],b[i+3])-max(a[i],b[i])>1e-7 for i in range(3))


def common(a,b):
    if not overlap(bb(a),bb(b)):return 0.
    v=a.intersect(b).Volume()
    if not math.isfinite(v) or v < -TOL:raise ValueError('Invalid common volume')
    return v


def one(s):
    s=s.clean()
    if len(s.Solids())!=1 or not s.isValid() or s.Volume()<=0:raise ValueError('Invalid solid')
    return s


def vec(v):return cq.Vector(*v)


def line(edges,a,b):
    if (b-a).Length>1e-7:edges.append(cq.Edge.makeLine(a,b))
    return b


def arc(edges,a,t,q):
    b=a+(t+q)*R;m=a+t*(R*math.sqrt(.5))+q*(R*(1-math.sqrt(.5)))
    e=cq.Edge.makeThreePointArc(a,m,b)
    if abs(e.radius()-R)>1e-6:raise ValueError('Bad radius')
    edges.append(e);return b


def sweep(edges,origin,tangent,radius=.35):
    w=cq.Wire.assembleEdges(edges)
    return one(cq.Solid.sweep(cq.Wire.makeCircle(radius,origin,tangent),[],w,True,False)),w.Length()


def old_route(rec):
    a,b,m,c,d=map(vec,(rec[k] for k in ('start','arcStart','arcMid','arcEnd','end')));edges=[];line(edges,a,b);edges.append(cq.Edge.makeThreePointArc(b,m,c));line(edges,c,d)
    return sweep(edges,a,(b-a).normalized())[0]


def make_candidate(start,end,tangent,lead,prefix=0.):
    a=vec(start);e=vec(end);t=vec(tangent);edges=[];origin=a;initial=t
    if prefix:
        a=line(edges,a,a+t*prefix);q=vec((-1,0,0));a=arc(edges,a,t,q);t=q
    diff=e-a;axial=diff.dot(t);v=diff-t*axial;d=v.Length
    if d<2*R-1e-7 or lead<max(.1,axial+.1)-1e-7:raise ValueError('No U bend room')
    q=v.normalized();a=line(edges,a,a+t*lead);a=arc(edges,a,t,q);a=line(edges,a,a+q*(d-2*R));a=arc(edges,a,q,t*-1);line(edges,a,e)
    s,length=sweep(edges,origin,initial);return s,length,edges


PRIOR_MODELS={
'REMOTE_36_terminal_metal_candidate.step':'8466d6db6f61344a860b321b762c3f43e91224ff',
'REMOTE_36_terminal_copper_candidate.step':'011872f3deae0bc25254e95657a1ccfac437ba01',
'REMOTE_36_terminal_insulation_candidate.step':'70e13ebe9871da64f1c53c7959b8b95fc878011a',
'REMOTE_side_exit_socket_housings_reconstructed_candidate.step':'65b0bc9d9ba54445838a83bacb52395f2f7b2491',
'REMOTE_outer_JX1_drop_metal_candidate.step':'ac5e02f4c31b68b0eb254b92878146fbc4bc38e2',
'REMOTE_outer_JX1_drop_copper_candidate.step':'4bc8685e247dd9abd2bf965726754e2b8cc6dc3f',
'REMOTE_outer_JX1_drop_insulation_candidate.step':'c01e8c5ea839dc23c6e73c9dd96f1bf2f0a387e6',
'REMOTE_outer_JX1_drop_boot_candidate.step':'8aac5ebe01983a0eb2cc0c1dd095c0dc2d42cef9',
'REMOTE_initial_wire_drop_guide_candidate.step':'a93f43019819fbac07628a1560277a54814a4147',
'REMOTE_JL1_JL2_wire_copper_candidate.step':'a7cd1cab917edee07a863604493ab5db5365e32b',
'REMOTE_JL1_JL2_wire_insulation_candidate.step':'62e6c1341f1480f4dfee45c23678e8e449a54962'}


def imports(root):
    obs=[]
    for name,sha in PRIOR_MODELS.items():
        path=root/'3dmodels/mechanical'/name
        if git_blob(path.read_bytes())!=sha:raise ValueError('Source changed: '+name)
        for i,s in enumerate(cq.importers.importStep(str(path)).val().Solids()):
            if not s.isValid():raise ValueError('Invalid prior STEP')
            b=bb(s)
            if name.startswith('REMOTE_36_terminal') and b[0]<-21.5 and b[3]<-21.0 and 14<b[1]<30:continue
            obs.append((name+':'+str(i),s))
    return obs


def local_box(b,origin,rotation):
    corners=[transform(v,origin,rotation) for v in itertools.product(*[(b[i],b[i+3]) for i in range(3)])]
    return box(tuple(f(p[i] for p in corners) for f in (min,max) for i in range(3)))


def module_obstacles():
    out=[]
    bmi=[('PCB',(-6.5,-9,0,6.5,9,1.6)),('BMI160',(-1.45,-1.5,1.6,1.05,1.5,2.4)),('regulator',(-2.75,4.9,1.6,-.45,7.7,2.6))]
    for i,x in enumerate((-2.8,-1.3,.2)):
        for y in (-4.8,3.5):bmi.append((f'passive_{i}_{y}',(x-.375,y-.6,1.6,x+.375,y+.6,2.1)))
    bmp=[('PCB',(-7.75,-5.75,0,7.75,5.75,1.6)),('sensor_LGA',(-1.25,-2.35,1.6,1.25,.15,2.55)),('vent_marker',(-.77,-.77,2.55,-.43,-.43,2.6)),('capacitor',(-.65,-3.8,1.6,.65,-3,2.1))]
    for i,x in enumerate((-3.6,-1.2,1.2,3.6)):bmp.append((f'pullup_{i}',(x-.6,.875,1.6,x+.6,1.525,2)))
    for spec,found,parts in zip(SPECS,pad_groups(),(bmi,bmp,[])):
        for name,b in parts+[(n,q['bounds']) for n,q in found.items()]:out.append((spec[0]+':'+name,local_box(b,spec[3],spec[4])))
    out.extend((n,box(b)) for n,b in [('XIAO',(-22,9.5225,18,-17.2,32.8788,35.78)),('RJ45',(-8.5,19,6,8.5,40,19.6)),('USB_C',(-21.4,32.8788,21.64,-16.2,40,32.04)),('indicator_guard',(-16,17.5,20.4,16,36.5,23.2)),('GEO_body',(-12.7,-12.7,2,12.7,12.7,33.7)),('R14_provisional_keepout',(-4.8,-1.5,35.3,4.8,1.5,40.5))])
    out.append(('main_PCB',box((-24.5,-37.5,4.4,24.5,37.5,6)).cut(cq.Solid.makeCylinder(13,1.6,vec((0,0,4.4))))))
    return out


MOUNTS=(('XIAO_lower_0','x',-1,12,19,(-25,13.38,17,-21.5,13.72,18)),('XIAO_lower_1','x',-1,26.28,19,(-25,26.12,17,-21.5,26.44,18)),('BMI_lower_0','x',1,13.65,19,(19.5,13.1,17,25,14.2,18)),('BMI_lower_1','x',1,30.6,19,(19.5,30.3,17,25,30.9,18)),('BMP_lower_0','x',1,-28,19,(22,-28.8,17,25,-27.2,18)),('BMP_lower_1','x',1,-20,19,(22,-20.8,17,25,-19.2,18)),('XIAO_upper_0','x',-1,11.5225,38.08,(-25,10.9225,36.08,-21.5,12.1225,37.08)),('XIAO_upper_1','x',-1,29.8,38.08,(-25,30.2788,36.08,-21.5,31.4788,37.08)),('BMI_upper_0','x',1,15,33.3,(19.5,14.4,31.3,25,15.6,32.3)),('BMI_upper_1','x',1,29,33.3,(19.5,28.4,31.3,25,29.6,32.3)),('BMP_upper_0','x',1,-27.75,35.8,(22.1,-28.35,33.8,25,-27.15,34.8)),('BMP_upper_1','x',1,-20.25,35.8,(22.1,-20.85,33.8,25,-19.65,34.8)),('indicator_lower_L','y',1,-13.5,18.8,(-15.5,35.5,20,-12,38,21)),('indicator_lower_R','y',1,13.5,18.8,(12,35.5,20,15.5,38,21)),('indicator_upper_L','y',1,-13.5,25,(-15.7,35.5,22.9,-15.3,38,23.9)),('indicator_upper_R','y',1,13.5,25,(15.3,35.5,22.9,15.7,38,23.9)),('indicator_rear_L','x',-1,18.65,18.8,(-25,18,16.3,-13.85,19.3,17.3)),('indicator_rear_R','x',1,18.65,18.8,(13.85,18,16.3,25,19.3,17.3)))


def mount_obstacles():
    out=[]
    for name,axis,sign,u,z,seat in MOUNTS:
        inner=25 if axis=='x' else 38;lo,hi=sorted((sign*inner,sign*(inner-2.4)))
        block=(lo,u-2.2,z-2.2,hi,u+2.2,z+2.2) if axis=='x' else (u-2.2,lo,z-2.2,u+2.2,hi,z+2.2)
        parts=[box(block),box(seat)]
        if name.startswith('XIAO_'):
            centers=(13.5865,16.1265) if name.endswith('_0') else (23.7465,26.2865);lower='lower' in name;za,zb=(17,18) if lower else (36.08,37.08);yl,yh=min(u-2.2,centers[0]-.15),max(u+2.2,centers[-1]+.15)
            parts=[box(block),box((-25,yl,za,-22.5,yh,za+.5))]+[box((-22.5,v-.15,za,-20.4,v+.15,zb)) for v in centers]
            if lower:parts += [box((-22.5,v-.45,16.5,-20.4,v+.45,17)) for v in centers]+[box((-25,yl,16.5,-22.5,yh,17.5))]
        elif name.startswith('indicator_upper'):
            l,r=(-15.7,-11.5) if name.endswith('L') else (11.5,15.7);parts.append(box((l,37,22.9,r,38,23.9)))
        elif name.startswith('indicator_rear'):
            l,r=(-15.15,-13.85) if name.endswith('L') else (13.85,15.15);parts.append(box((l,18,16.3,r,19.3,21)))
        out.append((name,parts[0].fuse(*parts[1:])))
    return out


def cached(items):return [(n,s,bb(s)) for n,s in items]


def first_hit(s,obs):
    b=bb(s)
    if any(b[i]<(-25,-38,2)[i]-TOL or b[i+3]>(25,38,44)[i]+TOL for i in range(3)):return 'case_inner'
    for n,t,tb in obs:
        if overlap(b,tb) and common(s,t)>TOL:return n
    return None


def candidates(root):
    previous=json.loads((root/'remote_stage_5_5_17_4_5_report.json').read_text());routes={f"{r['key'][0]}:{r['key'][1]}":r for r in previous['routes']}
    endpoint=endpoint_contract();obs=imports(root)+module_obstacles()+mount_obstacles();old={k:old_route(r) for k,r in routes.items() if not k.startswith(('JL1:','JL2:'))}
    opts={};reasons={};details={}
    for ref,mod in zip(('JG1','JB1','JGE1'),endpoint['modules']):
        for i,pad in enumerate(mod['pads'],1):
            k=f'{ref}:{i}';start=routes[k]['start'];p=pad['world'];t=(0,0,1) if ref=='JGE1' or ref=='JB1' and i in (1,6) else (-1,0,0)
            end=[p[0]-.5,p[1],p[2]] if ref=='JG1' else [19.5,p[1],p[2]] if ref=='JB1' else [p[0]+(.8 if p[0]>0 else -.8),p[1],36.1]
            opts[k]=[];reasons[k]={};details[k]={'start':start,'approachEnd':end,'target':pad,'mode':'rear_through_hole_candidate' if ref=='JB1' else 'face_approach_candidate','qualified':False}
            localobs=cached(obs+[(q,s) for q,s in old.items() if q!=k]);prefixes=(.5,1.5) if ref=='JB1' and i in (1,6) else (0.,)
            for prefix in prefixes:
                a=vec(start);direction=vec(t)
                if prefix:a=a+direction*(prefix+R)+vec((-R,0,0));direction=vec((-1,0,0))
                axial=(vec(end)-a).dot(direction);minimum=max(.1,axial+.1)
                for extra in (0.,.4,.8,1.2,2.,3.):
                    lead=minimum+extra
                    try:s,length,edges=make_candidate(start,end,t,lead,prefix)
                    except (ValueError,RuntimeError):reasons[k]['geometry']=reasons[k].get('geometry',0)+1;continue
                    hit=first_hit(s,localobs)
                    if hit:reasons[k][hit]=reasons[k].get(hit,0)+1;continue
                    opts[k].append({'shape':s,'lengthMm':length,'leadMm':lead,'prefixMm':prefix,'startTangent':t,'edges':edges})
            print(k,len(opts[k]),reasons[k],flush=True)
    selected={};best={};checks=0;cache={};keys=sorted(opts,key=lambda k:len(opts[k]));nodes=0
    def search(i):
        nonlocal best,nodes,checks
        nodes+=1
        if len(selected)>len(best):best=dict(selected)
        if i==len(keys) or len(selected)+len(keys)-i<=len(best) or nodes>20000:return
        k=keys[i]
        for j,c in enumerate(opts[k]):
            bad=False
            for q,v in selected.items():
                pair=tuple(sorted(((k,j),(q,v))))
                if pair not in cache:cache[pair]=common(c['shape'],opts[q][v]['shape'])>TOL;checks+=1
                if cache[pair]:bad=True;break
            if bad:continue
            selected[k]=j;search(i+1);del selected[k]
        search(i+1)
    search(0);results=[];shapes=[]
    for k,j in sorted(best.items()):
        c=opts[k][j];d=details[k];core,_=sweep(c['edges'],vec(d['start']),vec(c['startTangent']),.16);jacket=one(c['shape'].cut(core));shapes.append((k,c['shape'],core,jacket));results.append({'id':k,**d,**{n:c[n] for n in ('lengthMm','leadMm','prefixMm','startTangent')},'minRadiusMm':R})
    return {'stage':'5.5.17.4.5.3','status':'approach_candidates_only_release_blocked','sourceEndpointContract':endpoint,'candidateCount':len(results),'routes':results,'blocked':[{'id':k,**details[k],'rejections':reasons[k]} for k in keys if k not in best],'optionCounts':{k:len(v) for k,v in opts.items()},'searchNodes':nodes,'searchPairChecks':checks,'screenObstacleCount':len(obs),'limits':['Only approach paths, not soldered endpoint connections; no physical routing release','Imported prior terminal/housing and JL STEP models, reconstructed module/mount obstacles and assumed R14 keepout, not complete assembly','Finite U-bend search; no solution is not proof of impossibility','No qualified strain relief or XIAO final routing']},shapes


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();a.out.mkdir(parents=True,exist_ok=False)
    report,shapes=candidates(a.root);models={}
    for n,i in [('copper',2),('insulation',3)]:
        if not shapes:continue
        compound=cq.Compound.makeCompound([s[i] for s in shapes]);path=a.out/f'REMOTE_sensor_approach_{n}_candidate.step';cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val();assert len(restored.Solids())==len(shapes) and restored.isValid() and abs(restored.Volume()-compound.Volume())<1e-5;models[path.name]={'solids':len(shapes),'volumeMm3':compound.Volume()}
    report['models']=models;report['pairHits']=[[a[0],b[0]] for a,b in itertools.combinations(shapes,2) if common(a[1],b[1])>TOL];assert not report['pairHits'];report['totalApproachLengthMm']=sum(r['lengthMm'] for r in report['routes']);(a.out/'remote_stage_5_5_17_4_5_3_report.json').write_text(json.dumps(report,indent=2)+'\n');print('RESULT',len(shapes),report['totalApproachLengthMm'],flush=True)

if __name__=='__main__':main()
