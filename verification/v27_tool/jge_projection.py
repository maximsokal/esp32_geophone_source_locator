"""Conservative continuous mutual clearance of exact U routes in horizontal projection."""
import math,json,hashlib
from pathlib import Path

def sub(a,b):return tuple(x-y for x,y in zip(a,b))
def dot(a,b):return sum(x*y for x,y in zip(a,b))
def cross(a,b):return a[0]*b[1]-a[1]*b[0]
def point_segment(p,a,b):
 d=sub(b,a);dd=dot(d,d);t=0 if dd==0 else max(0,min(1,dot(sub(p,a),d)/dd));return math.dist(p,tuple(x+t*y for x,y in zip(a,d)))
def segment_distance(a,b,c,d):
 u,v=sub(b,a),sub(d,c);det=cross(u,v)
 if det:
  z=sub(c,a);s=cross(z,v)/det;t=cross(z,u)/det
  if 0<=s<=1 and 0<=t<=1:return 0.
 return min(point_segment(a,c,d),point_segment(b,c,d),point_segment(c,a,b),point_segment(d,a,b))
def bound(records,radius=.35):
 if len(records)!=2 or not math.isfinite(radius) or radius<=0:raise ValueError('Expected two routes and positive radius')
 for rec in records:
  if rec[1]!='U' or rec[-1][1]!=0 or rec[-1][2]!=[0,0,1] or not all(math.isfinite(x) for v in rec[2:5] for x in v):raise ValueError('Unsupported geometry')
  # The bare terminal must project to the same centerline location.
  # Target is a pad/contact marker; actual bare cylinder follows the final -Z tangent.
  if rec[3][2]<=rec[4][2]:raise ValueError('Invalid bare terminal length')
 a,b,c,d=[tuple(r[i][:2]) for r in records for i in (2,3)]
 # U path must retain enough horizontal room for both radius-3 bends.
 if min(math.dist(a,b),math.dist(c,d))<6 or any(r[-1][0]-6.1/2<.1 or r[-1][0]<r[3][2]-r[2][2]+.1 for r in records):raise ValueError('U-path room insufficient')
 return segment_distance(a,b,c,d)-2*radius
if __name__=='__main__':
 out=Path(__file__).resolve().parent;root=out.parent.parent/'kicad/esp32_geophone_source_locator';p=root/'Tools/contacts_fixture.json';data=p.read_bytes();blob=hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest();assert blob=='ab89a790af75fee9a4081bcecc6b25803dc6fb24';records=[r for r in json.loads(data)['routes'] if r[0].startswith('JGE1:')];gap=bound(records);report={'status':'continuous_projected_mutual_clearance_only','sourceFixtureBlob':blob,'liftRangeMm':[0,6.1],'nominalEnvelopeRadiusMm':.35,'mutualGapLowerBoundMm':gap,'otherObstaclesChecked':False};(out/'jge_projection_report.json').write_text(json.dumps(report,indent=2)+'\n');print(report)
