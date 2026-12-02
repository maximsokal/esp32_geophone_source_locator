import argparse
import itertools
import json
import re
from pathlib import Path

import cadquery as cq
import generate_remote_xiao_service_revision as x
import generate_remote_integrated_sensor_wires as wires
import verify_remote_cad as cad

BASELINE='e9f5c24c127f55f9aa367584cad805b7c56c6097'
MECH=Path('3dmodels/mechanical')
SOURCE={
    'case':('REMOTE_case_insulated_mounts_candidate','ea1bc8467eb7a54537bb99c7b83159cf5514db77'),
    'bracket':('REMOTE_reinforced_dielectric_brackets_candidate','e2265b5b9ac816e13d79a53a5503243ac27ce8d1'),
    'insert':('REMOTE_reinforced_M2_inserts_candidate','5f1749b846c9e6fc5ee27f85c7dcc472f2581143'),
    'screw':('REMOTE_spaced_M2_hex_fasteners_candidate','7cc499d9c86d38c478f6ae04e61a5d3f4ce08143'),
    'washer':('REMOTE_M2_spacing_washers_candidate','071ac5b445ba1799d189dc8e40a785f1ae86b0dc'),
}
NAMES={k:n.removesuffix('_candidate')+'_xiao_revised_candidate' for k,(n,_) in SOURCE.items()}
TOL=1e-6
PREVIEWS=(
    ('remote_spatial_preview_v8_candidate.kicad_pcb','ec5071b21b0e5da656573af8bfbbf8c12763e3e4','remote_spatial_preview_v9_candidate.kicad_pcb',1,54),
    ('diploma_spatial_preview_four_remote_v7_candidate.kicad_pcb','1a00b24074cf47d07cff7a5adc38094eaf937bd8','diploma_spatial_preview_four_remote_v8_candidate.kicad_pcb',4,278),
)


def preview_text(text,count):
    for k,(name,_) in SOURCE.items():
        old='${KIPRJMOD}/'+(MECH/(name+'.step')).as_posix()
        new='${KIPRJMOD}/'+(MECH/(NAMES[k]+'.step')).as_posix()
        if text.count(old)!=count or new in text:raise ValueError('Unexpected model placement count '+k)
        text=text.replace(old,new)
    return text


def previews(root,out):
    result=[]
    for name,sha,dst,count,placements in PREVIEWS:
        source=root/name
        if wires.git_blob(source)!=sha:raise ValueError('Preview baseline changed '+name)
        text=source.read_text();new=preview_text(text,count)
        uuids=re.findall(r'\(uuid "([^"]+)"\)',text)
        if len(set(uuids))!=len(uuids) or re.findall(r'\(uuid "([^"]+)"\)',new)!=uuids:raise ValueError('Preview UUID drift')
        if len(re.findall(r'\(model "',new))!=placements:raise ValueError('Preview model count drift')
        paths=re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"',new)
        if len(paths)!=placements or any(not (out/p).is_file() and not (root/p).is_file() for p in paths):raise ValueError('Missing preview model')
        (out/dst).write_text(new)
        result.append({'path':dst,'placements':placements,'updatedModelReferences':count*len(SOURCE),'preservedUUIDs':len(uuids),'gitBlob':wires.git_blob(out/dst)})
    return result


def load(root):
    result={}
    for k,(name,sha) in SOURCE.items():
        result[k]=wires.load_step(root/MECH/(name+'.step'),sha,1 if k=='case' else 18)
    return result


def replace(original):
    if set(original)!=set(SOURCE):raise ValueError('Missing source model group')
    old=x.mount(x.OLD_Y);new=x.mount();case=original['case'][0]
    revised={'case':[x.relocate_wall_hole(case)]};matches={}
    for k in old:
        if len(original[k])!=18:raise ValueError('Invalid group count')
        pool=list(original[k]);chosen=wires.match_shape(old[k],pool)
        i=next(i for i,s in enumerate(original[k]) if s is chosen)
        values=list(original[k]);values[i]=new[k];revised[k]=values;matches[k]=i
    return revised,matches


