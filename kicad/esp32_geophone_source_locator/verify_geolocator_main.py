"""Check the closed KiCad export using native OCCT solids in mm, no bounding-box-only verdicts."""
import re
import sys
from itertools import combinations
from pathlib import Path

import cadquery as cq
from verify_geolocator_remote import bounds, check


def overlap(a,b):
    return all(min(a[i+3],b[i+3])-max(a[i],b[i])>1e-5 for i in range(3))


def check_mounts(parts,solids,boxes):
    # Cross-check the imported STEP geometry, including separate fasteners
    # belonging to one assembly object. All distances are in mm.
    for ref in ("PORT_BRACKETS","PORT_SCREWS","SIDE_SCREWS","JSIG"):
        for (a,p),(b,q) in combinations(solids[ref],2):
            if overlap(a,b):
                check(abs(p.intersect(q).Volume())<1e-5,ref+" internal interference")
    check(len(solids["PORT_BRACKETS"])==2,"two RJ45 brackets")
    check(len(solids["PORT_SCREWS"])==8,"four board and four rear screws")
    zref=boxes["REAR_MAIN"][5]-96.9
    keypad={r for r in parts if r.startswith("KEY_BOLT")}
    check(len(keypad)==4,"four keypad fixings")
    axes=set()
    for ref in keypad:
        check(len(solids[ref])==3,ref+" bolt, sleeve and nut")
        bolt,sleeve,nut=[p for b,p in sorted(solids[ref],key=lambda item:item[0][1])]
        b=bounds(bolt)
        axes.add((round((b[0]+b[3])/2,2),round((b[2]+b[5])/2-zref,2)))
        for p,q in ((bolt,parts["FRONT_MAIN"]),(sleeve,parts["FRONT_MAIN"]),
                    (sleeve,parts["U306"]),(nut,parts["U306"]),(bolt,nut)):
            check(p.distance(q)<.01,ref+" unseated keypad fixing")
        for p,q in combinations((bolt,sleeve,nut),2):
            check(abs(p.intersect(q).Volume())<1e-5,ref+" internal interference")
    check(axes=={(x,z) for x in (-30,30) for z in (1,29)},"keypad mounting axes")
    print("Keypad seated on four through-bolts, 60 x 28 mm")
    rear=set()
    pcb=set()
    for b,bolt in solids["PORT_SCREWS"]:
        x=round((b[0]+b[3])/2,2)
        if b[4]>86.15:
            rear.add((x,round((b[2]+b[5])/2-zref,2)))
            contact="REAR_MAIN"
        else:
            pcb.add((x,round((b[1]+b[4])/2,2)))
            contact="PCB_ports"
        for ref in (contact,"PORT_BRACKETS"):
            check(bolt.distance(parts[ref])<.01,ref+" screw not seated")
    check(rear=={(x,z) for x in (-42.3,42.3) for z in (21.6,46.6)},"panel screw axes")
    check(pcb=={(x,y) for x in (-36,36) for y in (64.8,80.8)},"RJ45 board screws")
    for _,bracket in solids["PORT_BRACKETS"]:
        for ref in ("PCB_ports","REAR_MAIN"):
            check(bracket.distance(parts[ref])<.01,ref+" bracket contact")

    stacks={}
    for b,item in solids["SIDE_SCREWS"]:
        axis=(round((b[1]+b[4])/2,2),round((b[2]+b[5])/2-zref,2))
        stacks.setdefault(axis,[]).append((b,item))
    expected={(y,z) for y in (2,80.5) for z in (14,41.5)}
    expected.update((y,z) for y in (-43,-23) for z in (18,38))
    check(set(stacks)==expected,"UPS and filter screw axes")
    for (y,z),items in stacks.items():
        check(len(items)==4,"missing side hardware")
        board=parts["U308" if y>0 else "U304"]
        bolt,nut,sleeve,washer=[p for b,p in sorted(items,key=lambda item:item[0][0])]
        for p,q in ((bolt,nut),(bolt,washer),(washer,parts["BASE_MAIN"]),
                    (parts["BASE_MAIN"],sleeve),(sleeve,board),(board,nut)):
            check(p.distance(q)<.01,f"unseated fixing at {y},{z}")
    gap=min(parts["SIDE_SCREWS"].distance(parts[r]) for r in ("BT1","BT2"))
    check(gap>.4,"battery hardware clearance")
    pins=[b for b,_ in solids["JSIG"] if b[1]<68 and b[4]-b[1]>5.9]
    check(len(pins)==8 and max(b[4] for b in pins)<boxes["PCB_signals"][1],
          "eight inward-facing header pins")
    print(f"RJ45 seated, 8 side bolts, battery clearance {gap:.3f} mm, JSIG 8 pins")


