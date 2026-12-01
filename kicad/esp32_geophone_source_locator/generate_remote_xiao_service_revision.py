import argparse
import itertools
import json
import math
from pathlib import Path
import cadquery as cq

TOL=1e-6
OLD_Y=26.28
NEW_Y=31.2
Z=19.
LANES=[10.75-.8*i for i in range(6)]
AXIS_X=-23.95
ODD_PINS=(1,3,5,7,9,11)
CENTERS={1:(27.5565,34.918),2:(25.0165,34.918),3:(22.4765,34.918),4:(19.9365,34.918),5:(17.3965,34.918),6:(14.8565,34.918),7:(22.4765,18.862),8:(25.0165,18.862),9:(27.5565,18.862),10:(18.7188,21.846),11:(16.1805,21.846),12:(26.0888,25.596)}


def box(b):
    return cq.Solid.makeBox(b[3]-b[0],b[4]-b[1],b[5]-b[2],cq.Vector(*b[:3]))


def cyl(r,h,p,d):
    return cq.Solid.makeCylinder(r,h,cq.Vector(*p),cq.Vector(*d))


def one(s):
    s=s.clean()
    if len(s.Solids())!=1 or not s.isValid() or not math.isfinite(s.Volume()) or s.Volume()<=0:raise ValueError('Invalid solid')
    return s


def common(a,b):
    p,q=a.BoundingBox(),b.BoundingBox()
    if min(p.xmax,q.xmax)-max(p.xmin,q.xmin)<=1e-7 or min(p.ymax,q.ymax)-max(p.ymin,q.ymin)<=1e-7 or min(p.zmax,q.zmax)-max(p.zmin,q.zmin)<=1e-7:return 0.
    v=a.intersect(b).Volume()
    if not math.isfinite(v) or v<-TOL:raise ValueError('Invalid common volume')
    return v


def mount(y=NEW_Y):
    if y not in (OLD_Y,NEW_Y):raise ValueError('Unsupported mount position')
    centers=(23.7465,26.2865);yl=min(y-2.2,centers[0]-.15);yh=max(y+2.2,centers[-1]+.15)
    block=box((-25,y-2.2,16.8,-22.6,y+2.2,21.2))
    parts=[box((-25,yl,17,-22.5,yh,17.5)),box((-25,yl,16.5,-22.5,yh,17.5))]
    parts += [box((-22.5,v-.15,17,-20.4,v+.15,18)) for v in centers]
    parts += [box((-22.5,v-.45,16.5,-20.4,v+.45,17)) for v in centers]
    bracket=one(block.fuse(*parts));pocket=box((-25,y-1.55,17.45,-23.1,y+1.55,20.55))
    if abs(common(bracket,pocket)-pocket.Volume())>TOL:raise ValueError('Incomplete pocket')
    bracket=one(bracket.cut(pocket))
    insert=one(box((-25,y-1.475,17.525,-23.25,y+1.475,20.475)).cut(cyl(1,1.75,(-25,y,Z),(1,0,0))))
    shaft=cyl(1,4,(-27.5,y,Z),(1,0,0));head=cyl(1.9,2,(-29.5,y,Z),(1,0,0))
    r=1.55/math.sqrt(3);pts=[cq.Vector(-29.5,y+r*math.cos(i*math.pi/3),Z+r*math.sin(i*math.pi/3)) for i in range(6)]
    socket=cq.Solid.extrudeLinear(cq.Wire.makePolygon(pts+[pts[0]]),[],cq.Vector(1.1,0,0))
    screw=one(shaft.fuse(head).cut(socket));washer=one(cyl(2,.5,(-27.5,y,Z),(1,0,0)).cut(cyl(1.1,.5,(-27.5,y,Z),(1,0,0))))
    return dict(bracket=bracket,insert=insert,screw=screw,washer=washer)


def tools():
    return {f'JX1:{i}':cyl(.5,2.9,(-22,y,z),(-1,0,0)) for i,(y,z) in CENTERS.items()}


def seat_area(bracket):
    substrate=box((-22,11.4275,18,-20.4,28.5725,35.78))
    if bracket.distance(substrate)>TOL or common(bracket,substrate)>TOL:raise ValueError('Seat invalid')
    return common(bracket,substrate.translate((0,0,-.01)))/.01


def wall_hole(y):return cyl(1.1,2,(-27,y,Z),(1,0,0))


def wall_coupon():return one(box((-27,22,15,-25,36,23)).cut(wall_hole(OLD_Y)))


