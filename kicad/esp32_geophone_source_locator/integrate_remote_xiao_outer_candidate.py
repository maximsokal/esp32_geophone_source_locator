import argparse
import json
import re
from pathlib import Path

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_xiao_lower_launches as lower
import generate_remote_xiao_route5 as route5

OLD_WIRES = 'REMOTE_xiao_six_routes_wires_candidate.step'
OLD_HARDWARE = 'REMOTE_xiao_relocated_hardware_candidate.step'
NEW_WIRES = 'REMOTE_xiao_seven_routes_outer_candidate.step'
NEW_HARDWARE = 'REMOTE_xiao_outer_crimps_no_clamp_candidate.step'
ROUTE5_SHA = '2f015412b3c0b42d9d1b4aaa62e066408648737a'


def replace(wires, hardware, launch, route):
    if tuple(map(len, (wires, hardware, launch, route))) != (68, 48, 24, 2):
        raise ValueError('Unexpected model group count')
    new_wires, new_hardware = list(wires), list(hardware[:42])
    for i, pin in enumerate(m.ODD):
        metal, core, jacket, boot = launch[i*4:i*4+4]
        if pin == 5:
            for source, full in zip((core, jacket), route):
                if source.cut(full).Volume() > w.TOL or full.Volume() <= source.Volume():
                    raise ValueError('Route5 lacks source material')
            core, jacket = route
        new_wires[pin-1], new_wires[31+pin-1] = core, jacket
        new_hardware[pin-1], new_hardware[36+i] = metal, boot
    return new_wires, new_hardware


def export(values, changed, path):
    errors = []
    for mode in (1, -1, 0):
        cq.Compound.makeCompound(values).exportStep(str(path), precision_mode=mode)
        try:
            matches = m.verify_delta_roundtrip(values, cq.importers.importStep(str(path)).val().Solids(), changed)
            return dict(solids=len(values), matches=len(matches), changedBoundaryMatches=len(changed),
                        gitBlob=w.git_blob(path), precisionMode=mode, failedModes=errors)
        except ValueError as e:
            errors.append(dict(mode=mode, error=str(e)))
    raise ValueError('STEP export blocked: '+str(errors))


def build(root, launches, route_path, out):
    wires = w.load_step(root/m.MECH/OLD_WIRES, lower.WIRE_SHA, 68)
    hardware = w.load_step(root/m.MECH/OLD_HARDWARE, 'fd82caa1314bdb67ab6ac762e0383447f848e8be', 48)
    launch = w.load_step(launches, route5.LAUNCH_SHA, 24)
    route = w.load_step(route_path, ROUTE5_SHA, 2)
    new_wires, new_hardware = replace(wires, hardware, launch, route)
    out.mkdir(parents=True, exist_ok=False)
    (out/m.MECH).mkdir(parents=True)
    wc = {o+p-1 for o in (0,31) for p in m.ODD}
    hc = {p-1 for p in m.ODD} | set(range(36,42))
    models = {NEW_WIRES: export(new_wires,wc,out/m.MECH/NEW_WIRES),
              NEW_HARDWARE: export(new_hardware,hc,out/m.MECH/NEW_HARDWARE)}
    previews = []
    for src, dst, sha, count, placements in (
        ('remote_spatial_preview_v14_candidate.kicad_pcb','remote_spatial_preview_v15_outer_experiment.kicad_pcb','f3fca3af65eb80995d774d49b3984d61db60671e',1,54),
        ('diploma_spatial_preview_four_remote_v13_candidate.kicad_pcb','diploma_spatial_preview_four_remote_v14_outer_experiment.kicad_pcb','aa01c973339eb819f37271ffb88d6ed6c00d7504',4,278)):
        p = root/src
        if w.git_blob(p) != sha:
            raise ValueError('Preview changed')
        text = p.read_text()
        if any(text.count(n) != count for n in (OLD_WIRES,OLD_HARDWARE)):
            raise ValueError('Model reference count changed')
        result = text.replace(OLD_WIRES,NEW_WIRES).replace(OLD_HARDWARE,NEW_HARDWARE)
        uuids = re.findall(r'\(uuid "([^"]+)"\)',text)
        if re.findall(r'\(uuid "([^"]+)"\)',result) != uuids or len(uuids) != len(set(uuids)):
            raise ValueError('UUID drift')
        paths = re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"',result)
        if len(paths) != placements or any(not (root/p).is_file() and not (out/p).is_file() for p in paths):
            raise ValueError('Missing model')
        (out/dst).write_text(result)
        previews.append(dict(path=dst, models=len(paths), uuidCount=len(uuids), gitBlob=w.git_blob(out/dst)))
    report = dict(status='experimental_outer_preview_no_clamp_not_release', models=models, previews=previews,
                  replacedWireBodies=12, retainedWireBodies=56, replacedHardwareBodies=12,
                  retainedHardwareBodies=30, omittedOldClampBodies=6, nominalXiaoRoutes=[2,4,5,6,8,10,12],
                  finalClampDesigned=False, fullAssemblyVerified=False)
    (out/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report,indent=2))


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root',type=Path,default=Path(__file__).resolve().parent)
    p.add_argument('--launches',type=Path,required=True)
    p.add_argument('--route5',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    build(a.root.resolve(),a.launches,a.route5,a.out)


if __name__=='__main__':
    main()
