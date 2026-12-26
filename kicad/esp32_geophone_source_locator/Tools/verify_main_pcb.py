"""Check MAIN carriers against the KiCad XML export and mechanical drills."""
import collections
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

from main_layout import layout, ROOT
from verify_electrical_pcb import board_inventory, children


def check(ok, message):
    if not ok:
        raise ValueError(message)


def source_pins(xml):
    source = ET.parse(xml)
    for part in source.findall("./components/comp"):
        fp = part.findtext("footprint", "")
        check(not re.search(r"0805|0603|0402|(?:Resistor|Capacitor|LED)_SMD:", fp),
              f"Discrete SMD {part.get('ref')} {fp}")
        check("PROD589" not in fp, fp)
    pins = {}
    for n in source.findall("./nets/net"):
        name = n.get("name")
        if name.startswith("unconnected-"):
            continue
        for p in n:
            pins[p.get("ref"), p.get("pin")] = name.split("/")[-1]
    return pins


def expected(c, pins):
    signals = {}
    for r, _, _, _, pads, _ in c.parts:
        for number, *_ in pads:
            signals[r, number] = pins.get((r, number), "")
    for ref, _, _, _, _, nets in c.wires:
        for i, name in enumerate(nets, 1):
            signals[ref, str(i)] = name

    def link(r, names):
        for i, name in enumerate(names.split(), 1):
            signals[r, str(i)] = name

    if c.name == "analog":
        link("JA1", "AD7606_BUSY AD7606_CONVST AD7606_RESET AD7606_CS AD7606_FRSTDATA "
             "AD7606_MISO AD7606_SCLK AD7606_DOUTB GND AD7606_5V GND SYS_5V_SW")
        link("JA2", "TCA0_SCL TCA0_SDA TCA1_SCL TCA1_SDA TCA2_SCL TCA2_SDA "
             "TCA3_SCL TCA3_SDA GND I2C_SDA I2C_SCL TCA9548A_RESET")
    if c.name == "signals":
        link("JSIG", "LOGGER_RED GND LOGGER_YELLOW LOGGER_GREEN NRF_RED NRF_YELLOW GND NRF_GREEN")
    if c.name == "control":
        for i in range(1,11):
            check(pins["ADS1",str(i)]==pins["JC5",str(i)]==f"ADS_PIN{i}", "ADS1015 breakout")
        link("U401", " ".join(pins["U401", k] for k in ("VCC","GND","SCL","SDA","OUT","GND")))
    if c.name == "selftest":
        for i, ch in enumerate((3,4,7,8), 1):
            link(f"JT{i}", f"AMP{i}_P AMP{i}_N GEO{i}_P GEO{i}_N ADC_V{ch} GND")
        for r in ("Q401", "Q402", "D401", "D402"):
            link(r, " ".join(pins[r, pin] for pin in ("EBC" if r.startswith("Q") else "AK")))
        for r in ("R401", "R402"):
            chain = [pins[r,"1"], *[f"{r}_TAP{i}" for i in range(1,5)], pins[r,"2"]]
            for i, (a,b) in enumerate(zip(chain,chain[1:]),1):
                link(f"{r}_{i}", f"{a} {b}")
        for i in range(1,11):
            link(f"R403_{i}", pins["R403","1"]+" "+pins["R403","2"])
    return signals


def verify(xml):
    pins = source_pins(xml)
    seed = (ROOT/"esp32_geophone_source_locator.kicad_pcb").read_text("utf8")
    for fp in children(seed,"footprint"):
        ref = re.search(r'property "Reference" "([^"]+)"',fp)[1]
        if " smd " in fp:
            check(ref in {"BT1","BT2","U308","U307","U301","U2301","U3301","U4301"},ref)
    links = collections.defaultdict(list)
    for c in layout():
        text = (ROOT/f"PCB_MAIN/main_{c.name}.kicad_pcb").read_text("utf8")
        check(not re.search(r'\(pad\s+"[^"]*"\s+smd\b', text) and children(text,"segment"), c.name)
        actual = {(r,k):v for r,pads in board_inventory(text).items() for k,v in pads.items()}
        target = expected(c,pins)
        check(actual.keys()==target.keys(), (c.name,actual.keys() ^ target.keys()))
        for key, name in target.items():
            check(actual[key]=={name}, (c.name,key,name,actual[key]))
            if key[0].startswith("J") and key[0] not in ("J2","J101"):
                links[name].append(".".join(key))
        def at(node):
            return map(float,children(node,"at")[0][4:-1].split()[:2])
        drills = []
        for fp in children(text,"footprint"):
            x,y = at(fp)
            for pad in children(fp,"pad"):
                u,v = at(pad)
                d = float(children(pad,"drill")[0][7:-1])
                drills.append((round(x+u-100,5),round(100-y-v,5),d))
        wanted = [(round(x,5),round(y,5),d) for x,y,d,_ in c.drills()]
        check(sorted(drills)==sorted(wanted),c.name+" drill coordinates")
        print(c.name,len(actual),"pins",len(drills),"drills")
    for name,contacts in sorted(links.items()):
        print(name,*contacts)


if __name__ == "__main__":
    verify(Path(sys.argv[1]))