def relocate_wall_hole(wall):
    old,new=wall_hole(OLD_Y),wall_hole(NEW_Y)
    if common(wall,old)>TOL or abs(common(wall,new)-new.Volume())>TOL:raise ValueError('Unexpected source wall geometry')
    updated=one(wall.fuse(old).cut(new))
    if abs(updated.Volume()-wall.Volume())>TOL or common(updated,new)>TOL or abs(common(updated,old)-old.Volume())>TOL:raise ValueError('Invalid wall replacement')
    return updated


def clamp_parts(reinforced=True,groove=.35):
    if not .30<=groove<=.36:raise ValueError('Invalid groove')
    base=box((-25,9.2,6.2,AXIS_X,12.6,11.3)).fuse(box((-25,5.3,11.3,-22.7,12.6,15.0)))
    cap=box((AXIS_X,9.2,6.2,-22.7 if reinforced else -23.2,12.6,11.3)).fuse(box((-22.7,5.3,11.3,-21.2,12.6,15.0)),box((AXIS_X,9.2,11.15,-21.2,12.6,11.3)))
    holes=[cyl(groove,3.42,(AXIS_X,9.19,z),(0,1,0)) for z in LANES]
    base=one(base.cut(*holes));cap=one(cap.cut(*holes));inserts={};screws={}
    for i,(y,z) in enumerate(((7.,13.1),(11.1,13.1))):
        pocket=cyl(1.35,1.75,(-22.7,y,z),(-1,0,0));base=one(base.cut(pocket))
        cap=one(cap.cut(cyl(1.1,1.52,(-21.19,y,z),(-1,0,0))))
        inserts[f'insert{i}']=one(pocket.cut(cyl(1.,1.77,(-22.69,y,z),(-1,0,0))))
        screws[f'screw{i}']=one(cyl(1.,3.,(-21.2,y,z),(-1,0,0)).fuse(cyl(1.9,1.25,(-21.2,y,z),(1,0,0))))
    return {'base':base,'cover':cap,**inserts,**screws}


def cover_backing(reinforced):return (-22.7 if reinforced else -23.2)-AXIS_X-.35


def witnesses():return {f'JX1:{i}':cyl(.35,3.4,(AXIS_X,9.2,z),(0,1,0)) for i,z in zip(ODD_PINS,LANES)}


def extensions():return {f'JX1:{i}':cyl(.35,2.3,(AXIS_X,9.2,z),(0,1,0)) for i,z in zip(ODD_PINS,LANES)}


def launch_shapes():
    result={}
    for j,i in enumerate(ODD_PINS):
        y=16+2.54*j;z=LANES[j];a=cq.Vector(AXIS_X,y,13.85);b=cq.Vector(AXIS_X,y,z+3);mid=b+cq.Vector(0,-3*(1-math.sqrt(.5)),-3*math.sqrt(.5));c=cq.Vector(AXIS_X,y-3,z);d=cq.Vector(AXIS_X,11.5,z)
        edges=[cq.Edge.makeLine(a,b),cq.Edge.makeThreePointArc(b,mid,c),cq.Edge.makeLine(c,d)]
        result[f'JX1:{i}']=one(cq.Solid.sweep(cq.Wire.makeCircle(.35,a,cq.Vector(0,0,-1)),[],cq.Wire.assembleEdges(edges),True,False))
    for j,i in enumerate((2,4,6,8,10,12)):
        y=16+2.54*j;sign=-1 if i==4 else 1;a=cq.Vector(-17.81,y,15.35);b=a+cq.Vector(.5,0,0);mid=b+cq.Vector(3*math.sqrt(.5),0,sign*3*(1-math.sqrt(.5)));c=b+cq.Vector(3,0,sign*3)
        edges=[cq.Edge.makeLine(a,b),cq.Edge.makeThreePointArc(b,mid,c)]
        result[f'JX1:{i}']=one(cq.Solid.sweep(cq.Wire.makeCircle(.35,a,cq.Vector(1,0,0)),[],cq.Wire.assembleEdges(edges),True,False))
    return result


