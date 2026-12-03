"""Rebuild V19R's JX1:1 from the content-pinned V18 archive and saved centerline.

The original whole-scene screen and integration evidence are in the complete
V19R archive. This reproduces geometry/STEP, not full assembly qualification.
"""
import argparse, base64, hashlib, json, math, zlib
from pathlib import Path
import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_xiao_route6 as r6

FIXTURE_SHA256 = '172979435c901bef2d57f3081debd2a8887ec7018c90108a44576dfd9f501603'
WIRE_SHA = '76b8c641082ffab5752a456df9783d73b947aa8f'
START = (-23.95, 12.63, 15.621923788646683)
TANGENT = (0., -math.sqrt(3)/2, .5)


def build(root, fixture, pad_path, pad_report):
    data=json.loads(fixture.read_text())
    raw=zlib.decompress(base64.b64decode(data['data'], validate=True))
    if hashlib.sha256(raw).hexdigest()!=FIXTURE_SHA256 or data['sourceWireBlob']!=WIRE_SHA:
        raise ValueError('Fixture identity drift')
    r=json.loads(raw)
    if r['pin']!=1 or len(r['edges'])!=45: raise ValueError('Route identity drift')
    es=[]
    for row in r['edges']:
        a,b,mid=(cq.Vector(*row[k]) for k in ('a','b','mid'))
        if row['kind']=='LINE': e=cq.Edge.makeLine(a,b)
        elif row['kind']=='CIRCLE':
            e=cq.Edge.makeThreePointArc(a,mid,b)
            if abs(e.radius()-3.)>w.TOL: raise ValueError('Bend radius drift')
        else: raise ValueError('Unsupported segment')
        es.append(e)
    a,t=es[0].positionAt(0),es[0].tangentAt(0)
    if (a-cq.Vector(*START)).Length>w.TOL or (t-cq.Vector(*TANGENT)).Length>w.TOL:raise ValueError('Source drift')
    if any((e.positionAt(1)-f.positionAt(0)).Length>w.TOL or (e.tangentAt(1)-f.tangentAt(0)).Length>w.TOL for e,f in zip(es,es[1:])):raise ValueError('Tangent drift')
    rec=next(x for x in m.pinned(pad_report,r6.PAD_REPORT_SHA)['records'] if x['id']=='JX1:1')
    if rec['sourcePad']!='U9:1':raise ValueError('Pad identity drift')
    _,_,te,tip=r6.terminal(rec['candidateContactCenterMm'],r['phi'],r['corridor'])
    if (es[-1].positionAt(1)-te[-1].positionAt(1)).Length>w.TOL or (es[-1].tangentAt(1)-te[-1].tangentAt(1)).Length>w.TOL:raise ValueError('Terminal drift')
    wires=w.load_step(root/m.MECH/'REMOTE_xiao_nine_routes_revised_79_candidate.step',WIRE_SHA,68)
    pads=w.load_step(pad_path,r6.PAD_SHA,17)
    length=sum(e.Length() for e in es);env=w.sweep(es,a,t,.35);core=w.sweep(es,a,t,.16);jacket=w.one(env.cut(core))
    for solid, radius in ((env,.35),(core,.16)):
        if abs(solid.Volume()-math.pi*radius**2*length)>max(1e-5,length*1e-6):raise ValueError('Sweep volume inconsistency')
    parts=[w.join_contact(w.join_contact(wires[0],core),tip),w.join_contact(wires[31],jacket)]
    if w.common(*parts)>w.TOL:raise ValueError('Material overlap')
    joined=w.join_contact(pads[0],tip);area=(pads[0].Area()+tip.Area()-joined.Area())/2
    if abs(area-math.pi*.16**2/.5)>w.TOL:raise ValueError('Contact area drift')
    return parts,dict(status='restored_geometry_only_not_assembly_release',pin=1,lengthMm=length+.8,edges=len(es),contactAreaMm2=area)


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--root',type=Path,required=True);p.add_argument('--fixture',type=Path,default=Path(__file__).with_name('remote_xiao_v19r_route1_fixture.json'));p.add_argument('--pads',type=Path,required=True);p.add_argument('--pad-report',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    parts,r=build(a.root,a.fixture,a.pads,a.pad_report);a.out.mkdir(parents=True,exist_ok=False);dst=a.out/'REMOTE_XIAO_JX1_1_restored_candidate.step';cq.Compound.makeCompound(parts).exportStep(str(dst),precision_mode=1);matches=m.verify_delta_roundtrip(parts,cq.importers.importStep(str(dst)).val().Solids(),{0,1});r.update(stepMatches=len(matches),stepBlob=w.git_blob(dst));(a.out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))


if __name__=='__main__':main()
