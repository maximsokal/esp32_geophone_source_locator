import argparse
import json
import math
from pathlib import Path
import cadquery as cq
import generate_remote_sensor_approaches as g
import search_remote_sensor_grid as grid

R_CORE=.16
MIN_GAP=.1
TARGETS={'JG1:2':('GND','pad_row_A_5'),'JG1:3':('CS','pad_row_B_4'),'JGE1:1':('G+','terminal_positive'),'JGE1:2':('G-','terminal_negative')}


def pad_geometry(group,record):
    bmi=group.startswith('pad_row_')
    def world(x,y,z):
        return g.vec((20-z,22+y,24.5+x) if bmi else (x,y,z+2))
    z=record['z'];low=record['low']
    if low>=z:raise ValueError('Invalid pad thickness')
    points=[world(x,y,z) for x,y in record['face']]
    wire=cq.Wire.makePolygon(points+[points[0]])
    face=cq.Face.makeFromWires(wire)
    inward=g.vec((1,0,0) if bmi else (0,0,-1))
    solid=g.one(cq.Solid.extrudeLinear(wire,[],inward*(z-low)))
    return face,solid,inward


def rebuild(record):
    key,kind,start,end,target,pin,group,params=record
    if kind=='U':
        lead,prefix,tangent=params
        outer,length,edges=g.make_candidate(start,end,tangent,lead,prefix)
    elif kind=='grid':
        segs=[dict(zip(('kind','a','b','d0','d1'),v)) for v in params]
        tangent=grid.DIRS[segs[0]['d0']]
        (outer,length),edges=grid.build_segments(segs,start,tangent)
    else:raise ValueError('Unknown path kind')
    if (edges[-1].positionAt(1)-g.vec(end)).Length>1e-6:raise ValueError('Route end mismatch: '+key)
    core,_=g.sweep(edges,g.vec(start),g.vec(tangent),R_CORE)
    return outer,core,edges,length


def evaluate(routes,faces,obstacles=()):
    by_id={r[0]:r for r in routes}
    if len(by_id)!=len(routes) or set(by_id)!=set(TARGETS)|{f'JB1:{i}' for i in range(1,7)}:raise ValueError('Unexpected prior approach identities')
    pads={k:pad_geometry(k,v) for k,v in faces.items()}
    if set(pads)!={v[1] for v in TARGETS.values()}:raise ValueError('Unexpected or missing pad geometry')
    rebuilt={k:rebuild(r) for k,r in by_id.items()}
    accepted={};records=[];blocked=[]
    for k,record in by_id.items():
        _,_,_,end,target,pin,group,_=record
        if k not in TARGETS:
            blocked.append({'id':k,'reason':'BMP plated barrel and rear-to-front path not modeled'});continue
        if (pin,group)!=TARGETS[k]:raise ValueError('Unexpected target identity: '+k)
        face,pad,direction=pads[group]
        outer,core,edges,length=rebuilt[k];a=g.vec(end);t=edges[-1].tangentAt(1).normalized()
        if (t-direction).Length>1e-6:raise ValueError('Non-tangent contact: '+k)
        extension=(g.vec(target)-a).dot(direction)
        if not math.isfinite(extension) or extension<=1e-6:raise ValueError('Invalid contact extension: '+k)
        b=a+direction*extension
        disk=cq.Face.makeFromWires(cq.Wire.makeCircle(R_CORE,b,direction))
        area=face.intersect(disk).Area()
        if abs(area-math.pi*R_CORE**2)>1e-6:raise ValueError('Incomplete nominal contact face: '+k)
        tip=g.one(cq.Solid.makeCylinder(R_CORE,extension,a,direction))
        if g.common(tip,core)>g.TOL or g.common(tip,pad)>g.TOL:raise ValueError('Unexpected interface penetration: '+k)
        g.one(tip.fuse(core));g.one(tip.fuse(pad))
        other=[(q,s[0]) for q,s in rebuilt.items() if q!=k]+[(q,s[1]) for q,s in pads.items() if q!=group]+list(accepted.items())
        gap=min(tip.distance(s) for _,s in other)
        hit=g.first_hit(tip,g.cached(other+list(obstacles)))
        if hit or gap<MIN_GAP-1e-8:
            blocked.append({'id':k,'reason':hit or 'insufficient other-route gap'});continue
        accepted[k]=tip
        records.append({'id':k,'pin':pin,'modelGroup':group,'start':list(end),'end':list(b.toTuple()),'extensionMm':extension,'priorApproachLengthMm':length,'candidateLengthMm':length+extension,'contactAreaMm2':area,'minimumOtherRouteGapMm':gap,'status':'nominal_bare_core_face_contact_only'})
    return {'stage':'5.5.17.4.5.4','status':'nominal_contacts_partial_release_blocked','cadquery':cq.__version__,'fullComponentWiresVerified':0,'priorApproachCount':len(by_id),'candidateContactCount':len(records),'unresolvedApproaches':['JG1:1','JG1:4','JG1:5','JG1:6'],'contacts':records,'blocked':blocked,'limits':['Only previously published approach paths reconstructed; no full assembly import','Exact nominal pad face vertices, no actual solder fillet or electrical qualification','BMP plated holes and geophone resistor installation unqualified','No change to existing assembly geometry or XIAO support']},accepted


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,required=True);parser.add_argument('--out',type=Path,required=True);args=parser.parse_args()
    data=json.loads(args.fixture.read_text());report,shapes=evaluate(data['routes'],data['faces']);args.out.mkdir(parents=True,exist_ok=False)
    if shapes:
        compound=cq.Compound.makeCompound(list(shapes.values()));path=args.out/'REMOTE_sensor_bare_core_contacts_candidate.step';cq.exporters.export(compound,str(path));restored=cq.importers.importStep(str(path)).val()
        if not restored.isValid() or len(restored.Solids())!=len(shapes) or abs(restored.Volume()-compound.Volume())>1e-6:raise ValueError('STEP roundtrip failed')
        report['stepRoundtrip']={'solids':len(shapes),'volumeMm3':compound.Volume()}
    (args.out/'remote_sensor_contact_candidates_report.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report,indent=2))

if __name__=='__main__':main()
