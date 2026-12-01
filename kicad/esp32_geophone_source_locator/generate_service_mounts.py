import cadquery as cq
import argparse, json, math
import shutil, re, hashlib
from pathlib import Path
TOL=1e-6
# world frame: X sides, +Y RJ45, Z up
# name, wall axis/sign, center along wall, center z, seat box
MOUNTS=[
('XIAO_lower_0','x',-1,12,19,(-25,11.2,17,-21.5,12.8,18)),
('XIAO_lower_1','x',-1,31.2,19,(-25,30.4,17,-21.5,32,18)),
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
]
ENV={
'XIAO':(-22,9.5225,18,-17.2,32.8788,35.78),
'BMI':(17.4,13,18,20,31,31),
'BMP':(20,-29.75,18,22.6,-18.25,33.5),
'indicator_PCB':(-16,17.5,21,16,36.5,22.6),
'USB_C':(-21.4,32.8788,21.64,-16.2,40,32.04),
'JX1_socket':(-23.25,14.75,8.5,-18.21,29.95,14.5),
'RJ45':(-8.5,19,6,8.5,40,19.6),
'GEO1':(-12.7,-12.7,2,12.7,12.7,35.3),
}
# conservative 4 corner boss envelopes from prior M2.5 mount geometry
for s in [-1,1]:
 for y in [-35,35]:
  ENV[f'corner_{s}_{y}']=(min(s*25,s*18.5),y-2.5,36, max(s*25,s*18.5),y+2.5,44)
ENV['old_boss_L_35_body_1']=(-25,32,36,-23.8,33.9,41)
ENV['old_boss_L_35_body_2']=(-23.8,32,36,-20.2,33.2,41)
# Stage 5.5.15 wire route segments potentially adjacent to BMI upper mount.
CABLE_POINTS=[(19.5,31.927051,35.45317),(19.5,31.700336,35.51711),(19.5,31.469303,35.563065),(19.5,31.235377,35.590752),(19.5,31,35.6),(19.5,22.5,35.6)]
def box(b):return cq.Solid.makeBox(b[3]-b[0],b[4]-b[1],b[5]-b[2],cq.Vector(*b[:3]))
def cyl(r,length,axis,sgn,u,z,offset):
 p=(sgn*offset,u,z) if axis=='x' else (u,sgn*offset,z)
 v=(-sgn,0,0) if axis=='x' else (0,-sgn,0)
 return cq.Solid.makeCylinder(r,length,cq.Vector(*p),cq.Vector(*v))
def one(s):
 if not s.isValid() or len(s.Solids())!=1 or not math.isfinite(s.Volume()) or s.Volume()<=0:raise ValueError('invalid single solid')
 return s

def overlap(a,b):
 q=a.BoundingBox();r=b.BoundingBox()
 if any(min(x,y)-max(l,m)<=1e-7 for x,y,l,m in ((q.xmax,r.xmax,q.xmin,r.xmin),(q.ymax,r.ymax,q.ymin,r.ymin),(q.zmax,r.zmax,q.zmin,r.zmin))):return 0
 v=a.intersect(b).Volume()
 if not math.isfinite(v) or v < -TOL:raise ValueError('invalid common volume')
 return v

