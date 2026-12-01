import argparse
import itertools
import json
import math
from pathlib import Path
import cadquery as cq
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as c
import generate_remote_terminal_placement as p

RADIUS=3.
DROP_X=-1.95
DROP_Z=5.35
LANE_Y=11.5
BASELINE='013754b0ce527e088265f040f48e1ee34927faf1'


def is_drop(pin):
    return pin['ref']=='JX1' and pin['pin']%2==1


def pin_keys():
    return [(v['ref'],v['pin']) for v in p.pin_manifest()]


def drop_parts():
    neck=[h.box(.35,-.15,5.60,.44,.15,6.14),h.box(-.44,-.15,5.60,-.35,.15,6.14)]
    bridge=h.box(-.44,-.37,6.12,.44,.37,6.30)
    riser=h.box(-.40,-.10,6.29,-.12,.10,6.78)
    arm=h.box(DROP_X-.16,-.16,6.70,-.20,.16,6.88)
    root=h.box(DROP_X-.23,-.16,6.64,DROP_X+.23,.16,6.76)
    def down(shape):
        return shape.rotate((0,0,0),(1,0,0),180).translate((DROP_X,0,12.93))
    metal=h.one(h.build_contact(.32).fuse(*neck,bridge,riser,arm,root,down(c.barrel(.16,.26,6.28,6.82)),down(c.spine(.35)),down(c.barrel(.35,.43,6.92,7.52))))
    copper=down(c.cylinder(.16,6.30,12.93-DROP_Z))
    insulation=h.one(down(c.cylinder(.35,6.92,12.93-DROP_Z).cut(c.cylinder(.16,6.91,12.94-DROP_Z))))
    outer=c.cylinder(.58,5.35,6.96).translate((DROP_X,0,0))
    bore=c.cylinder(.45,5.34,6.76).translate((DROP_X,0,0))
    cover=h.box(DROP_X-.28,-.27,6.57,-1.25,.27,6.99)
    boot=h.one(outer.fuse(cover).cut(bore,metal,copper,insulation))
    return {'metal':metal,'copper':copper,'insulation':insulation,'boot':boot}


def drop_path(pin,radius=RADIUS):
    if not is_drop(pin) or not math.isfinite(radius) or radius<RADIUS or radius>pin['origin'][1]-LANE_Y:raise ValueError('Invalid drop')
    x,y,z=pin['origin'];start=(x+DROP_X,y,z+DROP_Z)
    straight=.1+.8*pin['row'];s=(start[0],y,start[2]-straight)
    mid=(s[0],y-radius*(1-math.sqrt(.5)),s[2]-radius*math.sqrt(.5))
    end=(s[0],y-radius,s[2]-radius)
    return {'key':[pin['ref'],pin['pin']],'radius':radius,'start':start,'arcStart':s,'arcMid':mid,'arcEnd':end,'end':(end[0],LANE_Y,end[2]),'mode':'drop_to_lane','lengthMm':straight+math.pi*radius/2+end[1]-LANE_Y}


def route_shape(path,radius=.35):
    a,b,m,c0,d=[cq.Vector(*path[k]) for k in ('start','arcStart','arcMid','arcEnd','end')]
    edges=[]
    if (b-a).Length>1e-8:edges.append(cq.Edge.makeLine(a,b))
    arc=cq.Edge.makeThreePointArc(b,m,c0)
    if abs(arc.radius()-path['radius'])>1e-6 or arc.radius()<RADIUS-1e-6:raise ValueError('Bend radius mismatch')
    edges.append(arc)
    if (d-c0).Length>1e-8:edges.append(cq.Edge.makeLine(c0,d))
    w=cq.Wire.assembleEdges(edges)
    if abs(w.Length()-path['lengthMm'])>1e-6:raise ValueError('Path length mismatch')
    return h.one(cq.Solid.sweep(cq.Wire.makeCircle(radius,a,(b-a).normalized()),[],w,True,False))


def pair_hits(items):
    hits=[]
    for (a,s,sb),(b,t,tb) in itertools.combinations(p.cached(items),2):
        v=p.common_if_needed(s,sb,t,tb)
        if v>h.TOL:hits.append([a,b,v])
    return hits


