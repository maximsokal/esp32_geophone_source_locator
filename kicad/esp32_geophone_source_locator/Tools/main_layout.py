"""N11BW layout. Millimetres, +Y rear, +Z up. No electrical assignments."""
from pathlib import Path
from dataclasses import dataclass, field
import re

ROOT = Path(__file__).resolve().parents[1]
DIR = ROOT / "3dmodels/geolocator_main"
# Each component's local frame is centred on its mounting board, +Y up in plan.
def library(name, dx=0, dy=0):
    text = (ROOT / "Libraries/Diploma_Electrical.pretty" / (name + ".kicad_mod")).read_text(encoding="utf8")
    rows = re.findall(r'\(pad "([^"]+)" thru_hole \w+ \(at ([-.\d]+) ([-.\d]+)(?: 270)?\) \(size ([.\d]+) [.\d]+\) \(drill ([.\d]+)\)', text)
    if not rows:
        raise ValueError(name)
    return [(n, round(float(x)+dx,5), round(-float(y)+dy,5),float(d),float(w)) for n,x,y,w,d in rows]


def row(count, start=1, pitch=2.54, y=0, drill=1):
    return [(str(i+start), round((i-(count-1)/2)*pitch,5),y,drill,1.65) for i in range(count)]


def corners(x,y):
    return [(i*x,j*y) for i in (-1,1) for j in (-1,1)]


@dataclass
class Card:
    name: str
    w: float
    d: float
    origin: tuple
    vertical: bool = False
    parts: list = field(default_factory=list)
    holes: list = field(default_factory=list)

    def place(self, ref, model, x, y, pads, value=None):
        self.parts.append((ref,model,x,y,pads,value or model))

    def mount(self, points, drill=3.3):
        for x,y in points:
            self.holes.append((x,y,drill))

    # Bare plated wire terminations. No additional solid or purchased header.
    wires: list = field(default_factory=list)

    def wire(self, ref, x, y, nets, dx=2.54, dy=0):
        self.wires.append((ref,x,y,dx,dy,nets.split()))

    def drills(self):
        for _,x,y,dx,dy,nets in self.wires:
            for i in range(len(nets)):
                yield x+i*dx,y+i*dy,1,1.75
        for x,y,d in self.holes:
            yield x,y,d,0
        for _,_,x,y,pads,_ in self.parts:
            for _,dx,dy,d,w in pads:
                yield x+dx,y+dy,d,w


BASE = (-12,4,0)
STUDS = corners(29.85,39.8) + corners(54.75,24.5) + corners(54.75,73.5)
LOW = corners(36,46)
HIGH = corners(18,32)
CELL_X = 51.3  # clearance for the nuts inside the UPS carrier
PORT_Z = 34.6  # centre of J2, relative to the analog PCB top
# Relative to the centre of the lower carrier. No RF trace on the carrier.
RF_HOLE = (35, -21, 6.5)
RF_AXIS = 6.5
KEYS = [(-26,15),(-13,9),(-13,21),(0,15),(22,15)]
CAPS = ("Left","Down","Up","Right","OK")
CAP_BACK = -87.1
KEY_FIXINGS = [(x,z+15) for x,z in corners(30,14)]
KEY_SEAT_Y = -86.15
LEDS = (-25,-17,-9,9,17,25)


