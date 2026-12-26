"""Build the Geolocator KiCad assemblies. Millimetres, PCB top Z=0, RJ45 toward +Y."""
import json
import re
from pathlib import Path
from uuid import NAMESPACE_URL, uuid5

import cadquery as cq
from compact_pcb import CASE, CLAMP, POSTS, PCB, ROW, board_header

ROOT = Path(__file__).resolve().parent
MODELS = ROOT / "3dmodels"
REMOTE_MODELS = MODELS / "geolocator_remote"
BLACK = "#171c23"
METAL = "#b4bfcb"
GOLD = "#e1ae54"
GREEN = "#167052"
USB_X = 7.8
USB_Z = 10.89
RF_X = -11


def block(w, d, h, x, y, z):
    return cq.Workplane().box(w, d, h).translate((x, y, z))


def post(r, h, x, y, bottom):
    return cq.Workplane().circle(r).extrude(h).translate((x, y, bottom))


def along_y(r, length, x, y, z):
    return cq.Workplane("XZ").circle(r).extrude(length).translate((x, y, z))


def add(assembly, shape, color):
    assembly.add(shape, color=cq.Color(color))


def save(assembly, file):
    if not assembly.toCompound().isValid():
        raise ValueError(file)
    assembly.export(str(file))
    # OCCT emits per-run UUIDs, a timestamp and trailing spaces.
    step = file.read_text(encoding="ascii")
    names = {}
    step = re.sub(r"[a-f0-9]{8}-(?:[a-f0-9]{4}-){3}[a-f0-9]{12}",
                  lambda m: names.setdefault(m[0], f"{file.stem}_{len(names)+1}"), step)
    step = re.sub(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d", "2026-12-26T00:00:00", step)
    file.write_text(re.sub(r"[ \t]+$", "", step, flags=re.M), encoding="ascii", newline="\n")


def jack(ports, name):
    width = 16 if ports == 1 else 63.75
    a = cq.Assembly(name=name)
    shell = block(width, 21.27, 13.1, 0, 0, 6.55).edges("|Y").fillet(.38)
    for port in range(ports):
        x = (port - (ports - 1) / 2) * 15.75
        shell = shell.cut(block(14.6, 12, 11.9, x, 5, 6.55))
        core = block(14.6, 11.45, 11.9, x, 4.725, 6.55)
        core = core.cut(block(12.2, 11, 7.4, x, 6, 7.5))
        core = core.cut(block(6.4, 11, 2.45, x, 6, 2.625))
        add(a, core, BLACK)
        for pin in range(8):
            contact = block(.38, 8.2, .22, 0, 0, 0).rotate((0, 0, 0), (1, 0, 0), 15)
            add(a, contact.translate((x + (pin - 3.5) * 1.016, 4.7, 9.95)), GOLD)
        for side in (-1, 1):
            add(a, block(1.45, .12, 1.25, x + side * 5, 10.51, 2.2), "#44505a")
    add(a, shell, METAL)
    save(a, MODELS / "connectors" / (name + ".step"))


def xiao():
    # Reuse the local package layout, replacing only the solid USB envelope.
    parts = json.loads((MODELS / "controllers/XIAO_nRF54L15_layout.json").read_text())["parts"]
    a = cq.Assembly(name="XIAO")
    for part in parts:
        if part["ref"] != "USB1":
            body = cq.Workplane().polyline([tuple(p) for p in part["poly"]]).close()
            body = body.extrude(part["h"]).translate((0, 0, part["z"]))
            a.add(body, color=cq.Color(*part["color"]))
            continue
        x, z = .049, 3.2
        shell = block(8.95, 7.37, 3.2, x, 9.1938, z).edges("|Y").fillet(1.53)
        void = block(8.45, 6.9, 2.66, x, 9.55, z).edges("|Y").fillet(1.31)
        add(a, shell.cut(void), METAL)
        add(a, block(6.6, 5.9, .65, x, 9.05, z), BLACK)
        for i in range(12):
            add(a, block(.23, 2.3, .04, x + (i - 5.5) * .5, 10.7, z + .345), GOLD)
    save(a, REMOTE_MODELS / "XIAO.step")


def bolt(a, x, y, seat, length, up=False):
    """Nominal M2 shank and socket head, without thread geometry."""
    bottom = seat if up else seat-length
    head_z = seat-1.25 if up else seat
    head = post(1.85, 1.25, x, y, head_z)
    key = cq.Workplane().polygon(6, 1.73).extrude(1).translate((x,y,head_z+(-.3 if up else .55)))
    add(a, head.cut(key).union(post(1, length, x, y, bottom)), METAL)


def standoff(a, x, y, height):
    brass = cq.Workplane().polygon(6,4.25).extrude(height).translate((x,y,0))
    add(a, brass.cut(post(1.01,height+1,x,y,-.5)), GOLD)
    bolt(a,x,y,-1.6,5,up=True)


def retainer():
    # The steel crimp ends at Z=27.0, radius 12.7. Keep the insulator (r11.4) free.
    a = cq.Assembly(name="Retainer")
    ring = post(13.7,2,0,0,27.1)
    for x,y in CLAMP:
        ring = ring.union(block(4.5,4.6,2,x*.88,0,28.1)).union(post(2.4,2,x,y,27.1))
        ring = ring.cut(post(1.15,4,x,y,26))
        standoff(a,x,y,27.1)
        bolt(a,x,y,29.1,6)
    add(a,ring.cut(post(11.85,4,0,0,26)), "#425366")
    save(a,REMOTE_MODELS / "Retainer.step")


def enclosure():
    base = block(44, 80, 22, 0, 0, 5).edges("|Z").fillet(2.8)
    base = base.cut(block(40, 76, 22, 0, 0, 7).edges("|Z").fillet(.75))
    base = base.cut(block(17, 5, 14.1, 0, 39, 6.55))
    usb = block(8, 6, 14, USB_X + 3.2, -39, USB_Z + .049).edges("|Y").fillet(1)
    base = base.cut(usb).cut(along_y(3.5, 6, RF_X, -36, 9))
    a = cq.Assembly(name="Tray")
    for x,y in CASE:
        base = base.union(post(2.25,2.4,x,y,-4))
        base = base.cut(post(1.01,4,x,y,-4.5))
        bolt(a,x,y,0,4)
    add(a,base,BLACK)
    add(a,block(1.6,20,2,USB_X+.8,-27,1),BLACK)
    add(a,block(1.6,16,1,-.7,-23,.5),BLACK)
    for x in (-15,-7):
        add(a,post(1.3,5,x,-23,0),BLACK)
    save(a,REMOTE_MODELS / "Tray.step")
    hood = block(44,80,24,0,0,28).edges("|Z").fillet(2.8)
    hood = hood.cut(block(40,76,24,0,0,26)).cut(usb)
    for x in ROW:
        hood = hood.cut(post(2,5,x,21.92,36))
    a = cq.Assembly(name="Hood")
    add(a,hood,BLACK)
    save(a,REMOTE_MODELS / "Hood.step")


def antenna():
    a = cq.Assembly(name="Whip")
    add(a, along_y(3.1, 3, 0, 3, 0), GOLD)
    add(a, along_y(3.1, 3, 0, -2, 0), GOLD)
    add(a, along_y(4.5, 2, 0, 0, 0), GOLD)
    add(a, along_y(4, 8, 0, -5, 0), BLACK)
    for i in range(6):
        add(a, along_y(4.25, .4, 0, -5.4 - i, 0).cut(along_y(4, 10, 0, -5, 0)), "#383c40")
    elbow = along_y(3, 4, 0, -13, 0).union(post(3, 15, 0, -17, 0))
    elbow = elbow.union(cq.Workplane().sphere(3).translate((0, -17, 0)))
    add(a, elbow, BLACK)
    add(a, cq.Solid.makeCone(3.8, 2.6, 68, (0, -17, 15)), BLACK)
    add(a, post(2.6, 3, 0, -17, 83).edges(">Z").fillet(2.5), BLACK)
    save(a, REMOTE_MODELS / "Whip.step")


def indicator():
    a = cq.Assembly(name="Indicator")
    board = block(32,18,1.6,0,0,-.8)
    padset = PCB(True).pads
    for x,y,r,net,shape,ref in padset:
        y -= 27
        hole = 1.15 if ref.startswith("H") else .375 if ref=="JL2" else .45 if ref.startswith("D") else .4
        cutter = post(hole,3,x,y,-2)
        board = board.cut(cutter)
        if net:
            pad = block(2*r,2*r,.035,x,y,.0175) if shape=="rect" else post(r,.035,x,y,0)
            add(a,pad.cut(cutter),GOLD)
    add(a,board,GREEN)
    for x,y in POSTS:
        local_y = y-27
        # Board centre is at Z=16.6. Model the standoffs in carrier coordinates.
        stack = cq.Assembly(name="Post")
        standoff(stack,x,local_y,15)
        bolt(stack,x,local_y,16.6,5)
        a.add(stack, name=f"Mount_{x}_{y}", loc=cq.Location((0,0,-16.6)))
    save(a,REMOTE_MODELS / "Indicator.step")
    for color, name in zip(("#1770db", "#22ac62", "#ffc62a", "#de2528"),
                           ("Blue", "Green", "Yellow", "Red"), strict=True):
        a = cq.Assembly(name=name)
        add(a, post(1.85, .7, 0, 0, .3), color)
        add(a, post(1.5, 4.9, 0, 0, 1).edges(">Z").fillet(1.49), color)
        for dx in (-1.27, 1.27):
            add(a, block(.44, .44, 3, dx, 0, -1.2), METAL)
        save(a, REMOTE_MODELS / (name + ".step"))


def uid(key):
    return f'(uuid "{uuid5(NAMESPACE_URL, "geophone/photo/" + key)}")'


def module(ref, model, x, y, z, angle="0 0 0", holes=()):
    pads = "".join(
        f' (pad "" np_thru_hole circle (at {px} {py}) (size {d} {d}) (drill {d})'
        f' (layers "*.Cu" "*.Mask") {uid(ref + "/hole" + str(i))})'
        for i, (px, py, d) in enumerate(holes))
    hide = " (hide yes)" if ref.endswith("HOOD") else ""
    return (f' (footprint "MechanicalPreview:{ref}" (layer "F.Cu") {uid(ref)} (at {x:.10g} {y:.10g})'
            f' (attr board_only exclude_from_pos_files exclude_from_bom)'
            f' (property "Reference" "{ref}" (at 0 0) (layer "F.Fab")'
            f' (effects (font (size .8 .8) (thickness .12))) {uid(ref + "/ref")}){pads}'
            f' (model "${{KIPRJMOD}}/3dmodels/{model}.step"{hide}'
            f' (offset (xyz 0 0 {z:g})) (scale (xyz 1 1 1)) (rotate (xyz {angle}))))')


def remote(prefix, cx, cy):
    def place(ref, model, x=0, y=0, z=0, angle="0 0 0", holes=()):
        fp=module(prefix + ref, model, cx + x, cy - y, z, angle, holes)
        return fp.replace("MechanicalPreview:"+prefix+ref,"RemoteCompact:View_"+ref)

    def edge(name, shape):
        return (f' ({shape} (stroke (width 0.05) (type default)) (fill none)'
                f' (layer "Edge.Cuts") {uid(prefix + name)})')

    yield edge("base", f"gr_rect (start {cx-19.5} {cy-37.5}) (end {cx+19.5} {cy+37.5})")
    yield edge("can", f"gr_circle (center {cx} {cy}) (end {cx+13} {cy})")
    # The assembly view mirrors the board's actual drill pattern without assigning nets.
    carrier = PCB(False)
    for ref,model,x,y in (("J6","connectors/RJ45_single_candidate",0,27.365),
                          ("R13","passives/R_Axial_025W_candidate",-10,-30),
                          ("R15","passives/R_Axial_025W_candidate",-10,-34)):
        yield place(ref,model,x,y)
    holes = []
    for line in carrier.lines:
        if line.startswith(' (footprint '):
            ox,oy = map(float,re.search(r'\(at ([^)]*)',line)[1].split())
        if line.startswith(' (pad '):
            dx,dy = map(float,re.search(r'\(at ([^)]*)',line)[1].split())
            drill = re.search(r'\(drill ([^)]*)',line)[1]
            holes.append((round(ox+dx-50,6),round(oy+dy-50,6),drill))
    yield place("TRAY","geolocator_remote/Tray",holes=holes)
    yield place("RETAINER","geolocator_remote/Retainer")
    yield place("HOOD", "geolocator_remote/Hood")
    yield place("AE1", "geolocator_remote/Whip", RF_X, -40, 9)
    yield place("GEO1", "sensors/ZF24HP", z=-4)
    resistor = "passives/R_Axial_025W_candidate"
    yield place("R14", resistor, -3.81, 0, 32.1)
    yield place("U301", "geolocator_remote/XIAO", USB_X, -27.1212, USB_Z, "0 90 180")
    yield place("U18", "sensors/GY_BMI160", -1.5, -23, 7.5, "0 -90 0")
    yield place("U120", "sensors/BMP280_GY6_candidate", -10.5, -22, 5)
    yield place("INDICATOR", "geolocator_remote/Indicator", 0, 27, 16.6)
    for i, (x, color) in enumerate(zip(ROW, ("Blue", "Green", "Yellow", "Red"), strict=True)):
        yield place(f"D{i+2}", "geolocator_remote/" + color, x, 21.92, 16.6)
        # Seat above the 0.04 mm annular rings, with 0.06 mm nominal clearance.
        yield place(f"R{i+9}", resistor, x, 27, 16.7, "0 0 -90")


def boards():
    from main_layout import main_boards, picture
    from verify_electrical_pcb import children
    header = board_header()
    main_boards(header)
    main = "\n".join(picture(260,130))
    for name, centers in [
        ("geolocator_remote", [(50, 50)]),
        ("geolocator", [(133, 72), (387, 72), (133, 188), (387, 188)]),
    ]:
        lines = [header.rstrip()]
        if len(centers) > 1:
            lines[0] = lines[0].replace('(paper "A4")', '(paper "A1")')
            lines.append(main.rstrip())
        for i, (x, y) in enumerate(centers, 1):
            prefix = f"REMOTE{i}_" if len(centers) > 1 else ""
            lines.extend(remote(prefix, x, y))
            lines.append(f' (gr_text "REMOTE {i}   /   GEOLOCATOR   /   NOT FOR FABRICATION"'
                         f' (at {x} {y-42}) (layer "Dwgs.User") (effects (font (size 1 1)'
                         f' (thickness .15))) {uid(prefix + "label")})')
        text = "\n".join([*lines, ")", ""])
        if name=="geolocator_remote":
            for fp in children(text,"footprint"):
                key=fp.split('"')[1].split(":")[1]
                body=re.sub(r' \(uuid "[^"]+"\)',"",fp[fp.index("(attr "):-1])
                body=re.sub(r'property "Reference" "[^"]+"','property "Reference" "REF**"',body)
                data=f'(footprint "{key}" (version 20260206) (generator "pcbnew") (layer "F.Cu") {body})\n'
                (ROOT/"RemoteCompact.pretty"/(key+".kicad_mod")).write_text(data,encoding="utf8",newline="\n")
        for model in re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"', text):
            if not (ROOT / model).is_file():
                raise FileNotFoundError(model)
        (ROOT / (name + ".kicad_pcb")).write_text(text, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    REMOTE_MODELS.mkdir(exist_ok=True)
    jack(1, "RJ45_single_candidate")
    jack(4, "KLS12_108_1x4_candidate")
    xiao()
    indicator()
    enclosure()
    retainer()
    antenna()
    boards()
