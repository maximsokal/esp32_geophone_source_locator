"""Compact REMOTE PCB candidates. Coordinates are mm, board centre (0,0), +Y to jack."""
from pathlib import Path
from uuid import NAMESPACE_URL, uuid5
import json
import re

ROOT = Path(__file__).resolve().parents[1]
CASE = [(x, y) for x in (-16.9, 16.9) for y in (-34.9, 34.9)]
POSTS = [(x, y) for x in (-12.9, 12.9) for y in (20.5, 33.5)]
CLAMP = [(-16.1, 0), (16.1, 0)]
ROW = (-7.62, -2.54, 2.54, 7.62)
LINK = [(11.4, 23.4 + 1.8*i) for i in range(5)]
COLORS = ("Blue", "Green", "Yellow", "Red")
AXIAL = "passives/R_Axial_025W_candidate"
JACK = "connectors/RJ45_single_candidate"


def uid(key):
    return f'(uuid "{uuid5(NAMESPACE_URL, "compact/" + key)}")'


def xy(x, y):
    return f"{50+x:.9g} {50-y:.9g}"


def pins():
    return json.loads((ROOT / "Tools/compact_wiring.json").read_text(encoding="utf-8"))["boardNetMaps"]


def board_header():
    return (ROOT / "Tools/board_header.in").read_text(encoding="utf-8")


