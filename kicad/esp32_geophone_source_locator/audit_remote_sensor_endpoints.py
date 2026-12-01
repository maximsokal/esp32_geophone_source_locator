import argparse
import hashlib
import json
import math
import re
from pathlib import Path

SPECS = (
    ('U18', 'GY_BMI160.step', '24757ef782272b4bffaf55332e0014115e672eda', (20,22,24.5), -90, (('3V3',-5,-5.08),('GND',-5,-2.54),('CS',5,-2.54),('SAO',5,5.08),('SCL',5,0),('SDA',5,2.54))),
    ('U120', 'BMP280_GY6_candidate.step', 'f9ab71d85c9ac55f036551ea5eacaef27e066c7e', (20,-24,25.75), 90, (('VCC',6.35,-4),('GND',3.81,-4),('CSB',-3.81,-4),('SDO',-6.35,-4),('SCL',1.27,-4),('SDA',-1.27,-4))),
    ('GEO1', 'ZF24HP.step', '1f57f4698c08af6abf33390ffe308cdce730afcf', (0,0,2), 0, (('G+',5,0),('G-',-5,0))),
)


def git_blob(data):
    return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()


def bounds(points):
    if not points or any(len(p)!=3 or not all(math.isfinite(v) for v in p) for p in points):
        raise ValueError('Invalid vertex set')
    return [round(f(p[i] for p in points),6) for f in (min,max) for i in range(3)]


def extract_named_solids(data):
    # Restricted to the repository's one-line, faceted, untransformed generated STEP dialect.
    text=data.decode('ascii')
    if 'Project-generated mechanical approximation' not in text or 'CYLINDRICAL_SURFACE' in text or 'MAPPED_ITEM' in text:
        raise ValueError('Unsupported STEP dialect')
    entities={int(i):v for i,v in re.findall(r'^#(\d+)=(.*);\r?$',text,re.M)}
    records={}
    for value in entities.values():
        match=re.fullmatch(r"MANIFOLD_SOLID_BREP\('([^']*)',#(\d+)\)",value)
        if not match:continue
        name,root=match.groups();seen=set();vertices=[]
        def visit(i):
            if i in seen:return
            seen.add(i);s=entities[i]
            vertex=re.fullmatch(r"VERTEX_POINT\('[^']*',#(\d+)\)",s)
            if vertex:
                coords=re.fullmatch(r"CARTESIAN_POINT\('[^']*',\(([^)]+)\)\)",entities[int(vertex[1])])
                if not coords:raise ValueError('Invalid vertex reference')
                vertices.append(tuple(map(float,coords[1].split(','))))
                return
            for ref in re.findall(r'#(\d+)',s):visit(int(ref))
        visit(int(root))
        if name in records:raise ValueError('Duplicate solid name')
        records[name]=vertices
    if not records:raise ValueError('No solids extracted')
    return records


def groups(solids):
    result={}
    for name,pts in solids.items():
        m=re.fullmatch(r'(pad_ring_\d+)_\d+',name)
        if m:key=m[1]
        elif name.startswith('pad_row_') or name in ('terminal_positive','terminal_negative'):key=name
        else:continue
        result.setdefault(key,[]).append(pts)
    return {name:describe(parts) for name,parts in result.items()}


def describe(parts):
    pts=[p for part in parts for p in part];b=bounds(pts);center=[round((b[0]+b[3])/2,6),round((b[1]+b[4])/2,6),b[5]]
    return {'center':center,'bounds':b,'parts':len(parts),'radii':sorted({round(math.hypot(p[0]-center[0],p[1]-center[1]),6) for p in pts})}


def transform(v,origin,rotation):
    x,y,z=v
    if rotation==90:w=(z,y,-x)
    elif rotation==-90:w=(-z,y,x)
    elif rotation==0:w=v
    else:raise ValueError('Unsupported rotation')
    return [round(a+b,6) for a,b in zip(origin,w)]


def map_pads(spec,found):
    ref,_,_,origin,rotation,pads=spec;result=[];seen=set()
    for pin,x,y in pads:
        matches=[(name,q) for name,q in found.items() if math.hypot(q['center'][0]-x,q['center'][1]+y)<1e-6]
        if len(matches)!=1:raise ValueError('Missing or ambiguous pad: '+ref+':'+pin)
        name,q=matches[0]
        if name in seen:raise ValueError('Duplicate pad mapping')
        if ref=='GEO1' and name!=('terminal_positive' if pin=='G+' else 'terminal_negative'):raise ValueError('Geophone polarity mismatch')
        seen.add(name)
        result.append({'pin':pin,'modelGroup':name,**q,'world':transform(q['center'],origin,rotation),'status':'nominal_model_geometry_only'})
    return result


def build(root):
    modules=[]
    for spec in SPECS:
        ref,name,sha,origin,rotation,_=spec;data=(root/name).read_bytes()
        if git_blob(data)!=sha:raise ValueError('Source changed: '+name)
        solids=extract_named_solids(data);found=groups(solids)
        modules.append({'ref':ref,'step':name,'blob':sha,'solidCount':len(solids),'origin':list(origin),'rotationY':rotation,'pads':map_pads(spec,found),'groups':found})
    return {'stage':'5.5.17.4.5.3','status':'nominal_STEP_mapping_not_hardware_qualification','modules':modules,'limitations':['Generated faceted models, not vendor CAD or measured hardware','KiCad footprint Y inverted to STEP Y; name mapping based on position, not vendor electrical identity','BMI160 discs have no plated through-hole; BMP280 rings lack explicit plating/solder; geophone resistor not registered to terminals']}


if __name__=='__main__':
    ap=argparse.ArgumentParser();ap.add_argument('--models',type=Path,required=True);a=ap.parse_args();print(json.dumps(build(a.models),indent=2))
