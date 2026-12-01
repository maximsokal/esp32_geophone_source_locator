import argparse
import itertools
import json
import math
from pathlib import Path

import cadquery as cq
from generate_remote_terminal_sleeve import build_sleeve, make_pin

PITCH = 2.54
CAVITY = 1.24
CHAMBER = 1.65
HEIGHT = 7.6
CAP_START = 5.8
CHAMBER_START = 6.2
APERTURE = .92
TOL = 1e-6
PATTERNS = ((2, 6), (1, 6), (1, 2), (5, 1))
SOCKETS = (
    ('JX1', (-23.25,14.75,8.5,-18.21,29.95,14.5)),
    ('JG1', (18.75,14.75,8.5,21.25,29.95,14.5)),
    ('JB1', (18.75,-31.25,8.5,21.25,-16.05,14.5)),
    ('JGE1', (-9.25,-22.25,8.5,-6.75,-17.21,14.5)),
    ('JL1', (9.75,32.75,8.5,22.41,35.25,14.5)),
    ('JL2', (-6.33,18.25,25.1,6.33,20.75,31.1)),
)
MODULES = {
    'XIAO':(-22,9.5225,18,-17.2,32.8788,35.78),
    'BMI':(17.4,13,18,20,31,31),
    'BMP':(20,-29.75,18,22.6,-18.25,33.5),
    'indicator_PCB':(-16,17.5,21,16,36.5,22.6),
    'USB_C':(-21.4,32.8788,21.64,-16.2,40,32.04),
    'RJ45':(-8.5,19,6,8.5,40,19.6),
    'GEO1':(-12.7,-12.7,2,12.7,12.7,35.3),
}
MOUNTS = (
    ('XIAO_lower_0','x',-1,12,19,(-25,13.38,17,-21.5,13.72,18)),
    ('XIAO_lower_1','x',-1,26.28,19,(-25,26.12,17,-21.5,26.44,18)),
    ('BMI_lower_0','x',1,13.65,19,(19.5,13.1,17,25,14.2,18)),
    ('BMI_lower_1','x',1,30.6,19,(19.5,30.3,17,25,30.9,18)),
    ('BMP_lower_0','x',1,-28,19,(22,-28.8,17,25,-27.2,18)),
    ('BMP_lower_1','x',1,-20,19,(22,-20.8,17,25,-19.2,18)),
    ('XIAO_upper_0','x',-1,11.5225,38.08,(-25,10.9225,36.08,-21.5,12.1225,37.08)),
    ('XIAO_upper_1','x',-1,29.8,38.08,(-25,30.2788,36.08,-21.5,31.4788,37.08)),
    ('BMI_upper_0','x',1,15,33.3,(19.5,14.4,31.3,25,15.6,32.3)),
    ('BMI_upper_1','x',1,29,33.3,(19.5,28.4,31.3,25,29.6,32.3)),
    ('BMP_upper_0','x',1,-27.75,35.8,(22.1,-28.35,33.8,25,-27.15,34.8)),
    ('BMP_upper_1','x',1,-20.25,35.8,(22.1,-20.85,33.8,25,-19.65,34.8)),
    ('indicator_lower_L','y',1,-13.5,18.8,(-15.5,35.5,20,-12,38,21)),
    ('indicator_lower_R','y',1,13.5,18.8,(12,35.5,20,15.5,38,21)),
    ('indicator_upper_L','y',1,-13.5,25,(-15.7,35.5,22.9,-15.3,38,23.9)),
    ('indicator_upper_R','y',1,13.5,25,(15.3,35.5,22.9,15.7,38,23.9)),
    ('indicator_rear_L','x',-1,18.65,18.8,(-25,18,16.3,-13.85,19.3,17.3)),
    ('indicator_rear_R','x',1,18.65,18.8,(13.85,18,16.3,25,19.3,17.3)),
)


def box(x0,y0,z0,x1,y1,z1):
    return cq.Solid.makeBox(x1-x0,y1-y0,z1-z0,cq.Vector(x0,y0,z0))


def one(shape):
    shape = shape.clean()
    if not shape.isValid() or len(shape.Solids()) != 1 or shape.Volume() <= 0:
        raise ValueError('Invalid single solid')
    return shape