class PCB:
    def __init__(self, indicator):
        self.name = "indicator" if indicator else "main"
        self.indicator = indicator
        self.nets = pins()[self.name]
        self.pads = []
        self.lines = board_header().splitlines()
        self.lines[2] = ' (generator "compact_remote")'
        self.w, self.y0, self.y1 = (16, 18, 36) if indicator else (19.5, -37.5, 37.5)
        self.edge(f'gr_rect (start {xy(-self.w,self.y1)}) (end {xy(self.w,self.y0)})')
        if not indicator:
            self.edge(f'gr_circle (center 50 50) (end 63 50)')
        self.mounts = POSTS if indicator else POSTS + CASE + CLAMP
        for i, (x, y) in enumerate(self.mounts, 1):
            self.foot(f"H{i}", "M2", x, y, [("",0,0,2.3,2.3)])
        if indicator:
            self.light_board()
        else:
            self.base()

    def edge(self, shape):
        self.lines.append(f' ({shape} (stroke (width 0.05) (type default)) (fill none)'
                          f' (layer "Edge.Cuts") {uid(self.name+shape)})')

    def label(self, text, x, y, angle=0):
        self.lines.append(f' (gr_text "{text}" (at {xy(x,y)} {angle}) (layer "F.SilkS")'
                          f' (effects (font (size .8 .8) (thickness .13))) {uid(self.name+text+xy(x,y))})')

    def foot(self, ref, value, x, y, pads, model="", angle=0, dz=0, outline=""):
        key = self.name + ref
        name = ("M2_Clearance" if ref.startswith("H") else
                "Axial_Y" if angle else "Axial_X" if ref.startswith("R") else
                "LED_"+value if ref.startswith("D") else "RJ45" if ref == "J6" else "Wire_"+ref)
        self.lines.append(f' (footprint "RemoteCompact:{name}" (layer "F.Cu") {uid(key)}'
                          f' (at {xy(x,y)}) (attr through_hole)')
        for k, v, dy in (("Reference",ref,0), ("Value",value,1.3)):
            self.lines.append(f' (property "{k}" "{v}" (at 0 {dy}) (layer "F.Fab") (hide yes)'
                              f' (effects (font (size .8 .8) (thickness .12))) {uid(key+k)})')
        if outline:
            self.lines.append(f' ({outline} (stroke (width .12) (type default)) (fill none)'
                              f' (layer "F.Fab") {uid(key+"outline")})')
        for j, (pin, dx, dy, size, drill) in enumerate(pads):
            net = self.nets.get(ref, {}).get(pin, "")
            if net.startswith("unconnected-"):
                net = ""
            pad_type = "thru_hole" if pin else "np_thru_hole"
            shape = "rect" if pin == "1" else "circle"
            self.pads.append((x+dx, y+dy, size/2, net, shape, ref))
            assign = f' (net "{net}")' if net else ""
            self.lines.append(f' (pad "{pin}" {pad_type} {shape} (at {dx:.8g} {-dy:.8g})'
                              f' (size {size} {size}) (drill {drill}) (layers "*.Cu" "*.Mask")'
                              f' {uid(key+"/pad/"+str(j))}{assign})')
        if model:
            self.lines.append(f' (model "${{KIPRJMOD}}/3dmodels/{model}.step" (offset (xyz 0 0 {dz}))'
                              f' (scale (xyz 1 1 1)) (rotate (xyz 0 0 {angle})))')
        self.lines.append(' )')

    def wire(self, ref, points, diameter=1.7, drill=.9):
        x, y = points[0]
        self.foot(ref, "Wire", x, y, [(str(i), a-x, b-y, diameter, drill)
                                       for i,(a,b) in enumerate(points,1)])

    def link(self, ref):
        self.wire(ref, LINK, 1.35, .75)

    def light_board(self):
        self.link("JL2")
        for i, x in enumerate(ROW):
            self.foot(f"D{i+2}", COLORS[i], x, 21.92,
                      [("1",-1.27,0,1.65,.9), ("2",1.27,0,1.65,.9)],
                      "geolocator_remote/"+COLORS[i], outline="fp_circle (center 0 0) (end 1.85 0)")
            self.foot(f"R{i+9}", "1k" if i==3 else "300", x, 27,
                      [("1",0,0,1.6,.8), ("2",0,7.62,1.6,.8)], AXIAL, -90, .1,
                      "fp_rect (start -1.25 -6.96) (end 1.25 -.66)")
            self.label(COLORS[i][0], x, 19.45)
            self.label(f"R{i+9}", x-1.85, 30.8, 90)
        self.label("JL2", 13.55, 27, 90)

    def base(self):
        # Reuse all jack pads, including both shields, both locating pins and NC2.
        source = (ROOT/"Libraries/Diploma_Electrical.pretty/RJ45_single_9pin_candidate.kicad_mod").read_text()
        pads = [(pin,float(x),-float(y),float(d),float(h)) for pin,x,y,d,h in
                re.findall(r'\(pad "(.*?)" \w+ \w+ \(at (\S+) (\S+)\) \(size (\S+) \S+\) \(drill (\S+)\)',source)]
        if len(pads)!=12:
            raise ValueError("Check jack drawing")
        self.foot("J6", "RJ45", 0, 27.365, pads, JACK,
                  outline="fp_rect (start -8 -10.635) (end 8 10.635)")
        for ref,y in (("R13",-30),("R15",-34)):
            self.foot(ref, "3.3k", -10, y, [("1",0,0,1.6,.8),("2",7.62,0,1.6,.8)], AXIAL,
                      outline="fp_rect (start .66 -1.25) (end 6.96 1.25)")
            self.label(ref, -12.6, y)
        self.wire("JL1", [(17.45, -5.5-1.8*i) for i in range(5)], 1.35, .75)
        self.wire("JGE1", [(5.5,14.85),(2.96,14.85)])
        self.wire("JX1", [(14.3,-5.5-1.8*i) for i in range(4)] +
                  [(x,-15-i*2.54) for i in range(4) for x in (14.5,17.04)],1.45,.8)
        self.wire("JB1", [(-17,-4.8-2*i) for i in range(6)],1.5,.8)
        self.wire("JG1", [(4.5,-17-2.54*i) for i in range(6)])
        for name,x,y in [("J6",0,34),("JL1",17.45,-3.3),("JX1",14.3,-3.3),
                         ("5",12.9,-15),("6",18.6,-15),
                         ("JG1",4.5,-32),("JB1",-15,-17),("G+",8.5,14.8),
                         ("G-",.3,14.8),("USB",10.9,-35),("RF",-10,-36.3)]:
            self.label(name,x,y)

    def write(self):
        path = ROOT / f"PCB_REMOTE/remote_compact_{self.name}.kicad_pcb"
        from assembly_views import board_models
        path.write_text(board_models("\n".join(self.lines+[')', ''])),encoding="utf-8",newline="\n")
        library = ROOT / "Libraries/RemoteCompact.pretty"
        library.mkdir(exist_ok=True)
        for item in path.read_text().split('(footprint "RemoteCompact:')[1:]:
            name = item.split('"')[0]
            body = item.split("\n",1)[1].split("\n )")[0]
            body = re.sub(r' \((?:net|uuid) "[^"]+"\)', '', body)
            body = re.sub(r'property "Reference" "[^"]+"', 'property "Reference" "REF**"', body)
            body = re.sub(r'property "Value" "[^"]+"', f'property "Value" "{name}"', body)
            text = (f'(footprint "{name}" (version 20260206) (generator "pcbnew")'
                    f' (layer "F.Cu") (attr through_hole)\n{body}\n)\n')
            (library / (name+".kicad_mod")).write_text(text,encoding="utf-8",newline="\n")


