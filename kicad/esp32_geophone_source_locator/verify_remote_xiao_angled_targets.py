import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_relocation as m
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_service_revision as x
import generate_remote_case_xiao_revision as case
import verify_remote_cad as cad

def target(center,sign,x_corridor=-23.5):
    p=cq.Vector(*center);t=cq.Vector(0,0,sign);right=cq.Vector(1,0,0);ang=math.pi/6;direction=t*math.cos(ang)+right*math.sin(ang);straight=(p.x-x_corridor-3*(1-math.cos(ang)))/math.sin(ang);bare=.8
    if straight<=bare:raise ValueError('Insufficient straight terminal segment')
    b=cq.Vector(x_corridor,p.y,p.z-sign*(straight*math.cos(ang)+3*math.sin(ang)));a=b-t*.5;mid=b+t*(3*math.sin(ang/2))+right*(3*(1-math.cos(ang/2)));c=b+t*(3*math.sin(ang))+right*(3*(1-math.cos(ang)));end=p-direction*bare
    edges=[cq.Edge.makeLine(a,b),cq.Edge.makeThreePointArc(b,mid,c),cq.Edge.makeLine(c,end)]
    if abs(edges[1].radius()-3)>w.TOL:raise ValueError('Radius drift')
    envelope=w.sweep(edges,a,t,.35);tip=w.one(cq.Solid.makeCylinder(.16,bare+.4,end,direction).intersect(x.box((-25,-38,2,p.x,38,44))))
    return envelope,tip,a.toTuple(),t.toTuple(),sum(e.Length() for e in edges)+bare

RELOCATED_BLOBS={'wires':'dec22afa7592274f11c5d0b9c9525ff9459ac6ca','sockets':'82f145ea46b4abde766fe95738faa10635bcd817','hardware':'fd82caa1314bdb67ab6ac762e0383447f848e8be'}


def bound_gap(a,b):
    return math.sqrt(sum(max(0.,a[i]-b[i+3],b[i]-a[i+3])**2 for i in range(3)))


class ClearanceCache:
    def __init__(self):
        self.bounds={}
        self.faces={}
        self.nativeFaceChecks=0

    def box(self,s):
        key=id(s)
        if key not in self.bounds:self.bounds[key]=(s,w.bbox(s))
        return self.bounds[key][1]

    def face_boxes(self,s):
        key=id(s)
        if key not in self.faces:self.faces[key]=[(f,w.bbox(f)) for f in s.Faces()]
        return self.faces[key]

    def gap(self,a,b):
        d=bound_gap(self.box(a),self.box(b))
        if d>=.1:return d
        # Surface distances alone cannot detect containment or other positive-volume overlap.
        volume=w.common(a,b)
        if not math.isfinite(volume):raise ValueError('Invalid common volume')
        if volume>w.TOL:return 0.
        result=math.inf
        for sa,ba in self.face_boxes(a):
            for sb,bb in self.face_boxes(b):
                d=bound_gap(ba,bb)
                if d<.1:
                    d=sa.distance(sb);self.nativeFaceChecks+=1
                if not math.isfinite(d):raise ValueError('Invalid face distance')
                result=min(result,d)
        if not math.isfinite(result):raise ValueError('Missing face distance')
        return result


def separated_gap(a,b):
    return ClearanceCache().gap(a,b)


def verify(root,pad_path,report_path,relocated):
    pads=w.load_step(pad_path,'29fcec3d87a2a79b2ee574667495de71fd82155d',17);records=m.pinned(report_path,'f0fc643217cf92e9fa55db2c2c478d16647728bd')['records']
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
    # The exact new partial assembly STEP groups are the obstacle set.
    for k in m.OLD_MODELS:
        path=relocated/('REMOTE_xiao_relocated_'+k+'_candidate.step');solids=w.load_step(path,RELOCATED_BLOBS[k],m.OLD_MODELS[k][2])
        fixed.extend((k+':'+str(i),t) for i,t in enumerate(solids))
    fixed += [('pad:'+str(i),s) for i,s in enumerate(pads)];parts={};result=[]
    for r in records:
        n=int(r['id'].split(':')[1])
        if n==2:continue
        padkey=r['sourcePad'];idx=int(padkey.split(':')[1])-1 if padkey.startswith('U9:') else {'TP13:1':14,'TP14:1':15,'TP3:1':16}[padkey]
        corridor=-24.1 if n==12 else -23.5
        outer,tip,start,tangent,length=target(r['candidateContactCenterMm'],1 if n<=6 else -1,corridor);p=pads[idx];united=w.join_contact(p,tip);area=(p.Area()+tip.Area()-united.Area())/2
        if abs(area-math.pi*.16**2/.5)>1e-6:raise ValueError('Contact area '+r['id'])
        parts[r['id']+':envelope']=outer;parts[r['id']+':tip']=tip;result.append({'id':r['id'],'sourcePad':padkey,'startMm':start,'tangent':tangent,'lengthMm':length,'xCorridorMm':corridor,'contactAreaMm2':area,'electricalBlocked':r['electricalLinkBlocked']})
    screen=m.scan(parts,fixed);gaps=[];cache=ClearanceCache()
    for a,b in itertools.combinations(result,2):
        sa=[parts[a['id']+':'+k] for k in ('envelope','tip')];sb=[parts[b['id']+':'+k] for k in ('envelope','tip')];gap=min(cache.gap(s,t) for s in sa for t in sb);gaps.append(gap)
    # Enforce actual wire gap to the previously finished JX1:2 and all other existing wire bodies.
    wgaps=[]
    for n,s in parts.items():
        for name,t in fixed:
            if name.startswith('wires:'):
                wgaps.append(cache.gap(s,t))
    print('GAPS',len(gaps),min(gaps),len(wgaps),min(wgaps),flush=True)
    if screen['hits'] or min(gaps)<.1-w.TOL or min(wgaps)<.1-w.TOL:raise ValueError('Target set clearance blocked')
    return parts,{'status':'terminal_approaches_only_not_full_routes','records':result,'screen':screen,'targetPairChecks':len(gaps),'minimumTargetGapLowerBoundMm':min(gaps),'existingWireGapLowerBoundMm':min(wgaps),'completeRoutesAdded':0,'existingWirePairChecks':len(wgaps),'nativeFaceChecks':cache.nativeFaceChecks}

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--pads',type=Path,required=True);p.add_argument('--pad-report',type=Path,required=True);p.add_argument('--relocated',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args();parts,report=verify(a.root.resolve(),a.pads,a.pad_report,a.relocated);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_angled_target_approaches_candidate.step';shape=cq.Compound.makeCompound(list(parts.values()));cq.exporters.export(shape,str(path));restored=cq.importers.importStep(str(path)).val();matches=w.verify_roundtrip(parts,restored.Solids());report['stepMatches']=len(matches);report['stepBlob']=w.git_blob(path);(a.out/'remote_xiao_angled_targets_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))
if __name__=='__main__':main()