def initial_path(pin,direction):
    x,y,z=pin['origin'];side=pin['side']
    tangent=cq.Vector(side,0,0) if side else cq.Vector(0,0,1)
    a=cq.Vector(x+side*p.STUB_END,y,z+(p.AXIS_Z if side else h.HEIGHT))
    directions={'up':(0,0,1),'down':(0,0,-1),'+Y':(0,1,0),'-Y':(0,-1,0),'+X':(1,0,0),'-X':(-1,0,0)}
    n=cq.Vector(*directions[direction]);b=a+tangent*.5;m=b+tangent*(RADIUS*math.sqrt(.5))+n*(RADIUS*(1-math.sqrt(.5)));e=b+tangent*RADIUS+n*RADIUS
    return {'key':[pin['ref'],pin['pin']],'radius':RADIUS,'start':a.toTuple(),'arcStart':b.toTuple(),'arcMid':m.toTuple(),'arcEnd':e.toTuple(),'end':e.toTuple(),'mode':direction,'lengthMm':.5+math.pi*RADIUS/2}


def key(pin):return f"{pin['ref']}:{pin['pin']}"


def assembly():
    pins,parts,housings=p.build_assembly()
    templates=drop_parts();drops={key(x):x for x in pins if is_drop(x)}
    new=[(n,s) for n,s in parts if n.rsplit(':',1)[0] not in drops]
    for k,pin in drops.items():new.extend((k+':'+n,s.translate(pin['origin'])) for n,s in templates.items())
    return pins,new,housings


def obstacles(parts,housings):
    main=h.box(-24.5,-37.5,4.4,24.5,37.5,6.).cut(cq.Solid.makeCylinder(13,1.6,cq.Vector(0,0,4.4)))
    return p.cached(p.mount_obstacles()+housings+parts+[('main_pcb_envelope',main)])


def hits(shape,obs,own):
    b=p.bounds(shape);out=[]
    if any(b[i]<(-25,-38,2)[i]-h.TOL or b[i+3]>(25,38,44)[i]+h.TOL for i in range(3)):out.append(['case_inner',None])
    for name,t,tb in obs:
        if name.startswith(own+':'):continue
        v=p.common_if_needed(shape,b,t,tb)
        if v>h.TOL:out.append([name,v])
    return out


def solve():
    pins,parts,housings=assembly();obs=obstacles(parts,housings);opts={};rejected={}
    for pin in pins:
        k=key(pin);directions=('up','down','+Y','-Y') if pin['side'] else ('+X','+Y','-X','-Y')
        paths=[drop_path(pin)] if is_drop(pin) else [initial_path(pin,d) for d in directions]
        opts[k]=[];rejected[k]=[]
        for path in paths:
            s=route_shape(path);bad=hits(s,obs,k)
            if bad:rejected[k].append({'mode':path['mode'],'hits':bad})
            else:opts[k].append((path,s,p.bounds(s)))
    # Use pairwise CAD conflict checking with a cached AABB broad phase.
    cache={};nodes=0;best={}
    def conflict(k,i,l,j):
        a,b=sorted(((k,i),(l,j)));ck=(a,b)
        if ck not in cache:
            _,s,sb=opts[a[0]][a[1]];_,t,tb=opts[b[0]][b[1]]
            cache[ck]=p.common_if_needed(s,sb,t,tb)>h.TOL
        return cache[ck]
    def search(domains,assigned):
        nonlocal nodes,best
        nodes+=1
        if len(assigned)>len(best):best=dict(assigned)
        if not domains:return assigned
        if nodes>10000:return None
        k=min(domains,key=lambda q:len(domains[q]))
        for i in domains[k]:
            rem={l:[j for j in vals if not conflict(k,i,l,j)] for l,vals in domains.items() if l!=k}
            if any(not v for v in rem.values()):continue
            answer=search(rem,{**assigned,k:i})
            if answer is not None:return answer
        return None
    domains={k:list(range(len(v))) for k,v in opts.items() if v}
    selected=search(domains,{}) or best
    routes=[(k,*opts[k][i][:2]) for k,i in selected.items()]
    return {'pins':pins,'parts':parts,'housings':housings,'routes':routes,'available':{k:len(v) for k,v in opts.items()},'rejected':rejected,'searchNodes':nodes,'pairChecks':len(cache),'unrouted':sorted(set(opts)-set(selected))}


