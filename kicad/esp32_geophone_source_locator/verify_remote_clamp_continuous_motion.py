import argparse,json,math
from pathlib import Path
import cadquery as cq
from OCP.BRepPrimAPI import BRepPrimAPI_MakePrism
from OCP.gp import gp_Vec
from OCP.BRepAdaptor import BRepAdaptor_Surface
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_case_xiao_revision as case
import verify_remote_cad as cad
import verify_remote_xiao_angled_targets as c

def screw(y,travel):
    if not math.isfinite(travel) or travel<0:raise ValueError('Invalid travel')
    shaft=cq.Solid.makeCylinder(1,3+travel,cq.Vector(-24.2,y,14.45),cq.Vector(1,0,0));head=cq.Solid.makeCylinder(1.9,1.25+travel,cq.Vector(-21.2,y,14.45),cq.Vector(1,0,0))
    return w.one(shaft.fuse(head))

def face_envelopes(s,travel):
    if travel<=0 or not math.isfinite(travel):raise ValueError('Invalid travel')
    result=[('start','exact',s)]
    for i,f in enumerate(s.Faces()):
        typ=f.geomType();bb=w.bbox(f)
        if typ=='PLANE' and abs(f.normalAt().x)<1e-10:continue
        if typ=='CYLINDER' and abs(BRepAdaptor_Surface(f.wrapped).Cylinder().Axis().Direction().X())>1-1e-10:continue
        surf=BRepAdaptor_Surface(f.wrapped)
        # The exact pinned cover has half-cylinder and half-torus groove faces.
        # Their projection along X is single-valued; validate analytic parameter
        # ranges instead of assuming arbitrary curved faces can be extruded.
        exact=typ=='PLANE'
        if typ=='CYLINDER':
            ax=surf.Cylinder().Position()
            exact=abs(ax.XDirection().X()+1)<1e-9 and abs(ax.YDirection().X())<1e-9 and abs(ax.Direction().X())<1e-9 and abs(surf.FirstUParameter()-math.pi/2)<1e-8 and abs(surf.LastUParameter()-3*math.pi/2)<1e-8
        if typ=='TORUS':
            tor=surf.Torus();ax=tor.Position()
            exact=abs(ax.Direction().X()+1)<1e-9 and abs(ax.XDirection().X())<1e-9 and abs(ax.YDirection().X())<1e-9 and tor.MajorRadius()>tor.MinorRadius()>0 and surf.LastUParameter()-surf.FirstUParameter()<2*math.pi and abs(surf.FirstVParameter()-math.pi)<1e-8 and abs(surf.LastVParameter()-2*math.pi)<1e-8
        if exact:
            prism=cq.Shape.cast(BRepPrimAPI_MakePrism(f.wrapped,gp_Vec(travel,0,0),True,True).Shape());result.append((f'face:{i}','exact',w.one(prism)))
        else:
            # Entire swept face is enclosed by its AABB extended in translation direction.
            x0,y0,z0,x1,y1,z1=bb
            if min(x1+travel-x0,y1-y0,z1-z0)<=0:raise ValueError('Degenerate envelope')
            result.append((f'face:{i}','conservative',cq.Solid.makeBox(x1+travel-x0,y1-y0,z1-z0,cq.Vector(x0,y0,z0))))
    return result

def scene(root):
    manifest=m.pinned(root/'remote_stage_5_5_17_3_4_report.json','7ae08b1f95c35e0ff597f7180bebe53dd28db410')['preview']['models'];revision=m.pinned(root/'remote_case_xiao_revision_report.json','7af7c2b2d7f6652715d125b7d17fb76436854771');fixed=[]
    for r in manifest:
        if r['ref'] in m.PLACEHOLDERS:continue
        q=dict(r)
        for k,(name,_) in case.SOURCE.items():
            if r['ref']==name:
                rr=revision['models'][k];q['model']=rr['path'];assert w.git_blob(root/q['model'])==rr['gitBlob'];break
        fixed.extend((r['ref']+':'+str(i),s) for i,s in enumerate(cad.load_model(root,q,cq).Solids()))
    groups={k:w.load_step(root/m.MECH/n,sha,count) for k,n,sha,count in [('wires','REMOTE_xiao_three_routes_wires_candidate.step','25a51e335d3dd0c3204313ab446064b50a338bb8',68),('sockets','REMOTE_xiao_relocated_sockets_candidate.step','82f145ea46b4abde766fe95738faa10635bcd817',24),('hardware','REMOTE_xiao_relocated_hardware_candidate.step','fd82caa1314bdb67ab6ac762e0383447f848e8be',48)]}
    for k,v in groups.items():fixed.extend((f'{k}:{i}',s) for i,s in enumerate(v))
    return fixed,groups

def inspect(parts,fixed,omit):
    exact=[];uncertain=[];checks=0;near=0;totals={};bounds=[(n,t,w.bbox(t)) for n,t in fixed if n not in omit]
    for n,mode,s in parts:
        b=w.bbox(s)
        for name,t,bb in bounds:
            checks+=1
            if c.bound_gap(b,bb)>w.TOL:continue
            near+=1;v=w.common(s,t)
            if not math.isfinite(v):raise ValueError('Invalid common volume')
            if v>0:totals[name]=totals.get(name,0.)+v
            if v>w.TOL:(exact if mode=='exact' else uncertain).append({'envelope':n,'obstacle':name,'volumeMm3':v})
    aggregate=[{'obstacle':n,'sumUpperBoundMm3':v} for n,v in totals.items() if v>w.TOL]
    return {'checks':checks,'near':near,'exactHits':exact,'conservativeHits':uncertain,'aggregateUnresolved':aggregate,'maximumAggregateUpperBoundMm3':max(totals.values(),default=0.),'status':'collision' if exact else 'unresolved_conservative_overlap' if uncertain or aggregate else 'continuous_positive_volume_screen_pass'}

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();fixed,groups=scene(a.root.resolve());results={}
    for idx,y in [(45,7.),(47,11.1)]:
        original=groups['hardware'][idx];nominal=screw(y,0)
        if abs(original.Volume()-nominal.Volume())>w.TOL or abs(w.common(original,nominal)-nominal.Volume())>w.TOL:raise ValueError('Screw identity mismatch')
        results[str(idx)]=inspect([('analytic_screw_sweep','exact',screw(y,3.25))],fixed,{f'hardware:{idx}'});print(idx,results[str(idx)],flush=True)
    cover=groups['hardware'][43];parts=face_envelopes(cover,4.);results['cover']=inspect(parts,fixed,{'hardware:43','hardware:45','hardware:47'});print('COVER',len(parts),results['cover'],flush=True)
    a.out.write_text(json.dumps({'status':'current_clamp_continuous_screen_not_final_design','travelMm':{'screws':3.25,'cover':4.},'results':results,'limits':['Positive-volume native overlap threshold 1e-6 mm3; touching permitted','Screw translation only, not rotation or screwdriver access','Cover sweep is initial solid plus translated boundary-face prisms. Verified half-cylinder and half-torus projections are single-valued along X; other non-tangent curved faces use conservative swept AABBs. Tangent planar/cylindrical faces have zero swept volume. Any conservative hit is unresolved, not physical collision','Current V12 clamp only; no final strain relief, load, assembly qualification']},indent=2)+'\n')
    return 0 if all(r['status']=='continuous_positive_volume_screen_pass' for r in results.values()) else 2
if __name__=='__main__':raise SystemExit(main())