def overlap(a,b):
    q,r=a.BoundingBox(),b.BoundingBox()
    if any(min(hi,other_hi)-max(lo,other_lo)<=1e-7 for lo,hi,other_lo,other_hi in ((q.xmin,q.xmax,r.xmin,r.xmax),(q.ymin,q.ymax,r.ymin,r.ymax),(q.zmin,q.zmax,r.zmin,r.zmax))):
        return 0.
    value=a.intersect(b).Volume()
    if not math.isfinite(value) or value < -TOL:
        raise ValueError('Invalid common volume')
    return value


def pin(width):
    return make_pin(width,6.)


def leaf(half_gap, sign):
    yz = [(.33,1.0),(half_gap,2.1),(half_gap,3.1),(.33,4.8),(.35,5.15),(.35,5.4),(.43,5.4),(.43,5.15),(.375,4.8),(half_gap+.045,3.1),(half_gap+.045,2.1),(.375,1.0)]
    points = [cq.Vector(-.24,sign*y,z) for y,z in yz]
    wire = cq.Wire.makePolygon(points+[points[0]])
    return cq.Solid.extrudeLinear(wire,[],cq.Vector(.48,0,0))


def build_contact(half_gap):
    if not math.isfinite(half_gap) or not .28 <= half_gap <= .325:
        raise ValueError('Invalid spring gap')
    sleeve = build_sleeve()
    return one(sleeve.fuse(leaf(half_gap,1),leaf(half_gap,-1)))


def square_void(x,y,w,z0,z1):
    return box(x-w/2,y-w/2,z0,x+w/2,y+w/2,z1)


def build_housing(cols,rows):
    if (cols,rows) not in PATTERNS:
        raise ValueError('Unsupported socket pattern')
    left,right=-1.25,(cols-1)*PITCH+1.25
    front,back=-1.25,(rows-1)*PITCH+1.25
    base=box(left,front,0,right,back,CAP_START)
    cap=box(left,front,CAP_START,right,back,HEIGHT)
    base_cuts=[]; cap_cuts=[]; tongues=[]; lock_holes=[]; locks=[]
    for i,j in itertools.product(range(cols),range(rows)):
        x,y=i*PITCH,j*PITCH
        base_cuts.extend((square_void(x,y,APERTURE,-.01,.21),square_void(x,y,CAVITY,.2,CAP_START+.01)))
        cap_cuts.extend((square_void(x,y,APERTURE,CAP_START-.01,CHAMBER_START+.01),square_void(x,y,CHAMBER,CHAMBER_START,HEIGHT+.01)))
    for edge,direction in ((left,1),(right,-1)):
        def local_box(a,b,y0,y1,z0,z1):
            xa,xb=sorted((edge+direction*a,edge+direction*b))
            return box(xa,y0,z0,xb,y1,z1)
        base_cuts.append(local_box(.14,.46,-.28,.28,4.95,CAP_START+.01))
        tongues.append(local_box(.16,.44,-.24,.24,5.0,CAP_START+.02))
        origin=cq.Vector(edge-direction*.01,0,5.35)
        axis=cq.Vector(direction,0,0)
        lock_holes.append(cq.Solid.makeCylinder(.14,.57,origin,axis))
        locks.append(cq.Solid.makeCylinder(.12,.55,cq.Vector(edge,0,5.35),axis))
    base=one(base.cut(*base_cuts,*lock_holes))
    cap=one(cap.fuse(*tongues).cut(*cap_cuts,*lock_holes))
    return base,cap,locks


def mount_shapes():
    result=[]
    for name,axis,sign,u,z,seat in MOUNTS:
        inner=25 if axis=='x' else 38
        lo,hi=sorted((sign*inner,sign*(inner-2.4)))
        block=(lo,u-2.2,z-2.2,hi,u+2.2,z+2.2) if axis=='x' else (u-2.2,lo,z-2.2,u+2.2,hi,z+2.2)
        parts=[box(*block),box(*seat)]
        if name.startswith('XIAO_'):
            centers=(13.5865,16.1265) if name.endswith('_0') else (23.7465,26.2865)
            lower='lower' in name
            za,zb=(17,18) if lower else (36.08,37.08)
            yl,yh=min(u-2.2,centers[0]-.15),max(u+2.2,centers[-1]+.15)
            parts=[box(*block),box(-25,yl,za,-22.5,yh,za+.5)]
            parts.extend(box(-22.5,v-.15,za,-20.4,v+.15,zb) for v in centers)
            if lower:
                parts.extend(box(-22.5,v-.45,16.5,-20.4,v+.45,17) for v in centers)
                parts.append(box(-25,yl,16.5,-22.5,yh,17.5))
        elif name.startswith('indicator_upper'):
            l,r=(-15.7,-11.5) if name.endswith('L') else (11.5,15.7)
            parts.append(box(l,37,22.9,r,38,23.9))
        elif name.startswith('indicator_rear'):
            l,r=(-15.15,-13.85) if name.endswith('L') else (13.85,15.15)
            parts.append(box(l,18,16.3,r,19.3,21))
        result.append((name,one(parts[0].fuse(*parts[1:]))))
    return result


