"""Project routed planar carriers into assembly views without connecting separate boards."""
from pathlib import Path
import re
from activate_vendor_models import spans
from compact_pcb import uid

ROOT = Path(__file__).resolve().parents[1]
CARRIER_NAMES = ("main_analog", "main_selftest", "main_pb2", "main_control",
                 "main_ports", "main_signals", "remote_compact_main", "remote_compact_indicator")


def board_path(name):
    if name not in CARRIER_NAMES:
        folder = "3D_Assembly"
    else:
        folder = "PCB_REMOTE" if name.startswith("remote_") else "PCB_MAIN"
    return ROOT / folder / (name + ".kicad_pcb")


def board_models(text):
    return text.replace("${KIPRJMOD}/3dmodels/", "${KIPRJMOD}/../3dmodels/")


def clean_fields(text):
    # Preserve searchable fields. Only the placed legends are intended for display.
    return re.sub(r'(\(property "(?:Reference|Value)" "[^"]*"[^()]*\(at [^()]+\)\s*'
                  r'(?:\(unlocked yes\)\s*)?\(layer "[FB]\.Fab"\))(?!\s*\(hide yes\))', r'\1 (hide yes)', text)


def planar(name, x, y, prefix=""):
    text = board_path(name).read_text("utf8").replace("${KIPRJMOD}/../3dmodels/", "${KIPRJMOD}/3dmodels/")
    origin = 50 if name.startswith("remote") else 100
    if not re.search(r'\(segment\s', text):
        raise ValueError("No copper in "+name)

    def shift(m):
        return f'({m[1]} {float(m[2])+x-origin:.9g} {float(m[3])+y-origin:.9g}'

    for a,b in spans(text):
        item = text[a:b]
        kind = item[1:].split(None,1)[0]
        if kind in ("version","generator","generator_version","general","paper","layers",
                    "setup","net","title_block","embedded_fonts"):
            continue
        if kind not in ("footprint","segment","via","arc","gr_text","gr_rect","gr_circle","zone"):
            raise ValueError(f"Unsupported carrier item {kind} in {name}")
        if kind == "footprint":
            item = re.sub(r'(\(property "Reference" ")',r'\g<1>'+prefix,item)
        item = re.sub(r'\((at|start|end|mid|center|xy) ([-.\d]+) ([-.\d]+)',shift,item,
                      count=1 if kind=="footprint" else 0)
        # Each physical card has its own copper. Harnesses connect them after assembly.
        item = re.sub(r'\(net "([^"]+)"',lambda m:f'(net "{prefix}{name}/{m[1]}"',item)
        if prefix:
            item = re.sub(r'\(uuid "([^"]+)"\)',lambda m:uid(prefix+m[1]),item)
        yield " "+clean_fields(item)


def note(key, text, x, y, size=1.3):
    return (f' (gr_text "{text}" (at {x} {y}) (layer "Dwgs.User")'
            f' (effects (font (size {size} {size}) (thickness .2))) {uid("index/"+key)})')