def route(board):
    """Two copper layers, third search plane only for changing layers at clear sites."""
    import numpy as np
    from skimage.graph import MCP_Geometric
    from scipy.ndimage import distance_transform_edt

    pitch = .2 if board.indicator else .15
    offset = 200 if board.indicator else 260
    grid = (np.arange(2*offset+1)-offset)*pitch
    X, Y = np.meshgrid(grid, grid)
    margin = np.minimum(board.w-abs(X), np.minimum(Y-board.y0, board.y1-Y))
    if not board.indicator:
        margin = np.minimum(margin, np.hypot(X,Y)-13)
    groups = {}
    pad_gaps = []
    for x,y,r,net,shape,ref in board.pads:
        if net:
            groups.setdefault(net,[]).append((x,y))
        gap = (np.maximum(abs(X-x),abs(Y-y)) if shape=="rect" else np.hypot(X-x,Y-y))-r
        pad_gaps.append((net, gap, ref))
    moves = [(0,i,j) for i in (-1,0,1) for j in (-1,0,1) if (i,j)!=(0,0)]
    moves.extend([(1,0,0),(-1,0,0)])
    tracks = []
    holes = []
    def sites(p):
        return [(z,round(p[1]/pitch)+offset,round(p[0]/pitch)+offset) for z in (0,2)]
    def write(item):
        board.lines.append(f' ({item} (net "{net}") {uid(board.name+str(len(board.lines)))})')
    def priority(net):
        return (0 if net.startswith(("GEO_","CANDIDATE")) else
                3 if net in ("REMOTE_5V","REMOTE_GND","REMOTE_3V3") else
                1 if net.startswith("TCA") else 4 if "LOCAL" in net else 2)
    for net in sorted(groups,key=priority):
        points = groups[net]
        if len(points)<2:
            continue
        width = .4 if net in ("REMOTE_5V","REMOTE_GND","REMOTE_3V3") else .25
        clearance = .25
        available = np.stack([margin-.5]*2)
        via_gap = margin-.5
        for owner,gap,ref in pad_gaps:
            via_gap = np.minimum(via_gap,gap-(1.1 if ref.startswith("H") else clearance))
            if owner!=net:
                # M2 hex post spans 4.25 mm across corners. Reserve 4.6 mm.
                available = np.minimum(available,gap-(1.15 if ref.startswith("H") else clearance))
        for owner,layer,dist in tracks:
            if owner!=net:
                available[layer] = np.minimum(available[layer],dist-clearance)
                via_gap = np.minimum(via_gap,dist-clearance)
        for owner,dist in holes:
            via_gap = np.minimum(via_gap,dist-clearance)
            if owner!=net:
                available = np.minimum(available,dist-clearance)
        tree = [points[0]]
        todo = points[1:]
        mask = np.ones_like(available,dtype=bool)
        while todo:
            cost = np.full((3,*X.shape),np.inf)
            for layer in (0,1):
                cost[layer*2] = np.where(available[layer]>=width/2,1.0+layer*.01,np.inf)
            cost[1] = np.where(via_gap>=.35,30.,np.inf)
            starts = [node for p in tree for node in sites(p)]
            ends = {node:p for p in todo for node in sites(p)}
            mcp = MCP_Geometric(cost, offsets=moves)
            result,_ = mcp.find_costs(starts, list(ends), find_all_ends=False)
            end = min(ends,key=lambda k:result[k])
            if not np.isfinite(result[end]):
                raise ValueError((net,tree,todo))
            path = mcp.traceback(end)
            target = ends[end]
            origin = next(p for p in tree if path[0] in sites(p))
            tree.append(target)
            todo.remove(target)
            last = origin
            for i,(z,row,col) in enumerate(path):
                pos = (grid[col],grid[row])
                if z==1:
                    write(f'via (at {xy(*pos)}) (size .7) (drill .3) (layers "F.Cu" "B.Cu")')
                    dist = np.hypot(X-pos[0],Y-pos[1])-.35
                    holes.append((net,dist))
                    via_gap = np.minimum(via_gap,dist-clearance)
                    continue
                mask[z//2,row,col] = False
                if i==0:
                    continue
                if i<len(path)-1 and all(a+c==2*b for a,b,c in zip(path[i-1],path[i],path[i+1])):
                    continue
                if i==len(path)-1:
                    pos = target
                if pos != last:
                    layer = "F.Cu" if z==0 else "B.Cu"
                    write(f'segment (start {xy(*last)}) (end {xy(*pos)}) (width {width}) (layer "{layer}")')
                    last = pos
        for layer in (0,1):
            if not mask[layer].all():
                tracks.append((net,layer,distance_transform_edt(mask[layer])*pitch-width/2))
    print(board.name, len(holes), "vias")


if __name__ == "__main__":
    for led in (True,False):
        pcb = PCB(led)
        route(pcb)
        pcb.write()