def mount_screen(height=HEIGHT):
    if not math.isfinite(height) or height <= 0:
        raise ValueError('Invalid height')
    obstacles=mount_shapes()+[(n,box(*b)) for n,b in MODULES.items()]
    results=[]
    for ref,b in SOCKETS:
        envelope=box(*b[:5],b[2]+height)
        gaps=[]; hits=[]
        for name,obstacle in obstacles:
            v=overlap(envelope,obstacle)
            gaps.append((envelope.distance(obstacle),name))
            if v>TOL:
                hits.append({'obstacle':name,'commonMm3':v})
        gap,name=min(gaps)
        results.append({'ref':ref,'minGapMm':gap,'nearest':name,'hits':hits,'checks':len(obstacles)})
    return results


def tolerance_stack():
    values=[]
    bands=((1.24,1.26),(1.10,1.14),(1.63,1.67),(2.53,2.55),(6.18,6.22),(5.9,6.1),(.90,.94),(.285,.295),(.63,.65))
    for cavity,outer,chamber,pitch,start,tip,aperture,free,pin_width in itertools.product(*bands):
        values.append((cavity-outer,pitch-max(cavity,chamber),start-tip,(outer-aperture)/2,pin_width/2-free))
    keys=('minCavityFitMm','minWallMm','minPinTipGapMm','minContactStopOverlapMm','minSpringTravelMm')
    return dict(corners=len(values),**{k:min(x[i] for x in values) for i,k in enumerate(keys)})


def export_checked(shape,path):
    one(shape)
    cq.exporters.export(shape,str(path))
    restored=cq.importers.importStep(str(path)).val()
    one(restored)
    if abs(restored.Volume()-shape.Volume())>TOL:
        raise ValueError('STEP volume changed')


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--out',type=Path,required=True)
    args=parser.parse_args()
    args.out.mkdir(parents=True,exist_ok=False)
    base,cap,locks=build_housing(1,2)
    models={'REMOTE_socket_base_1x2_candidate':base,'REMOTE_socket_retainer_1x2_candidate':cap,'REMOTE_socket_lock_pin_candidate':locks[0],'REMOTE_spring_terminal_free_candidate':build_contact(.29),'REMOTE_spring_terminal_mated_candidate':build_contact(.32)}
    for name,shape in models.items():
        export_checked(shape,args.out/(name+'.step'))
    report=dict(stage='5.5.17.4.2',status='geometry_candidate_not_release',cadquery=cq.__version__,dimensions={'pitchMm':PITCH,'cavityMm':CAVITY,'crimpChamberMm':CHAMBER,'heightMm':HEIGHT,'chamberDepthMm':HEIGHT-CHAMBER_START,'freeSpringGapMm':.58,'matedGapMm':.64,'lockDiameterMm':.24,'lockBoreMm':.28},models={n:s.Volume() for n,s in models.items()},tolerance=tolerance_stack(),mountScreen=mount_screen(),rejectedHeightScreen=mount_screen(8.8),limits=['Source-code reconstructed conservative mount prisms, not imported full assembly STEP','Rigid prescribed deflection only; no spring force, fatigue, resistance or material qualification','Transverse lock pin requires retention and tool access validation','Crimp chamber is only 1.4 mm deep; no real crimp qualification','Candidate 1x2 STEP only; all four housing patterns generated in tests; no spatial PCB integration'])
    (args.out/'remote_stage_5_5_17_4_2_report.json').write_text(json.dumps(report,indent=2)+'\n')


if __name__=='__main__':
    main()
