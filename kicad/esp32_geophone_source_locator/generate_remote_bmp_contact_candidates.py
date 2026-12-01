import argparse
import hashlib
import itertools
import json
import math
from pathlib import Path
import cadquery as cq

SOURCE_SHA='f9ab71d85c9ac55f036551ea5eacaef27e066c7e'
APPROACH_SHA='dcc9194f422ef1bce9bf211e24750ab6053d0eab'
PINS={'JB1:1':('VCC',6.35),'JB1:2':('GND',3.81),'JB1:3':('CSB',-3.81),'JB1:4':('SDO',-6.35),'JB1:5':('SCL',1.27),'JB1:6':('SDA',-1.27)}
STARTS={k:(19.5,-20.,round(25.75-x,6)) for k,(_,x) in PINS.items()}
R_CORE=.16
SOLDER_RADIUS=.60
SOLDER_HEIGHT=.30
TOL=1e-6


def world(x,y,z):return cq.Vector(20+z,-24+y,25.75-x)


def polygon(x,y,z,r,n):
    points=[world(x+r*math.cos(2*math.pi*i/n),y+r*math.sin(2*math.pi*i/n),z) for i in range(n)]
    return cq.Wire.makePolygon(points+[points[0]])


def prism(x,y,z,r,n,height):
    return cq.Solid.extrudeLinear(polygon(x,y,z,r,n),[],cq.Vector(height,0,0))


def module_geometry():
    board=cq.Solid.makeBox(1.6,11.5,15.5,cq.Vector(20,-29.75,18))
    holes=[(x,4,.42) for _,x in PINS.values()]+[(-5.15,-3,1.4),(5.15,-3,1.4)]
    board=board.cut(*[prism(x,y,-.01,r,24,1.62) for x,y,r in holes]).clean()
    if not board.isValid() or abs(board.Volume()-162.78794318899344*1.6)>TOL:raise ValueError('Board reconstruction mismatch')
    pads={k:prism(x,4,1.6,.78,16,.08).cut(prism(x,4,1.59,.42,16,.10)).clean() for k,(_,x) in PINS.items()}
    return board,pads


def one(shape):
    shape=shape.clean()
    if not shape.isValid() or len(shape.Solids())!=1 or shape.Volume()<=0:raise ValueError('Invalid solid')
    return shape


def common(a,b):return a.intersect(b).Volume()


def evaluate(starts=None,obstacles=()):
    if starts is None:starts=STARTS
    if set(starts)!=set(PINS):raise ValueError('Wrong route identities')
    board,pads=module_geometry();parts={};records=[]
    for k,(pin,x) in PINS.items():
        start=cq.Vector(*starts[k]);target=world(x,4,1.68)
        if (start-cq.Vector(*STARTS[k])).Length>TOL:raise ValueError('Misaligned source '+k)
        axis=cq.Vector(1,0,0);length=(target-start).dot(axis)+SOLDER_HEIGHT
        core=one(cq.Solid.makeCylinder(R_CORE,length,start,axis))
        cap=one(cq.Solid.makeCylinder(SOLDER_RADIUS,SOLDER_HEIGHT,target,axis).cut(core))
        face=cq.Face.makeFromWires(polygon(x,4,1.68,.78,16),[polygon(x,4,1.68,.42,16)])
        disk=cq.Face.makeFromWires(cq.Wire.makeCircle(SOLDER_RADIUS,target,axis))
        area=face.intersect(disk).Area()
        gap=core.distance(board)
        if gap<.25 or area<.5:raise ValueError('Insufficient hole or pad contact '+k)
        if any(common(s,o)>TOL for s in (core,cap) for o in [board,*pads.values(),*obstacles]):raise ValueError('Unexpected overlap '+k)
        one(core.fuse(cap));one(cap.fuse(pads[k]))
        for s in (core,cap):
            if any(s.distance(o)<.1-TOL for o in parts.values()):raise ValueError('Insufficient wire clearance '+k)
        parts[k+':core']=core;parts[k+':solder_candidate']=cap
        records.append({'id':k,'pin':pin,'bareLengthMm':length,'boardGapMm':gap,'solderPadFaceAreaMm2':area,'solderOuterRadiusMm':SOLDER_RADIUS,'solderHeightMm':SOLDER_HEIGHT})
    return {'stage':'5.5.17.4.5.4','status':'nominal_bmp_contact_candidates_only','candidateCount':len(records),'qualifiedFullWires':0,'contacts':records,'sourceBlob':SOURCE_SHA,'sourceApproachBlob':APPROACH_SHA,'boardVolumeMm3':board.Volume(),'limits':['Reconstructed nominal hole and pad polygons, not full assembly','Solder shape and dimensions are proposed CAD geometry, not measured or vendor approved','No plated barrel or electrical qualification','No actual route continuity, strain relief or case verification']},parts


def git_blob(data):return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()


def source_obstacles(root):
    path=root/'3dmodels/sensors/BMP280_GY6_candidate.step'
    if git_blob(path.read_bytes())!=SOURCE_SHA:raise ValueError('BMP source changed')
    path2=root/'remote_stage_5_5_17_4_5_3_report.json'
    if git_blob(path2.read_bytes())!=APPROACH_SHA:raise ValueError('Approach source changed')
    records={r['id']:r['path'] for r in json.loads(path2.read_text())['selected'] if r['id'].startswith('JB1:')}
    if set(records)!=set(STARTS):raise ValueError('Unexpected BMP approach identities')
    for k,r in records.items():
        if (cq.Vector(*r['approachEnd'])-cq.Vector(*STARTS[k])).Length>TOL:raise ValueError('Approach changed '+k)
    solids=cq.importers.importStep(str(path)).val().Solids()
    if len(solids)!=258 or any(not s.isValid() for s in solids):raise ValueError('Invalid source STEP')
    return [s.rotate((0,0,0),(0,1,0),90).translate((20,-24,25.75)) for s in solids]


def export_checked(parts,path):
    shape=cq.Compound.makeCompound(list(parts.values()));cq.exporters.export(shape,str(path));restored=cq.importers.importStep(str(path)).val()
    if not restored.isValid() or len(restored.Solids())!=len(parts) or abs(restored.Volume()-shape.Volume())>TOL:raise ValueError('STEP roundtrip failed')
    return {'solids':len(parts),'volumeMm3':shape.Volume()}


def main():
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    obs=source_obstacles(a.root) if a.root else []
    report,parts=evaluate(obstacles=obs);a.out.mkdir(parents=True,exist_ok=False)
    report['sourceStepImported']=bool(obs);report['stepRoundtrip']=export_checked(parts,a.out/'REMOTE_BMP280_contact_candidates.step')
    (a.out/'remote_bmp_contact_candidates_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))


if __name__=='__main__':main()