def layout():
    base = Card("analog",96,128,BASE)
    base.mount([(x+12,y-4) for x,y in STUDS if -60<x<36 and -60<y<68])
    base.mount(LOW)
    base.holes.append(RF_HOLE)
    base.place("U5","AD7606",-12,-44,library("HW_AD7606_F4_candidate"))
    for i,ref in enumerate(("U6","U9","U12","U15")):
        base.place(ref,"AD620",-16,-16+i*22.7,library("DAT378_AD620_8pin_candidate"))
    base.place("U19","TCA9548A",17,32,library("CJMCU_9548_24pin_candidate"))
    base.place("U307","XIAO",19,-5,[(str(i+1),-7.62,7.62-i*2.54,1,1.65) for i in range(7)] +
               [(str(i+8),7.62,-7.62+i*2.54,1,1.65) for i in range(7)])
    for i,y in enumerate((-36,12)):
        base.place("JA"+str(i+1),"Header12",26 if not i else 16,y,row(12))
    res = row(2,pitch=10.16,drill=.85)
    base.place("U4","LD1117",17,-51,row(3),"LD1117V33")
    base.place("C8","Ceramic",26,-51,row(2,pitch=5.08),"100nF")
    base.place("C9","Radial",14,-58,row(2,pitch=2.5),"10uF")
    base.place("R7","Axial",26,-58,res,"10k")
    base.place("R8","Axial",16,49,res,"10k")
    for i,r in enumerate(("R308","RPOWER1","RPOWER2","RPOWER3")):
        base.place(r,"Axial",-39,-15+i*22.7,res,"10")
    base.wire("JA3",-2,60,"AMP4_P AMP4_N AMP3_P AMP3_N AMP2_P AMP2_N AMP1_P AMP1_N GND ADC_V3 ADC_V4 ADC_V7 ADC_V8")
    base.wire("JA4",43,28,"ESP32_5V NRF_RED NRF_YELLOW NRF_GREEN GND SYS_5V_SW +3.3V",0,-3)
    relay = Card("selftest",80,100,(-12,4,25))
    relay.mount(LOW+HIGH)
    # A-series p. 6 is bottom view. Export negates Y. Start with pin 1 at bottom left.
    relay_pins = [(str(n if sign==-1 else 11-n), (n-3)*2.54,sign*3.81,.9,1.6)
                  for sign in (-1,1) for n in range(1,6)]
    for i,y in enumerate((38,26,12,-2)):
        relay.place(f"K{i+1}","A5WK",-29,y,relay_pins,"A-5W-K")
        relay.place(f"K{i+5}","A5WK",-8,y,relay_pins,"A-5W-K")
        relay.place(f"R{411+i}","Axial",5,y,res,"10k 1%")
        relay.place(f"R{415+i}","Axial",29,y,res,"100k")
    for i in range(20):
        group = 401 if i<5 else 402 if i<10 else 403
        relay.place(f"R{group}_{i%5+1+(5 if i>=15 else 0)}","Divider",
                    -31+(i//5)*14,-14-(i%5)*3.35,res,"34k 0.1%")
    for i,value in enumerate(("100k","10k","150R","1k","1k","4.7k","4.7k")):
        relay.place(f"R{404+i}","Axial",30,7-i*4 if i<2 else -8-(i-2)*4,res,value)
    for i,x in enumerate((-26,-10)):
        relay.place(f"D{401+i}","Diode",x,-39,res,"1N4007")
        relay.place(f"Q{401+i}","SS8050D",x,-45,row(3),"SS8050D")
    for i,(x,y) in enumerate(((0,-39),(9,-39),(20,-19),(31,-38),(16,-39))):
        if i==2:  # C403 follows U401 on the front card.
            continue
        big = i==3
        relay.place(f"C{401+i}","Electrolytic" if big else "Ceramic",x,y,
                    row(2,pitch=3.5 if big else 5.08),"220uF" if big else "100nF")
    for i,y in enumerate((35,21,7,-7)):
        relay.place(f"JT{i+1}","Header6",7.8,y,row(6))
    relay.wire("JT5",4,-46,"SYS_5V_SW GND SELFTEST_SEL_AMP SELFTEST_SEL_GEO SELFTEST_POL DAC_OUT")
    top = Card("pb2",50,70,(-12,4,50))
    top.mount(HIGH)
    top.place("J101","PocketBeagle2",0,0,library("PocketBeagle2_A1_72pin_candidate"))
    top.wire("JP1",-21,21,"ESP32_5V GND PB2_UART0_TX PB2_UART0_RX",0,-12)
    top.wire("JP2",21,21,"PB2_UART_ESP_TX PB2_UART_PB_TX AD7606_CONVST AD7606_RESET AD7606_BUSY GND AD7606_MISO AD7606_FRSTDATA AD7606_CS AD7606_SCLK AD7606_DOUTB",0,-4.2)
    front = Card("control",122,86,(0,-64,44),True)
    front.mount(corners(56,38))
    front.place("U22","ESP32",0,0,library("ESP32_S3_DevKitC",-11.43,26.67))
    front.place("U21","INA3221",-35,14,library("INA3221_Black_Board_15terminal_candidate"))
    front.place("U302","Pololu",-45,-21,library("Pololu_2808_LV"))
    front.place("U305","Barometer",-24,-21,library("GY_BMP280_6pin_candidate"))
    front.place("ADS1","ADS1015",33,-15,row(10,y=-6))
    front.place("U401","MCP4725",33,14,row(4,y=-5)+row(2,5,y=5))
    front.place("C403","Ceramic",33,27,row(2,pitch=5.08),"100nF")
    front.place("R205","Axial",-43,-35,res,"10k")
    front.place("R206","Axial",-26,-35,res,"20k")
    front.place("C301","Electrolytic",19,28,row(2,pitch=3.5),"220uF")
    front.wire("JC1",-57,28,"UPS_5V_OUT GND UPS_5V_AFTER_CH1 BUTTON_ON_5V SYS_5V_SW GND FILTER_5V_in GND AD7606_5V GND ESP32_5V GND",0,-3.4)
    front.wire("JC2",-46,38,"+3.3V GND KEYPAD_ADC GND +3.3V TFT_CS TFT_RST TFT_DC SPI_MOSI SPI_SCLK")
    front.wire("JC3",17,38,"SYS_5V_SW GND SELFTEST_SEL_AMP SELFTEST_SEL_GEO SELFTEST_POL DAC_OUT")
    front.wire("JC4",54,28,"LOGGER_RED LOGGER_YELLOW LOGGER_GREEN GND PB2_UART_ESP_TX PB2_UART_PB_TX GND ESP32_5V GND +3.3V I2C_SDA I2C_SCL TCA9548A_RESET SYS_5V_SW GND",0,-4)
    # Isolated breakout until the installed ADS1015 module pinout is known.
    front.wire("JC5",21.57,-32," ".join(f"ADS_PIN{i}" for i in range(1,11)))
    front.wire("JC6",16,14,"GPIO1_TEMP_ADC GND")
    rear = Card("ports",78,22.6,(0,72.8,28))
    rear.mount(corners(36,8))
    rear.place("J2","QuadRJ45",0,.4,library("KLS12_108_1x4_52pin_candidate"))
    for i in range(4):
        rear.wire(f"JR{i+1}",-29.97+i*15.75,4.3,
                  f"SYS_5V_SW +3.3V GND TCA{i}_SCL TCA{i}_SDA GEO{i+1}_N GEO{i+1}_P",2.1)
    light = Card("signals",74,19,(0,78,65),True)
    light.mount(corners(33,5),2.3)
    for i,x in enumerate(LEDS):
        light.place(f"D{201+i}" if i<3 else f"NRF_LED{i-2}",("Red","Yellow","Green")[i%3],x,0,row(2))
    for i,x in enumerate((-24,-9,6)):
        light.place(f"R{201+i}","Axial",x,-6,res,"330")
    for i,x in enumerate((-6,9,24)):
        light.place(f"R{501+i}","Axial",x,6,res,"330")
    # Two rows of four pins, mating side facing the interior of MAIN.
    pins=[(str(2*i+j+1),x,y,1,1.65)
          for i,x in enumerate((-3.81,-1.27,1.27,3.81))
          for j,y in enumerate((1.27,-1.27))]
    light.place("JSIG","SignalHeader",0,0,pins,"2x04 P2.54")
    return [base,relay,top,front,rear,light]

def model_path(name):
    if name=="QuadRJ45":
        return "connectors/KLS12_108_1x4_candidate"
    if name=="Whip":
        return "geolocator_remote/Whip"
    if name=="Switch":
        return "mechanical/PBS33B_button_candidate"
    return "geolocator_main/"+name


def picture(cx,cy,mode="open"):
    from generate_geolocator import module,uid
    from assembly_views import planar, note
    spread=mode=="spread"

    def place(ref,name,x=0,y=0,z=0,vertical=False,hidden=False):
        node=module(ref,model_path(name),cx+x,cy-y,z,"90 0 0" if vertical else "0 0 0")
        if hidden:
            node=node.replace(' (offset (xyz', ' (hide yes) (offset (xyz')
        return node.replace("MechanicalPreview:"+ref,"MainFit:View_"+ref)

    for c in layout():
        x,y,z=c.origin
        if spread and c.name in ("pb2","selftest"):
            x+=158 if c.name=="selftest" else 240
            z=0
        if c.name=="analog" or (spread and c.name in ("pb2","selftest")):
            yield from planar("main_"+c.name,cx+x,cy-y)
            continue
        yield place("PCB_"+c.name,"PCB_"+c.name,x,y,z,c.vertical)
        for ref,model,u,v,_,_ in c.parts:
            yield place(ref,model,x+u,y if c.vertical else y+v,z-v if c.vertical else z+(.05 if ref=="J2" else 0),c.vertical)
    for ref,model in (("BASE_MAIN","Tray"),("FRONT_MAIN","Front"),("REAR_MAIN","Rear"),
                      ("U24","TFT"),("U306","Keys"),("U308","Power"),("U304","Filter"),
                      ("PORT_BRACKETS","PortBrackets"),("PORT_SCREWS","PortScrews"),
                      ("SIDE_SCREWS","SideScrews"),("SUPPORTS_MAIN","Mounts")):
        if spread and ref=="SUPPORTS_MAIN":
            yield place("LOWER_MOUNTS","LowerMounts")
        else:
            yield place(ref,model)
    yield place("COVER_MAIN","Lid",hidden=mode!="closed")
    for i,(x,z) in enumerate(KEY_FIXINGS,1):
        yield place(f"KEY_BOLT{i}","KeyBolt",x,KEY_SEAT_Y,z)
    for (x,z),key in zip(KEYS,CAPS,strict=True):
        yield place("CAP_"+key,"Cap"+key,x,CAP_BACK,z)
    yield place("SW13","Switch",-54,70.15,PORT_Z,True)
    for i,z in enumerate((17.9,38.1)):
        yield place(f"BT{i+1}","Cell",CELL_X,31.65,z)
    yield note("main", "MAIN   /   3D    ·    PCB   main_analog.kicad_pcb", cx-12,cy-76)
    yield note("other","main_control    main_ports    main_signals    main_selftest    main_pb2",cx-12,cy-72,1)
    if spread:
        yield note("relay","main_selftest",cx+146,cy-61)
        yield note("pb2","main_pb2",cx+228,cy-50)


def board(c,cx,cy):
    from generate_geolocator import module,uid
    yield (f' (gr_rect (start {cx-c.w/2} {cy-c.d/2}) (end {cx+c.w/2} {cy+c.d/2})'
           f' (stroke (width .05) (type default)) (fill none) (layer "Edge.Cuts") {uid(c.name+"/edge")})')
    marks = {
        "analog": [(12,55,"01   ANALOG"),(17,46,"TCA9548A"),(19,-19,"nRF54L15"),
                   (26,-32,"JA1"),(16,16,"JA2"),(-12,-62,"AD7606"),
                   *[(-36,-16+i*22.7,f"G{i+1}") for i in range(4)]],
        "selftest": [(0,47,"02    SELFTEST    /    A-5W-K    REV B"),(-29,-10,"AMP"),(-8,-10,"GEO"),
                     (0,-33,"20 x 34k   /   0.1%"),(-19,-48,"SS8050D"),(31,-45,"220uF"),
                     *[(18,y,f"JT{i+1}") for i,y in enumerate((35,21,7,-7))]],
        "pb2": [(0,32,"03   PB2"),(0,-32,"USB-C"),(-21,0,"P1"),(21,26,"P2")],
        "control": [(33,-27,"ADS1015"),(33,3,"MCP4725"),(33,32,"C403"),(-35,35,"INA3221"),
                    (-45,-31,"POLOLU"),(-24,-31,"BMP280"),(0,37,"ESP32-S3")],
        "signals": [(-17,6,"ESP32"),(21,-6,"nRF54L15")],
        "ports": []
    }
    for n,(x,y,title) in enumerate(marks[c.name]):
        angle=180 if c.vertical else 0
        yield (f' (gr_text "{title}" (at {cx+x:g} {cy-y:g} {angle}) (layer "F.SilkS")'
               f' (effects (font (size 1 1) (thickness .16))) {uid(c.name+"/mark"+str(n))})')
    for i,(x,y,d) in enumerate(c.holes):
        if c.name=="analog" and (x,y,d)==RF_HOLE:
            # The connector body carries the clamping stud and underside nut.
            jack=module("JRF_MAIN",model_path("RFJack"),cx+x,cy-y,0,holes=[(0,0,d)])
            yield jack.replace("MechanicalPreview:JRF_MAIN","MainFit:RFJack")
            antenna=module("AE5001",model_path("Whip"),cx+x+7.5,cy-y,RF_AXIS,"0 0 -90")
            yield antenna.replace("MechanicalPreview:AE5001","MainFit:View_AE5001")
            continue
        key=c.name+str(i)
        yield (f' (footprint "MainFit:Mount_{int(d*10)}" (layer "F.Cu") {uid("mount"+key)} (at {cx+x:g} {cy-y:g})'
               f' (attr board_only exclude_from_pos_files exclude_from_bom)'
               f' (property "Reference" "H_{key}" (at 0 0) (layer "F.Fab")'
               f' (effects (font (size .7 .7) (thickness .1))) {uid("ref"+key)})'
               f' (pad "" np_thru_hole circle (at 0 0) (size {d} {d}) (drill {d})'
               f' (layers "*.Cu" "*.Mask") {uid("hole"+key)}))')
    for ref,x,y,dx,dy,nets in c.wires:
        pattern=f"Wire_{len(nets)}_{dx:g}_{dy:g}"
        yield (f' (footprint "MainFit:{pattern}" (layer "F.Cu") {uid("wire"+ref)} (at {cx+x:g} {cy-y:g})'
               f' (attr through_hole board_only exclude_from_pos_files exclude_from_bom)'
               f' (property "Reference" "{ref}" (at 0 0) (layer "F.Fab")'
               f' (effects (font (size .7 .7) (thickness .1))) {uid(ref)})')
        for i in range(len(nets)):
            shape="rect" if i==0 else "circle"
            yield (f' (pad "{i+1}" thru_hole {shape} (at {dx*i:g} {-dy*i:g}) (size 1.75 1.75)'
                   f' (drill 1) (layers "*.Cu" "*.Mask") {uid(ref+":"+str(i))})')
        yield " )"
    for ref,model,x,y,pads,value in c.parts:
        fp=module(ref,model_path(model),cx+x,cy-y,0)
        fp=fp.replace("MechanicalPreview:"+ref,"MainFit:"+model).replace("(attr board_only","(attr through_hole board_only")
        lead,tail=fp.split(" (model ",1)
        yield lead
        yield (f' (property "Value" "{value}" (at 0 1.35) (layer "F.Fab")'
               f' (effects (font (size .8 .8) (thickness .12))) {uid(ref+"/value")})')
        for i,(number,dx,dy,d,w) in enumerate(pads):
            shape="rect" if i==0 else "circle"
            yield (f' (pad "{number}" thru_hole {shape} (at {dx:.8g} {-dy:.8g}) (size {w} {w}) (drill {d})'
                   f' (layers "*.Cu" "*.Mask") {uid(ref+"/pin"+str(i))})')
        yield ' (model '+tail


def main_boards(header):
    from verify_electrical_pcb import children
    from assembly_views import board_models, board_path, clean_fields
    folder=ROOT/"Libraries/MainFit.pretty"
    folder.mkdir(exist_ok=True)
    library={}

    def write(name,nodes):
        text="\n".join([header.rstrip(),*nodes,")",""])
        text=clean_fields(text)
        if name=="main_layers":
            text=text.replace('(paper "A4")','(paper "A3")')
        for path in re.findall(r'\(model "\$\{KIPRJMOD\}/([^"]+)"',text):
            if not (ROOT/path).is_file():
                raise FileNotFoundError(path)
        for fp in children(text,"footprint"):
            key=fp.split('"')[1].split(":")[1]
            if key in library and name in ("geolocator_main","main_layers","main_closed"):
                continue
            data=fp[fp.index("(attr "):-1]
            data=re.sub(r' \(uuid "[^"]+"\)',"",data)
            data=re.sub(r'property "Reference" "[^"]+"','property "Reference" "REF**"',data)
            data=re.sub(r'property "Value" "[^"]+"',f'property "Value" "{key}"',data)
            data=re.sub(r'(\.step") \(hide yes\)',r'\1',data)
            if library.setdefault(key,data)!=data:
                raise ValueError("Inconsistent land pattern "+key)
        # The six routed PCBs are edited separately in PCB Editor.
        if name not in {"main_"+c.name for c in cards}:
            board_path(name).write_text(board_models(text),encoding="utf8",newline="\n")
    cards = layout()
    for c in cards:
        write("main_"+c.name,board(c,100,100))
    for name,mode in (("geolocator_main","open"),("main_layers","spread"),("main_closed","closed")):
        write(name,picture(120,110,mode))

    for key,data in library.items():
        template=(f'(footprint "{key}" (version 20260206) (generator "pcbnew") '
                  f'(layer "F.Cu") {data})\n')
        (folder/(key+".kicad_mod")).write_text(template,encoding="utf8",newline="\n")