def evaluate():
    old=mount(OLD_Y);new=mount();ts=tools();old_hits={k:[n for n,s in old.items() if common(s,t)>TOL] for k,t in ts.items()};old_hits={k:v for k,v in old_hits.items() if v}
    if set(old_hits)!={'JX1:8','JX1:9'}:raise ValueError('Baseline tool collision changed')
    minimum_tool_gap=min(s.distance(t) for s in new.values() for t in ts.values());area=seat_area(new['bracket'])
    if minimum_tool_gap<.1 or area<.9:raise ValueError('Support access or seat failed')
    clamp=clamp_parts();old_clamp=clamp_parts(False);ext=extensions();launch=launch_shapes();witness=witnesses()
    env={'XIAO':box((-22,9.5225,18,-17.2,32.8788,35.78)),'USB':box((-21.4,32.8788,21.64,-16.2,40,32.04)),'JX1_socket_nominal':box((-23.25,14.75,8.5,-18.21,29.95,14.5)),'main_PCB':box((-24.5,-37.5,4.4,24.5,37.5,6))}
    for i in (7,8,9):
        y,z=CENTERS[i]
        for x in (-22.,-20.4):env[f'pad:{i}:{x}']=box((x-.235,y-1.013,z-1.0625,x+.235,y+1.013,z+1.0625))
    named={**{'mount:'+k:v for k,v in new.items()},**{'clamp:'+k:v for k,v in clamp.items()}}
    hits=[];checks=0
    def screen(a,b):
        nonlocal checks
        for n,s in a.items():
            for k,t in b.items():
                checks+=1;v=common(s,t)
                if v>TOL:hits.append((n,k,v))
    for (n,s),(k,t) in itertools.combinations(named.items(),2):screen({n:s},{k:t})
    screen(named,env);screen(named,launch);screen(named,witness);screen(ext,env)
    screen(ext,launch)
    for k,s in ext.items():
        if abs(s.distance(launch[k]))>TOL or len(s.fuse(launch[k]).Solids())!=1:raise ValueError('Launch join failed '+k)
    gap=min(a.distance(b) for a,b in itertools.combinations(ext.values(),2));free=clamp_parts(groove=.33);compression=[sum(common(s,w) for s in (free['base'],free['cover'])) for w in witness.values()]
    if hits or gap<.1-TOL or min(compression)<=0:raise ValueError('Local collision or groove failure '+str(hits))
    for k,s in ext.items():
        z=s.BoundingBox().center.z;core=one(cyl(.16,2.3,(AXIS_X,9.2,z),(0,1,0)));jacket=one(s.cut(core))
        if abs(core.Volume()+jacket.Volume()-s.Volume())>TOL:raise ValueError('Material partition')
        named[k+':copper']=core;named[k+':insulation']=jacket
    wall=relocate_wall_hole(wall_coupon())
    if any(common(s,wall)>TOL for s in new.values()):raise ValueError('Coupon hardware collision')
    return {'stage':'5.5.17.4.5.4','status':'local_geometry_candidate_release_blocked','cadquery':cq.__version__,'oldMountYmm':OLD_Y,'newMountYmm':NEW_Y,'mountShiftMm':NEW_Y-OLD_Y,'oldToolHits':old_hits,'shortToolClear':12,'shortToolTotal':12,'minimumRevisedMountToolGapMm':minimum_tool_gap,'longToolAccessQualified':False,'seatAreaMm2':area,'oldCoverBackingMm':cover_backing(False),'newCoverBackingMm':cover_backing(True),'coverVolumeAddedMm3':clamp['cover'].Volume()-old_clamp['cover'].Volume(),'channelWebMm':.1,'guideCoverageMm':3.4,'addedLengthPerLaneMm':2.3,'extendedLaunches':6,'minExtensionGapMm':gap,'freeStateOverlapMm3':compression,'localCollisionChecks':checks,'collisionCount':len(hits),'qualifiedFullWires':0,'fullAssemblyVerified':False,'limits':['Reconstructed local mounts, launch paths and envelopes; not imported full assembly','Relocate case wall hole in future full assembly; coupon proof only','Cover backing increases geometric thickness, no load or material qualification','D11/D12 continuity and long tool approach remain unresolved']},named


def main():
    p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();report,parts=evaluate();a.out.mkdir(parents=True,exist_ok=False)
    shape=cq.Compound.makeCompound(list(parts.values()));path=a.out/'REMOTE_XIAO_service_revision_candidate.step';cq.exporters.export(shape,str(path));restored=cq.importers.importStep(str(path)).val()
    if not restored.isValid() or len(restored.Solids())!=len(parts) or abs(restored.Volume()-shape.Volume())>1e-5:raise ValueError('STEP roundtrip failed')
    report['stepRoundtrip']={'solids':len(parts),'volumeMm3':shape.Volume()}
    (a.out/'remote_xiao_service_revision_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))


if __name__=='__main__':main()