def guide_parts():
    body=h.box(-25,11.6,6.15,-23.20,12.4,11.35)
    channel=h.box(-24.35,11.59,6.30,-23.55,12.41,11.20)
    cut=h.one(body.cut(channel))
    return [('guide_wall_half',h.one(cut.intersect(h.box(-25,11.59,6.14,-23.95,12.41,11.36)))),('guide_cover_half',h.one(cut.intersect(h.box(-23.95,11.59,6.14,-23.20,12.41,11.36))))]


def route_materials(path):
    envelope=route_shape(path,.35);core=route_shape(path,.16)
    return core,h.one(envelope.cut(core))


def screen_final(s):
    routes=s['routes'];pairs=pair_hits([(k,q) for k,_,q in routes]);obs=obstacles(s['parts'],s['housings'])
    static=[];drop=[];guides=guide_parts()
    for n,shape in s['parts']:
        if n.split(':')[0]=='JX1' and int(n.split(':')[1])%2:
            bad=hits(shape,obs,n.rsplit(':',1)[0]);drop.extend([n,*q] for q in bad)
    for k,_,shape in routes:
        static.extend([k,*q] for q in hits(shape,obs,k))
    for name,guide in guides:
        static.extend([name,*q] for q in hits(guide,obs,name))
        static.extend([name,k,v] for k,_,shape in routes if (v:=h.overlap(guide,shape))>h.TOL)
    return {'routePairCount':len(routes)*(len(routes)-1)//2,'routePairHits':pairs,'staticHits':static,'replacementTerminalHits':drop,'guidePairHits':pair_hits(guides)}


def verify_local_sources(root):
    import hashlib
    expected={**p.SOURCE_SHA,'generate_remote_terminal_placement.py':'e20541beffe5781eb2005e6af7cace1249ce2315','remote_stage_5_5_17_4_4_report.json':'8721d47e8970670a32fd7ec4be5bd7e5f71a6c2c'}
    verified={};missing=[]
    for name,sha in expected.items():
        file=root/name
        if not file.exists():missing.append(name);continue
        b=file.read_bytes();actual=hashlib.sha1(b'blob '+str(len(b)).encode()+b'\0'+b).hexdigest()
        if actual!=sha:raise ValueError('Source changed '+name)
        verified[name]=sha
    return {'verified':verified,'missing':missing}



AUX_PADS=(('17','D11/P0.03','TP13',(107.13,77.88),1.6,'R16','smd dnp'),('18','D12/P0.04','TP14',(104.5917,77.88),1.6,'R17','smd dnp'),('26','GND','TP3',(114.5,74.13),1.143,None,None))


def auxiliary_access():
    result=[];obs=p.cached(p.mount_obstacles())
    for number,signal,tp,(px,py),diameter,link,attr in AUX_PADS:
        center=(-22.,20.+px-108.4112,26.89-py+72.836)
        access=cq.Solid.makeCylinder(.5,2.9,cq.Vector(*center),cq.Vector(-1,0,0))
        long_access=cq.Solid.makeCylinder(.5,6.,cq.Vector(*center),cq.Vector(-1,0,0))
        bb=p.bounds(access)
        collisions=[[n,v] for n,t,tb in obs if (v:=p.common_if_needed(access,bb,t,tb))>h.TOL]
        result.append({'symbolPin':number,'signal':signal,'testPoint':tp,'sourceBoardAtMm':[px,py],'padDiameterMm':diameter,'candidateWorldCenterMm':center,'link':link,'linkPcbAttr':attr,'shortNormalApproachMm':2.9,'approachRadiusMm':.5,'shortApproachSupportHits':collisions,'longNormalApproachMm':6.,'longApproachCrossesCaseWall':p.bounds(long_access)[0]<-25.,'status':'electrical_link_population_unverified' if link else 'ground_net_verified_from_source_not_hardware'})
    return {'boardBlob':'e6da89e5ac5c150002c689307f5b5aeaf94eb546','symbolBlob':'ddf6e617c2a0346793f68b5dc600b979358e8228','footprintBlob':'a8f484fa8661ce5ff08aaaac1dde248d49490381','modelLayoutBlob':'871e3fe59d667f634f2e252fe036e2a321f999a3','sourceRevision':'v1.0','pads':result,'limits':['Physical revision, population and solder access unverified; DNP is not proof of actual absence','Tool radius and travel assumed; nominal transform from source PCB and model placement; not actual tool or pad solids','Use prewired module assembly candidate; do not bridge R16/R17 or change board without approved hardware review']}


def interface_screen(solution):
    by=dict(solution['parts']);records=[];bad=[];shapes=[]
    for k,rec,shape in solution['routes']:
        core,ins=route_materials(rec)
        for name,material in [('copper',core),('insulation',ins)]:
            old=by[k+':'+name];united=old.fuse(material);overlap=h.overlap(old,material)
            if len(united.Solids())!=1 or not united.isValid() or overlap>h.TOL:bad.append([k,name,overlap,len(united.Solids())])
            records.append([k,name])
        for name in ('metal','boot'):
            if k+':'+name in by:
                common=h.overlap(shape,by[k+':'+name])
                if common>h.TOL:bad.append([k,name,common])
        shapes.append((k,shape))
    best=float('inf');pair=None
    for (a,s,sb),(b,t,tb) in itertools.combinations(p.cached(shapes),2):
        if p.box_distance(sb,tb)<best:
            d=s.distance(t)
            if d<best:best=d;pair=[a,b]
    return {'materialInterfaces':len(records),'invalidInterfacesOrOwnHits':bad,'minimumJacketGapMm':best,'nearestPair':pair}

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--out',type=Path,required=True);a=parser.parse_args();a.out.mkdir(parents=True,exist_ok=False)
    source=verify_local_sources(Path(__file__).resolve().parent)
    solution=solve();print('solved',len(solution['routes']),flush=True)
    screen=screen_final(solution);screen.update(interface_screen(solution));print('screen',screen,flush=True)
    if solution['unrouted'] or any(screen[k] for k in ('routePairHits','staticHits','replacementTerminalHits','guidePairHits','invalidInterfacesOrOwnHits')):raise ValueError('Initial route screen blocked')
    records=[];copper=[];jacket=[];routes=solution['routes'];models={}
    for k,record,shape in routes:
        core,insulation=route_materials(record)
        if h.overlap(core,insulation)>h.TOL or abs(core.Volume()+insulation.Volume()-shape.Volume())>1e-5:raise ValueError('Route material partition '+k)
        copper.append(core);jacket.append(insulation);records.append(record)
    for kind,shapes in [('copper',copper),('insulation',jacket),('drop_guide',[s for _,s in guide_parts()])]:
        name='REMOTE_initial_wire_'+kind+'_candidate.step';models[name]=p.export_group(shapes,a.out/name);print(name,models[name],flush=True)
    for kind in ('metal','copper','insulation','boot'):
        name='REMOTE_outer_JX1_drop_'+kind+'_candidate.step';shapes=[s for n,s in solution['parts'] if n.startswith('JX1:') and int(n.split(':')[1])%2 and n.endswith(':'+kind)];models[name]=p.export_group(shapes,a.out/name);print(name,models[name],flush=True)
    report={'stage':'5.5.17.4.5','baselineCommit':BASELINE,'status':'initial_routes_only_release_blocked','cadquery':cq.__version__,'source':source,'pins':solution['pins'],'routes':records,'availableOptions':solution['available'],'rejectedOptions':solution['rejected'],'searchNodes':solution['searchNodes'],'candidatePairChecks':solution['pairChecks'],'unroutedInitial':solution['unrouted'],'screen':screen,'models':models,'dropContinuity':c.continuity(drop_parts()),'auxiliaryAccess':auxiliary_access(),'lengthsMm':{'sumOfInitialSegments':sum(x['lengthMm'] for x in records),'minimum':min(x['lengthMm'] for x in records),'maximum':max(x['lengthMm'] for x in records)},'limits':['36 initial launch paths only, not 36 end-to-end wires; JL1/JL2 share five circuits','No final endpoint geometry for XIAO auxiliary pads or other component-side contacts; exact physical revision/access unresolved','Reconstructed support and hardware envelopes and bare main PCB envelope, not full imported assembly','Drop terminal and boot assumed custom unqualified geometry; guide halves have no qualified attachment or clamping force; 0.8 mm lane pitch','No physical, insulation, resistance, pullout or full assembly tests; do not fabricate or energize']}
    (a.out/'remote_stage_5_5_17_4_5_report.json').write_text(json.dumps(report,indent=2)+'\n')

if __name__=='__main__':main()