def verify(path):
    with path.open(encoding="ascii") as f:
        refs=re.findall(r"NEXT_ASSEMBLY_USAGE_OCCURRENCE\('\d+','([^']+)','',#5,",f.read())
    print("Importing",len(refs),"occurrences",flush=True)
    bodies=list(cq.importers.importStep(str(path)).val())
    check(len(refs)==len(bodies) and refs[-1].startswith("=>"),"STEP structure")
    refs[-1]="PCB_analog"
    parts=dict(zip(refs,bodies,strict=True))
    check(len(parts)==len(refs),"Duplicate reference")
    solids={r:[(bounds(s),s) for s in body.Solids()] for r,body in parts.items()}
    boxes={r:bounds(body) for r,body in parts.items()}
    z0=boxes["PCB_analog"][5]
    for r in ("BASE_MAIN","COVER_MAIN","AE5001","JRF_MAIN","U24","CAP_Left","PCB_control","U22","U401","ADS1","J2","SW13","J101","PCB_selftest","PCB_pb2","D201","U304","U308"):
        b=boxes[r]
        print(r,tuple(round(x-(z0 if i%3==2 else 0),3) for i,x in enumerate(b)),flush=True)
    hits=[]
    count=0
    for r,s in combinations(parts,2):
        if not overlap(boxes[r],boxes[s]):
            continue
        for a,p in solids[r]:
            for b,q in solids[s]:
                if overlap(a,b):
                    count+=1
                    volume=abs(p.intersect(q).Volume())
                    if volume>1e-5:
                        hits.append((r,s))
                        if hits.count((r,s))<3:
                            print("HIT",r,s,round(volume,5),"mm3",flush=True)
    print(len(parts),"parts",count,"solid tests",len(hits),"interferences")
    check(not hits,"Solid intersections")
    check_mounts(parts,solids,boxes)
    check(abs(boxes["COVER_MAIN"][5]-boxes["BASE_MAIN"][2]-109.5)<.01,"case height")
    check(boxes["U22"][4]>-58 and boxes["D201"][4]>86,"vertical orientation")
    check(boxes["J101"][2]>boxes["K1"][5]>boxes["U5"][5],"stack")
    whip = boxes["AE5001"]
    check(whip[5]-whip[2]>90 and whip[3]-whip[0]<25 and
          whip[2]>z0 and whip[5]<boxes["COVER_MAIN"][5]-3, "internal vertical whip")
    check(parts["AE5001"].distance(parts["JRF_MAIN"])<.01, "whip connector contact")
    check(parts["JRF_MAIN"].distance(parts["PCB_analog"])<.01, "connector seating")
    check(boxes["JRF_MAIN"][2]<boxes["PCB_analog"][2], "clamping stud under PCB")
    lid_gap=parts["AE5001"].distance(parts["COVER_MAIN"])
    print(f"Whip to lid: {lid_gap:.3f} mm", flush=True)
    check(lid_gap>2, "whip clearance")
    check(abs(boxes["U24"][0]+boxes["U24"][3])<.01,"TFT centred")
    # Probe the actual panel opening at the two sides of the active glass.
    panel=parts["FRONT_MAIN"]
    centre_z=(boxes["U24"][2]+boxes["U24"][5])/2
    for direction in (-1,1):
        for radius,blocked in ((33.7,False),(33.8,True)):
            probe=cq.Solid.makeCylinder(.01,5,(direction*radius,-88,centre_z),(0,1,0))
            check((panel.intersect(probe).Volume()>1e-6)==blocked,"TFT aperture")
    for key in ("Left","Right","Up","Down","OK"):
        cap=parts["CAP_"+key]
        check(cap.distance(parts["U306"])<.01,key+" cap seating")
        check(cap.distance(panel)>.8,key+" cap clearance")
    for ref in ("J2", "PCB_signals", "PCB_ports"):
        check(abs(boxes[ref][0]+boxes[ref][3])<.02, ref+" rear centre")
    shells = [b for b,_ in solids["U308"] if abs(b[0]-52.5)<.01 and abs(b[3]-61.5)<.01]
    check(len(shells)==1, "USB-C shell")
    # All three parts use the rear panel datum. KiCad adds a common
    # model standoff above the bare PCB in the STEP export.
    rear = boxes["REAR_MAIN"]
    axis = (rear[2]+rear[5])/2 - 10.55
    for b in (boxes["J2"],boxes["SW13"],shells[0]):
        check(abs((b[2]+b[5])/2-axis)<.02,"rear centre height")
    print("Aligned RJ45, USB-C, switch and LED board. Internal whip seated.")


if __name__=="__main__":
    verify(Path(sys.argv[1]))