def build(case):
 holes=[]; brackets=[]; screws=[]; mountdata=[]; hits=[]
 for name,axis,sign,u,z,seat in MOUNTS:
  wall=27 if axis=='x' else 40; inner=wall-2
  # custom tapped metal brackets. 2.4 mm engagement block, 4x4 cross-section.
  lo,hi=sorted((sign*inner,sign*(inner-2.4)))
  block=(lo,u-2,z-2,hi,u+2,z+2) if axis=='x' else (u-2,lo,z-2,u+2,hi,z+2)
  parts=[box(block),box(seat)]
  if name.startswith('indicator_upper'):
   l,r=(-15.7,-11.5) if name.endswith('L') else (11.5,15.7)
   parts.append(box((l,37,22.9,r,38,23.9)))
  if name.startswith('indicator_rear'):
   l,r=(-15.15,-13.85) if name.endswith('L') else (13.85,15.15)
   parts.append(box((l,18,16.3,r,19.3,21)))
  bore=cyl(1.0,2.4,axis,sign,u,z,inner)
  try: bracket=one(parts[0].fuse(*parts[1:]).cut(bore).clean())
  except ValueError as e: raise ValueError(name) from e
  hole=cyl(1.1,2,axis,sign,u,z,wall)
  # M2x4 nominal smooth thread-envelope + head, not a simulated thread
  shaft=cyl(1,4,axis,sign,u,z,wall);head=cyl(1.9,1.2,axis,sign,u,z,wall+1.2)
  screw=one(shaft.fuse(head).clean())
  holes.append(hole);brackets.append((name,bracket));screws.append((name,screw))
  mountdata.append({'name':name,'axis':axis,'sign':sign,'u':u,'z':z,'wallHoleCommonMm3':overlap(case,hole),'expectedWallHoleMm3':math.pi*1.1**2*2,'engagementMm':2})
 newcase=one(case.cut(*holes).clean())
 allparts=brackets+screws
 for i,(n,a) in enumerate(allparts):
  v=overlap(newcase,a)
  if v>TOL:hits.append(['case',n,v])
  for j,(m,b) in enumerate(allparts[:i]):
   v=overlap(a,b)
   if v>TOL:hits.append([('bracket' if i<len(brackets) else 'screw')+':'+n,('bracket' if j<len(brackets) else 'screw')+':'+m,v])
  for m,b in ENV.items():
   v=overlap(a,box(b))
   if v>TOL:hits.append([n,m,v])
 # Conservative capsules around sampled cable segments. Radius uses full report wire value.
 cable=[]
 for a,b in zip(CABLE_POINTS,CABLE_POINTS[1:]):
  v=cq.Vector(*(b[i]-a[i] for i in range(3)))
  cable.append(cq.Solid.makeCylinder(.9,v.Length,cq.Vector(*a),v.normalized()))
  cable.append(cq.Solid.makeSphere(.9,cq.Vector(*a),angleDegrees1=-90,angleDegrees2=90))
 cable.append(cq.Solid.makeSphere(.9,cq.Vector(*CABLE_POINTS[-1]),angleDegrees1=-90,angleDegrees2=90))
 cable_hits=[]
 for i,(n,a) in enumerate(allparts):
  for k,c in enumerate(cable):
   v=overlap(a,c)
   if v>TOL:cable_hits.append([n,k,v])
 # Straight motion for bare module envelopes after upper fasteners, upper stops and corner bosses are removed.
 lower=[(n,s) for n,s in brackets if 'upper' not in n]
 motion=[]
 for name in ('XIAO','BMI','BMP','indicator_PCB'):
  b=ENV[name]; moving=box((*b[:3],b[3],b[4],46.4))
  obstacles=[('case',newcase)]+lower
  hits2=[[n,overlap(moving,s)] for n,s in obstacles if overlap(moving,s)>TOL]
  motion.append({'moving':name,'hits':hits2})
 # Upper brackets removed first, after disconnecting harnesses and removing lid/corner bosses.
 # Then remove module/indicator envelopes, then lower brackets. Compare conservative swept boxes.
 bracket_motion=[]
 order=sorted(brackets,key=lambda v: 'upper' not in v[0]);remaining=dict(brackets)
 for n,s in order:
  del remaining[n]
  b=s.BoundingBox();moving=box((b.xmin,b.ymin,b.zmin,b.xmax,b.ymax,46.4))
  obs=list(remaining.items())
  if 'upper' in n:obs += [(k,box(ENV[k])) for k in ('XIAO','BMI','BMP','indicator_PCB')]
  bracket_motion.append({'name':n,'caseSweepCommonMm3':overlap(newcase,moving),'hits':[[k,overlap(moving,v)] for k,v in obs if overlap(moving,v)>TOL]})
 screw_motion=[]
 for name,axis,sign,u,z,_ in MOUNTS:
  wall=27 if axis=='x' else 40
  swept=cyl(1,9,axis,sign,u,z,wall+5).fuse(cyl(1.9,6.2,axis,sign,u,z,wall+6.2))
  obs=[('case',newcase)]+brackets+[(n,s) for n,s in screws if n!=name]
  screw_motion.append({'name':name,'hits':[[n,overlap(swept,s)] for n,s in obs if overlap(swept,s)>TOL]})
 sweep=box((-24.5,-37.5,4.4,24.5,37.5,46.4)).cut(cq.Solid.makeCylinder(13,42,cq.Vector(0,0,4.4)))
 return newcase,brackets,screws,{'mounts':mountdata,'hits':hits,'cableHits':cable_hits,'moduleMotion':motion,'bracketMotion':bracket_motion,'screwMotion':screw_motion,'bareBoardSweepAfterRemovalMm3':overlap(newcase,sweep),'caseSolidCount':len(newcase.Solids()),'caseVolumeMm3':newcase.Volume()}

CASE_OLD='REMOTE_case_integrated_seats_candidate'
LOOSE_OLD='REMOTE_other_loose_stops_candidate'
NEW=('REMOTE_case_service_mounts_candidate','REMOTE_service_brackets_candidate','REMOTE_service_M2_fasteners_candidate')
MECH=Path('3dmodels/mechanical')
BASE=MECH/'REMOTE_case_service_alternate_candidate.step'
PREVIEWS=(('remote_spatial_preview_v5_candidate.kicad_pcb','remote_spatial_preview_v6_candidate.kicad_pcb',1,51),('diploma_spatial_preview_four_remote_v4_candidate.kicad_pcb','diploma_spatial_preview_four_remote_v5_candidate.kicad_pcb',4,266))

