import argparse,itertools,json,math
from pathlib import Path
import cadquery as cq
import generate_remote_sensor_harness as h
import generate_remote_integrated_sensor_wires as w
import generate_remote_sensor_approaches as g
import verify_remote_cad as cad

FIXTURE='remote_xiao_pad_source_fixture.json'
X=-22.035
R=.16

def world(px,py):return (-22.,round(20+px-108.4112,7),round(26.89-py+72.836,7))

def cyl(radius,y,z,depth=.035,x=X):return cq.Solid.makeCylinder(radius,depth,cq.Vector(x,y,z),cq.Vector(1,0,0))

def capsule(y,z,width,height):
    r=width/2;d=(height-width)/2
    if d<0:raise ValueError('Unsupported capsule')
    if d==0:return cyl(r,y,z)
    return w.one(g.box((X,y-r,z-d,-22.,y+r,z+d)).fuse(cyl(r,y,z-d),cyl(r,y,z+d)))

def pad_clearance(y,z,width,height,holes):
    r=width/2;d=(height-width)/2
    return min([r-math.hypot(y,max(0.,abs(z)-d))]+[math.hypot(y,z-offset)-radius for offset,radius in holes])

def choose_contact(width,height,holes):
    candidates=[(pad_clearance(i*.025,j*.025,width,height,holes),i*.025,j*.025) for i in range(-32,33) for j in range(-34,35)]
    best=max(candidates,key=lambda c:(c[0],-abs(c[2]),c[1]))
    if best[0]<R+.02:raise ValueError('Insufficient nominal copper disk')
    return best

def build(root):
    f=h.pinned(root/FIXTURE,'172a1252b8bb1b72ab699c282ed7433a847aa800');ep=h.pinned(root/'remote_endpoint_contract_candidate.json','ac4d04adbbd56e83bbc9ba6e02d64380aded7ac0')
    if f['sourceBlob']!='e6da89e5ac5c150002c689307f5b5aeaf94eb546' or f['backCopperThicknessMm']!=.035:raise ValueError('Unexpected source contract')
    pads={};meta={}
    for n,dx,dy,uid in f['u9Pads']:
        _,y,z=world(f['u9OriginMm'][0]+dx,f['u9OriginMm'][1]+dy);sgn=1 if dy>0 else -1
        holes=[(dy-sgn*7.62,(.889 if n==8 else .85)/2),(dy-sgn*8.89,.35)]
        width,height=f['u9SizeMm'];pad=w.one(capsule(y,z,width,height).cut(*[cyl(r,y,z+off,.037,X-.001) for off,r in holes]))
        key='U9:'+str(n);pads[key]=pad;meta[key]=(y,z,width,height,holes,uid)
    for name,px,py,d,uid,net in f['testPads']:
        _,y,z=world(px,py);key=name+':1';pads[key]=cyl(d/2,y,z);meta[key]=(y,z,d,d,[],uid)
    if len(pads)!=17:raise ValueError('Unexpected pad count')
    manifest=h.pinned(root/'remote_stage_5_5_17_3_4_report.json','7ae08b1f95c35e0ff597f7180bebe53dd28db410')['preview']['models'];m=next(p for p in manifest if p['ref']=='U301')
    if w.git_blob(root/m['model'])!='e6543e9fd433001b097b7b490c62ff0ff4825f5a':raise ValueError('XIAO STEP changed')
    native=cad.load_model(root,m,cq).Solids();records=[]
    for wire in ep['wires']:
        if not wire['id'].startswith('JX1:'):continue
        dst=wire['destination'];key=dst['sourcePad'];y,z,width,height,holes,uid=meta[key]
        if max(abs(a-b) for a,b in zip((-22.,y,z),dst['nominalWorldCenterMm']))>1e-6:raise ValueError('World coordinate drift '+key)
        point=cq.Vertex.makeVertex(-22.,y,z);native_hits=[i for i,s in enumerate(native) if w.bbox_gap(s,point)<=1e-6 and s.distance(point)<=1e-6]
        if native_hits!=[0]:raise ValueError('Unexpected native pad representation '+key)
        clearance,dy,dz=choose_contact(width,height,holes);disk=cyl(R,y+dy,z+dz)
        area=w.common(disk,pads[key])/.035
        if abs(area-math.pi*R*R)>1e-6:raise ValueError('Contact disk not on copper '+key)
        records.append({'id':wire['id'],'sourcePad':key,'sourceUUID':uid,'originalCenterMm':[-22.,y,z],'originalCenterCopperClearanceMm':pad_clearance(0,0,width,height,holes),'candidateContactCenterMm':[X,y+dy,z+dz],'copperDiskRadiusMm':R,'nominalCopperEdgeMarginMm':clearance-R,'nativeDiskAreaMm2':area,'originalNativeBodiesAtCenter':native_hits,'electricalLinkBlocked':bool(dst.get('seriesLink'))})
    return pads,records

def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();pads,records=build(a.root);a.out.mkdir(parents=True,exist_ok=False);path=a.out/'REMOTE_XIAO_back_pad_geometry_candidate.step';shape=cq.Compound.makeCompound(list(pads.values()));cq.exporters.export(shape,str(path));reimport=cq.importers.importStep(str(path)).val();matches=w.verify_roundtrip(pads,reimport.Solids())
    report={'status':'source_derived_pad_candidates_not_route_or_release','sourceFixtureBlob':w.git_blob(a.root/FIXTURE),'padSolids':len(pads),'targetCount':len(records),'oldCenterInsideDrillCount':sum(r['originalCenterCopperClearanceMm']<0 for r in records),'blockedElectricalLinks':sum(r['electricalLinkBlocked'] for r in records),'minNominalCopperEdgeMarginMm':min(r['nominalCopperEdgeMarginMm'] for r in records),'records':records,'stepRoundtrip':len(matches),'stepBlob':w.git_blob(path),'limits':['Only selected U9 and three testpoint copper shapes from nominal source, not complete PCB copper or plated barrels','Actual substrate model lacks through-hole geometry and native rear pads; new copper is a routing/contact candidate, not vendor manufacturing CAD','No XIAO wire route or physical solder/continuity qualification']};(a.out/'remote_xiao_pad_geometry_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))

if __name__=='__main__':main()