def screen(root,original,revised,matches):
    manifest_path=root/'remote_stage_5_5_17_3_4_report.json'
    if wires.git_blob(manifest_path)!='7ae08b1f95c35e0ff597f7180bebe53dd28db410':raise ValueError('Preview manifest changed')
    manifest=json.loads(manifest_path.read_text())['preview']['models']
    names={n for n,_ in SOURCE.values()}
    unchanged=[];preview_count=0
    for m in manifest:
        if m['ref'] in names:continue
        shape=cad.load_model(root,m,cq);preview_count+=1
        unchanged.extend((m['ref']+':'+str(i),s) for i,s in enumerate(shape.Solids()))
    for k,values in original.items():
        if k!='case':unchanged.extend((k+':'+str(i),s) for i,s in enumerate(values) if i!=matches[k])
    changed=[(k,revised[k][matches[k]]) for k in matches]
    case=revised['case'][0];previous=original['case'][0];filled=x.wall_hole(x.OLD_Y);opened=x.wall_hole(x.NEW_Y)
    if abs(wires.common(case,filled)-filled.Volume())>TOL or wires.common(case,opened)>TOL:raise ValueError('Wrong hole relocation')
    if abs(wires.common(case,previous)-(previous.Volume()-opened.Volume()))>TOL:raise ValueError('Nonlocal case modification')
    checks=0;hits=[]
    def inspect(a,s,b,t):
        nonlocal checks
        checks+=1;v=wires.common(s,t)
        if v>TOL:hits.append({'a':a,'b':b,'volumeMm3':v})
    for k,s in changed:
        for n,t in unchanged:inspect(k,s,n,t)
        inspect(k,s,'revised_case',case)
    for (a,s),(b,t) in itertools.combinations(changed,2):inspect(a,s,b,t)
    for n,t in unchanged:inspect('filled_old_hole',filled,n,t)
    # The old mount and fastener move together; check the replacement rather than retaining duplicates.
    tool=x.cyl(3,22,(-49,x.NEW_Y,x.Z),(1,0,0));tool_hits=[]
    for n,s in unchanged:
        v=wires.common(tool,s)
        if v>TOL:tool_hits.append({'obstacle':n,'volumeMm3':v})
    if wires.common(tool,case)>TOL:tool_hits.append({'obstacle':'revised_case','volumeMm3':wires.common(tool,case)})
    tools=x.tools();access={k:min(s.distance(t) for _,s in changed) for k,t in tools.items()}
    return {'baseline':BASELINE,'status':'candidate_blocked' if hits or tool_hits else 'local_revision_screen_pass_not_release','sourcePreviewPlacements':len(manifest),'otherPreviewPlacements':preview_count,'unchangedSolids':len(unchanged),'changedBodyMatches':matches,'localPairChecks':checks,'positiveVolumeHits':hits,'externalDriverHits':tool_hits,'oldHoleFilledMm3':wires.common(case,filled),'newHoleRemainingMm3':wires.common(case,opened),'caseVolumeBeforeMm3':previous.Volume(),'caseVolumeAfterMm3':case.Volume(),'shortToolClearancesToRevisedMountMm':access,'seatAreaMm2':x.seat_area(revised['bracket'][matches['bracket']]),'limits':['Native static screen of changed bodies versus v8 mechanical preview, not full pairwise assembly qualification','Case and replacement groups are design candidates, not manufacturing release','Legacy harness corridor and socket previews remain in v8; downstream wiring and populated installation motion unresolved','Long solder-tool access and D11/D12 continuity remain unqualified']}


def export(root,out):
    original=load(root);revised,matches=replace(original);report=screen(root,original,revised,matches)
    out.mkdir(parents=True,exist_ok=False);(out/MECH).mkdir(parents=True)
    report['models']={}
    for k,values in revised.items():
        p=out/MECH/(NAMES[k]+'.step');shape=cq.Compound.makeCompound(values);cq.exporters.export(shape,str(p));restored=cq.importers.importStep(str(p)).val()
        if not restored.isValid() or len(restored.Solids())!=len(values) or abs(restored.Volume()-shape.Volume())>1e-5:raise ValueError('STEP roundtrip failed '+k)
        checked=wires.verify_roundtrip({str(i):s for i,s in enumerate(values)},restored.Solids())
        report['models'][k]={'path':p.relative_to(out).as_posix(),'gitBlob':wires.git_blob(p),'solids':len(values),'individualGeometryMatches':len(checked)}
    report['previews']=previews(root,out)
    (out/'remote_case_xiao_revision_report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))
    return report


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--out',type=Path,required=True);a=p.parse_args();result=export(a.root.resolve(),a.out.resolve());raise SystemExit(0 if result['status']=='local_revision_screen_pass_not_release' else 2)