def preview(raw,replicas,old_count):
 result=[];cases=stops=0
 for line in raw.splitlines(keepends=True):
  if f'/mechanical/{CASE_OLD}.step' in line:
   if not line.lstrip().startswith('(footprint '):raise ValueError('Multiline case footprint')
   cases+=1;result.append(line.replace(CASE_OLD,NEW[0]))
  elif f'/mechanical/{LOOSE_OLD}.step' in line:
   if not line.lstrip().startswith('(footprint '):raise ValueError('Multiline retainer footprint')
   stops+=1
   for i,name in enumerate(NEW[1:]):
    clone=line.replace(LOOSE_OLD,name)
    clone=re.sub(r'\(uuid "([0-9a-fA-F-]+)"\)',lambda m:'(uuid "'+('a1b73c17' if i==0 else 'a1b73c18')+m[1][8:]+'")',clone)
    result.append(clone)
  else:result.append(line.replace('STAGE 5.5.17.2','STAGE 5.5.17.3.1 - CANDIDATE'))
 updated=''.join(result)
 paths=re.findall(r'\(model "\$\{KIPRJMOD\}/([^"\n]+)"',updated)
 ids=re.findall(r'\(uuid "([^"\n]+)"',updated)
 if cases!=replicas or stops!=replicas or len(paths)!=old_count+replicas or len(ids)!=len(set(ids)):
  raise ValueError('Preview placement or UUID mismatch')
 return updated,paths

def check_report(report):
 if (report['hits'] or report['cableHits'] or any(x['hits'] for x in report['moduleMotion']+report['bracketMotion']+report['screwMotion']) or any(x['caseSweepCommonMm3']>TOL for x in report['bracketMotion']) or report['bareBoardSweepAfterRemovalMm3']>TOL or any(abs(x['wallHoleCommonMm3']-x['expectedWallHoleMm3'])>TOL for x in report['mounts'])):
  raise ValueError('Mechanical screening blocked: '+json.dumps(report))

def run(base,out,audit=None,root=None):
 if out.exists():raise ValueError('Output directory must be new')
 if root is not None and out.is_relative_to(root):raise ValueError('Output must be outside source')
 case=one(cq.importers.importStep(str(base)).val())
 if abs(case.Volume()-29648.219884)>TOL:raise ValueError('Unexpected alternate case volume')
 newcase,brackets,screws,report=build(case)
 check_report(report)
 out.mkdir(parents=True)
 (out/MECH).mkdir(parents=True)
 for name,shape,count in zip(NEW,[newcase,cq.Compound.makeCompound([s for _,s in brackets]),cq.Compound.makeCompound([s for _,s in screws])],[1,18,18]):
  path=out/MECH/(name+'.step');cq.exporters.export(shape,str(path));imported=cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
  if not imported.isValid() or len(imported.Solids())!=count or abs(shape.Volume()-imported.Volume())>TOL:raise ValueError('STEP roundtrip failed: '+name)
  report[name+'Roundtrip']={'valid':True,'solids':count,'volumeDifferenceMm3':abs(shape.Volume()-imported.Volume())}
 if audit is not None:
  models=[{'ref':name,'model':str(MECH/(name+'.step')),'origin':[0,0,0],'rotationDeg':[0,0,0]} for name in NEW]
  report['nativeCADGate']=audit(out,models,cq)
  if report['nativeCADGate']['status']!='native_geometry_screen_pass_not_release':raise ValueError('Native CAD gate blocked')
 if root is not None:
  reports=[]
  for source,target,replicas,count in PREVIEWS:
   updated,paths=preview((root/source).read_text(encoding='utf-8'),replicas,count)
   if updated!=(root/(target+'.in')).read_text(encoding='utf-8'):raise ValueError('Preview template drift: '+target)
   for path in set(paths):
    dest=(out/path).resolve();src=(root/path).resolve()
    if not dest.is_relative_to(out) or not src.is_relative_to(root):raise ValueError('External model path')
    if not dest.is_file():
     if not src.is_file():raise ValueError('Missing model '+path)
     dest.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(src,dest)
   (out/target).write_text(updated,encoding='utf-8');reports.append({'file':target,'placements':len(paths),'uniqueModels':len(set(paths))})
  report['previews']=reports
 report['status']='partial_candidate_only'
 report['limitations']=['Selected report-derived component envelopes and cable segments, not all 51 assembly placements','Straight sweeps assume harness, lid, corner bosses and existing main-board stops removed; populated PCB motion unverified','Nominal M2 bore envelope only; tap, material, insulation, strength, tolerances and tool access unverified','No fabrication or power authorization']
 (out/'service_mounts_report.json').write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
 return report

def git_blob(path):
 data=path.read_bytes()
 return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()

def main():
 parser=argparse.ArgumentParser()
 parser.add_argument('--root',type=Path,default=Path(__file__).resolve().parent)
 parser.add_argument('--out',type=Path,required=True)
 args=parser.parse_args();root=args.root.resolve()
 if git_blob(root/BASE)!='dd973854d962c11ac95a1d949239997f5800e297':raise ValueError('Alternate case blob changed; re-review geometry')
 from verify_remote_cad import audit
 report=run(root/BASE,args.out.resolve(),audit,root)
 print(json.dumps(report,indent=2))

if __name__=='__main__':main()
