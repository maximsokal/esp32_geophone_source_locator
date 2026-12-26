"""Nominal mechanical models for MAIN, built independently of the electrical library."""
import sys
import cadquery as cq
from generate_geolocator import block, post, add, save, along_y, BLACK, GREEN, METAL, GOLD
from main_layout import DIR, layout, corners, STUDS, LOW, HIGH, LEDS, PORT_Z, RF_AXIS, KEYS, CAPS, CELL_X, KEY_FIXINGS, KEY_SEAT_Y

BLUE = "#17548a"
PURPLE = "#6a327f"
DARK = "#10161e"
TIN = "#dce4eb"
PLASTIC = "#292f37"
WHITE = "#eef0ef"
RED = "#aa222f"
BRASS = "#c88c37"


def box(a, color, x,y,z,w,d,h,r=0):
    item = block(w,d,h,x,y,z+h/2)
    if r:
        item = item.edges("|Z").fillet(r)
    add(a,item,color)


def cylinder(a,color,x,y,z,r,h):
    add(a,post(r,h,x,y,z),color)


def drill(body,holes):
    if not holes:
        return body
    return body.cut(cq.Compound.makeCompound([post(r,12,x,y,-6).val() for x,y,r in holes]))


def finish(a,name):
    save(a,DIR/(name+".step"))
    print(name,flush=True)


def chip(a,x,y,z,w,d,n=4):
    box(a,DARK,x,y,z,w,d,1.15,.18)
    for side in (-1,1):
        for i in range(n):
            box(a,METAL,x+side*(w/2+.45),y+(i-(n-1)/2)*d/n,z,.9,.34,.38)
    cylinder(a,METAL,x-w*.32,y+d*.3,z+1.15,.27,.02)


def usb(a,x,y,z):
    shell = block(9,7,3.2,x,y,z+1.6).edges("|Y").fillet(1.5)
    add(a,shell.cut(block(8.45,7.5,2.65,x,y,z+1.6).edges("|Y").fillet(1.25)),TIN)
    box(a,DARK,x,y,z+1.28,6.7,6.5,.65)


def little_parts(a,x,y,z,count):
    for i in range(count):
        px=x+2.35*i
        box(a,METAL,px,y,z,1.65,.85,.45)
        box(a,"#b49168" if i%3 else DARK,px,y,z+.45,.98,.85,.08)


# Modules stand on header spacers. Coordinates match the actual carrier drills.
def breakout(a,pads,w,d,color,z=4.5,fix=()):
    b=block(w,d,1.6,0,0,z+.8).edges("|Z").fillet(1.05)
    if fix:
        b=b.cut(cq.Compound.makeCompound([post(1.4,4,x,y,z-1).val() for x,y in fix]))
        for x,y in fix:
            add(a,post(2, .05,x,y,z+1.6).cut(post(1.4,.2,x,y,z+1.55)),TIN)
    add(a,b,color)
    for _,x,y,diam,size in pads:
        cylinder(a,GOLD,x,y,z+1.6,min(size/2,.9),.055)
        box(a,BLACK,x,y,.08,2.12,2.12,z-.08)
        box(a,GOLD,x,y,z+1.66,.5,.5,.8)
        box(a,TIN,x,y,-2.35,.48,.48,2.43)
    return z+1.6


def module(name,pads):
    a=cq.Assembly(name=name)
    if name=="AD620":
        z=breakout(a,pads,32,22,BLUE,fix=corners(13,8.2))
        chip(a,5,4,z,4,5)
        chip(a,5,-4,z,4,5)
        for y in (-4,4):
            box(a,"#138fda",-4.4,y,z,5,6.5,5,.38)
            cylinder(a,BRASS,-5.4,y+1.5,z+5,1, .43)
            box(a,DARK,-5.4,y+1.5,z+5.43,1.5,.27,.03)
            little_parts(a,.2,y*2.1,z,4)
            cylinder(a,"#132639",-9,y,z,1.8,7)
            cylinder(a,TIN,-9,y,z+7,1.7,.22)
        little_parts(a,-1,0,z,5)
    elif name=="AD7606":
        z=breakout(a,pads,40.4,30.4,GREEN)
        chip(a,0,0,z,10,10,16)
        for i in (-1,1):
            for j in range(16):
                box(a,TIN,(j-7.5)*.62,i*5.55,z,.27,1.1,.36)
            little_parts(a,8,i*6,z,5)
        chip(a,-13,0,z,4,6)
        little_parts(a,-16,5,z,4)
    elif name=="TCA9548A":
        z=breakout(a,pads,31,21,PURPLE)
        chip(a,0,0,z,5,9,12)
        for x in (-11,6):
            little_parts(a,x,-4,z,3)
            little_parts(a,x,4,z,3)
    elif name=="LD1117":
        for _,x,y,_,_ in pads:
            box(a,TIN,x,y,-2.5,.6,.5,6)
        box(a,DARK,0,0,3.5,10.2,4.4,9)
        tab=block(10.2,1.2,6,0,1.6,15.5)
        add(a,tab.cut(along_y(1.8,5,0,3,15.5)),TIN)
    elif name=="Radial":
        for _,x,y,_,_ in pads:
            cylinder(a,TIN,x,y,-2.3,.24,3.3)
        cylinder(a,DARK,0,0,1,3.15,10)
        cylinder(a,METAL,0,0,11,2.9,.1)
    elif name=="XIAO":
        z=breakout(a,pads,18,21,"#133736")
        box(a,METAL,0,-2,z,12.2,10,.9,.7)
        box(a,WHITE,0,-2,z+.9,9.6,6.4,.05)
        usb(a,0,8,z)
        cylinder(a,GOLD,-6,-6,z,1.25,.9)
        little_parts(a,-5,-9,z,5)
    elif name=="PocketBeagle2":
        z=breakout(a,pads,35,55,"#1c2832",8)
        box(a,DARK,0,-2,z,13,13,1.25,.4)
        chip(a,0,15,z,8,7,8)
        chip(a,-7,-16,z,5,6,6)
        for x in (-8,7):
            for y in (-10,8,21):
                little_parts(a,x-1,y,z,2)
        for y in (-10,7):
            little_parts(a,-5,y,z,5)
        usb(a,0,-24.9,z)
        for y in (-17,-22):
            box(a,METAL,7,y,z,4.2,3.4,.9)
            cylinder(a,WHITE,7,y,z+.9,1.05,.65)
        box(a,WHITE,2,22,z,8,5,1,.4)
        # Removable card on underside, visible at the edge.
        box(a,METAL,0,20.2,5.8,13,14.4,2.2,.6)
        box(a,DARK,0,28.7,6,10.8,2.6,1.1,.3)
        box(a,RED,0,28.8,7.1,10,2,.08)
    elif name=="ESP32":
        z=breakout(a,pads,25.4,62.74,DARK)
        box(a,BLACK,0,-24,z,18,25.5,.8)
        box(a,METAL,0,-20.7,z+.8,17.5,18.6,2.1,.65)
        for x in (-5.7,5.7):
            usb(a,x,28.5,z)
            box(a,TIN,x,20,z,4.1,3.4,1)
            cylinder(a,BLACK,x,20,z+1,1.25,.55)
        chip(a,-2,10,z,4.7,5)
        chip(a,4,1,z,3.8,4,3)
        box(a,WHITE,-4,0,z,3,3,1)
        for y in (-8,5,15):
            little_parts(a,-7,y,z,7)
    elif name=="INA3221":
        z=breakout(a,pads,32.2,38.1,DARK)
        chip(a,-4,0,z,5,6,8)
        for y in (-11,0,11):
            box(a,METAL,3,y,z,5,3,.7)
            box(a,BLACK,3,y,z+.7,3.5,3,.3)
            box(a,"#469366",11,y,z,8,8,8,.4)
            for dy in (-1.75,1.75):
                cylinder(a,TIN,11,y+dy,z+8,1.25,.2)
                box(a,BLACK,11,y+dy,z+8.2,.4,2,.08)
        little_parts(a,-8,11,z,4)
        little_parts(a,-8,-11,z,4)
    elif name in ("ADS1015","MCP4725","Barometer","Pololu"):
        w,d,c={"ADS1015":(28,17,BLUE),"MCP4725":(16,14,PURPLE),
               "Barometer":(16,12,PURPLE),"Pololu":(15.24,17.78,GREEN)}[name]
        z=breakout(a,pads,w,d,c)
        if name=="Barometer":
            box(a,METAL,0,-1,z,3,3,.95)
            cylinder(a,BLACK,0,-1,z+.95,.35,.06)
            little_parts(a,-5,-3.6,z,5)
        elif name=="Pololu":
            chip(a,0,-1,z,4,5)
            box(a,METAL,0,5,z,5,3,1)
            cylinder(a,DARK,0,5,z+1,1.15,.6)
        else:
            chip(a,0,0,z,4,4,5 if name=="ADS1015" else 3)
            if name=="ADS1015":
                for x in (-10,6):
                    for y in (0,3):
                        little_parts(a,x,y,z,3)
            else:
                little_parts(a,-5,3,z,3)
    elif name=="SignalHeader":
        for _,x,y,_,_ in pads:
            # Solder tails face the panel. The mating pins face the harness.
            box(a,BLACK,x,y,-4.1,2.5,2.5,2.5,.25)
            box(a,GOLD,x,y,-10.1,.62,.62,6)
            box(a,TIN,x,y,-1.6,.62,.62,3.2)
    elif name.startswith("Header"):
        for _,x,y,_,_ in pads:
            box(a,BLACK,x,y,.07,2.5,2.5,2.48,.35)
            box(a,GOLD,x,y,2.55,.62,.62,5)
            box(a,TIN,x,y,-2.8,.62,.62,2.87)
    elif name=="A5WK":
        box(a,PLASTIC,0,0,.15,14,9,.45)
        box(a,"#e7e9df",0,0,.6,14,9,4.55,.5)
        box(a,"#aa3726",-5,0,5.15,.58,7,.04)
        for x in (-2,1,4):
            box(a,"#38536a",x,1,5.15,1.9,.55,.045)
        for _,x,y,_,_ in pads:
            box(a,TIN,x,y,-2.4,.4,.4,2.55)
    elif name in ("Axial","Divider","Diode"):
        color={"Axial":"#d0ae7e","Divider":"#448fa9","Diode":BLACK}[name]
        def axial(radius,length,x,z,c):
            add(a,cq.Solid.makeCylinder(radius,length,(x-length/2,0,z),(1,0,0)),c)
        axial(1.14,6.4,0,1.55,color)
        for x in (-5.08,5.08):
            cylinder(a,TIN,x,0,-2.45,.25,4)
            axial(.25,2.13,x*.84,1.55,TIN)
        if name=="Diode":
            axial(1.15,.72,2.2,1.55,TIN)
        else:
            for x in (-2.55,2.55):
                axial(1.23,.8,x,1.55,color)
    elif name=="SS8050D":
        for x in (-2.54,0,2.54):
            box(a,TIN,x,0,-2.5,.4,.4,4.8)
        body=post(2.57,4.4,0,0,2.3).cut(block(8,3,7,0,-3,4))
        add(a,body,DARK)
    elif name in ("Ceramic","Electrolytic"):
        for _,x,y,_,_ in pads:
            cylinder(a,TIN,x,y,-2.3,.24,3.3)
        if name=="Ceramic":
            box(a,"#ce7631",0,0,1,6.2,2,5,.75)
        else:
            cylinder(a,"#142535",0,0,1,4,11)
            cylinder(a,METAL,0,0,12,3.6,.21)
    elif name in ("Red","Yellow","Green"):
        color={"Red":"#fa352e","Yellow":"#ffc12b","Green":"#37d671"}[name]
        for x in (-1.27,1.27):
            box(a,TIN,x,0,-2.3,.44,.44,6.2)
        cylinder(a,color,0,0,3.9,2.85,.9)
        add(a,post(2.45,5,0,0,4.8).edges(">Z").fillet(2.4),color)
    elif name=="QuadRJ45":
        return
    else:
        raise ValueError(name)
    finish(a,name)



def carrier(c):
    a=cq.Assembly(name="PCB_"+c.name)
    holes=[(x,y,d/2) for x,y,d,w in c.drills()]
    add(a,drill(block(c.w,c.d,1.6,0,0,-.8),holes),GREEN)
    for x,y,d,w in c.drills():
        if w:
            add(a,cq.Workplane().circle(w/2).circle(d/2).extrude(.035).translate((x,y,0)),GOLD)
    finish(a,"PCB_"+c.name)


def generate():
    DIR.mkdir(parents=True,exist_ok=True)
    done=set()
    for c in layout():
        for _,name,_,_,pads,_ in c.parts:
            if name not in done and ("all" in sys.argv or name in sys.argv):
                module(name,pads)
                done.add(name)
        if "all" in sys.argv or c.name in sys.argv:
            carrier(c)

def rf_jack():
    """Nominal cable jack with integral stud. Whip.step seats on the +X face."""
    a=cq.Assembly(name="RFJack")
    # KiCad exports the component origin 0.085 above the bare laminate.
    seat=-.085
    underside=seat-1.6
    cylinder(a,BRASS,0,0,seat,4.95,2)
    box(a,GOLD,0,0,seat+2,9,8,RF_AXIS+2-seat, .65)
    add(a,cq.Solid.makeCylinder(1.45,3,(-4.5,0,RF_AXIS),(-1,0,0)),METAL)
    cylinder(a,BRASS,0,0,underside-3,3.1,4.6)
    washer=post(5,.45,0,0,underside-.45).cut(post(3.2,1,0,0,underside-.6))
    nut=cq.Workplane().polygon(6,9.8).extrude(2.1).translate((0,0,underside-2.55))
    add(a,washer,TIN)
    add(a,nut.cut(post(3.1,3,0,0,underside-3)),BRASS)
    finish(a,"RFJack")


def keycaps():
    """Round push-on caps. The square socket seats on the end of each plunger."""
    arrow=[(-2,-.5),(.2,-.5),(.2,-1.85),(2.25,0),(.2,1.85),(.2,.5),(-2,.5)]
    tick=[(-2.4,0),(-1.65,.75),(-.55,-.4),(1.8,1.85),(2.5,1.1),(-.55,-1.9)]
    turns={"Right":0,"Up":90,"Left":180,"Down":270,"OK":0}
    for key in CAPS:
        a=cq.Assembly(name="Cap"+key)
        cap=along_y(4.9,3.7,0,0,0).edges("<Y").fillet(1.0).edges(">Y").fillet(.35)
        # Stem Ø5.6 to Y=-87.7 followed by a 3.9 square tip to Y=-88.5.
        cap=cap.cut(along_y(3.0,.75,0,.1,0)).cut(block(4.05,1.5,4.05,0,-.65,0))
        add(a,cap,"#117b84" if key=="OK" else "#394550")
        glyph=cq.Workplane("XZ").polyline(tick if key=="OK" else arrow).close().extrude(.08)
        add(a,glyph.rotate((0,0,0),(0,-1,0),turns[key]).translate((0,-3.7,0)),WHITE)
        finish(a,"Cap"+key)


# Coordinates in the enclosure frame. Screws are shown without threads.
PORT_FIXINGS = [(x,z) for x in (-42.3,42.3) for z in (21.6,46.6)]
UPS_FIXINGS = [(y,z) for y in (2,80.5) for z in (14,41.5)]
FILTER_FIXINGS = [(y,z) for y in (-43,-23) for z in (18,38)]


def screw(d,length):
    """Seat at local Z=0, shank towards -Z, recessed cross in the head."""
    r=d*.94
    h=d*.72
    head=post(r,h,0,0,0).edges(">Z").fillet(.48)
    # Sloping drive flanks are visible even when looking down the screw axis.
    flute=(cq.Workplane("XY").workplane(offset=h-1.05).rect(.8*d,.10)
           .workplane(offset=1.15).rect(1.38*d,.94).loft(ruled=True))
    slot=flute.union(flute.rotate((0,0,0),(0,0,1),90))
    return head.cut(slot).union(post(d/2,length,0,0,-length))


def port_hardware():
    brackets=cq.Assembly(name="PortBrackets")
    fasteners=cq.Assembly(name="PortScrews")
    for sign in (-1,1):
        # A folded side cheek clears the edge of the horizontal jack PCB.
        x=36*sign
        rail=block(6.4,22.6,4,x,72.85,24.4)
        cheek=block(6.2,7,31.2,42.3*sign,80.65,34.1)
        rail=rail.union(cheek)
        for y in (64.8,80.8):
            rail=rail.cut(post(1.5,6,x,y,21.5))
            add(fasteners,screw(3,6).translate((x,y,28)),TIN)
        for u,z in PORT_FIXINGS:
            if u*sign>0:
                rail=rail.cut(along_y(1.5,9,u,85,z))
                bolt=screw(3,8).rotate((0,0,0),(1,0,0),-90)
                add(fasteners,bolt.translate((u,86.15,z)),TIN)
        if len(rail.solids().vals())!=1:
            raise ValueError("Detached RJ45 bracket")
        add(brackets,rail,BRASS)
    finish(brackets,"PortBrackets")
    finish(fasteners,"PortScrews")


def along_x(r,length,x,y,z):
    return cq.Workplane("YZ").circle(r).extrude(length).translate((x,y,z))


def side_board(a,y,z,w,h,holes):
    pcb=block(1.6,w,h,64,y,z)
    for u,v in holes:
        pcb=pcb.cut(along_x(1.4,4,62,u,v))
    add(a,pcb,GREEN)


def side_hardware():
    a=cq.Assembly(name="SideScrews")
    for y,z in UPS_FIXINGS+FILTER_FIXINGS:
        # M2.5 x 10 through washer, wall, 2.2 mm spacer and 1.6 mm PCB.
        bolt=screw(2.5,10).rotate((0,0,0),(0,1,0),90)
        add(a,bolt.translate((71,y,z)),TIN)
        bore=along_x(1.4,9,63,y,z)
        add(a,along_x(2.95,1,70,y,z).cut(bore),METAL)
        add(a,along_x(2.5,2.2,64.8,y,z).cut(bore),BRASS)
        nut=cq.Workplane("YZ").polygon(6,5.77).extrude(2).translate((61.2,y,z))
        add(a,nut.cut(along_x(1.25,3,61,y,z)),TIN)
    finish(a,"SideScrews")


def panel(front):
    a=cq.Assembly(name="Face")
    y=-85.15 if front else 85.15
    p=block(134,2,103.5,0,y,45.15).edges("|Y").fillet(2.4)
    bores=[(x,z+45.15,1.65) for x,z in corners(59,45.75)]
    if front:
        p=p.cut(block(67.5,6,47.2,0,y,62).edges("|Y").fillet(1.8))
        bores.extend((x,z,3.95) for x,z in KEYS)
        for x,z in KEY_FIXINGS:
            p=p.cut(along_y(1.4,4,x,y+2,z))
        bores.extend((x,z+44,1.54) for x,z in corners(56,38))
    else:
        p=p.cut(block(65.6,6,15,0,y,PORT_Z))
        p=p.cut(block(12,6,6,57,y,PORT_Z).edges("|Y").fillet(1))
        bores.extend((x,65,2.72) for x in LEDS)
        bores.append((-54,PORT_Z,6.25))
        for x,z in PORT_FIXINGS:
            p=p.cut(along_y(1.65,4,x,87,z))
        bores.extend((x,65-z,1.15) for x,z in corners(33,5))
    for x,z,r in bores:
        p=p.cut(along_y(r,6,x,y+3,z))
        if r<1.8:
            outer=y+(-1 if front else 1)
            head=along_y(r+1.15,1.15,x,outer if front else outer+1.15,z)
            add(a,head.cut(block(2.8,4,.48,x,outer,z)).cut(block(.48,4,2.8,x,outer,z)),METAL)
    add(a,p,PLASTIC)
    finish(a,"Front" if front else "Rear")


def half(top):
    a=cq.Assembly(name="Cover" if top else "Tray")
    z=98.4 if top else -8.1
    body=block(140,180,3,0,0,z)
    vents=[block(18,2.5,6,x,s*y,z).val() for x in range(-55,56,22)
           for y in (50,56,62,68) for s in (-1,1)]
    add(a,body.cut(cq.Compound.makeCompound(vents)),BLACK)
    for x in (-68.5,68.5):
        wall=block(3,180,51.75,x,0,(45.15 if top else -6.6)+51.75/2)
        if x>0 and not top:
            for u,v in UPS_FIXINGS+FILTER_FIXINGS:
                wall=wall.cut(along_x(1.4,5,66,u,v))
        add(a,wall,BLACK)
    for y in (-88.075,88.075):
        box(a,PLASTIC,0,y,93.9 if top else -6.6,134,3.85,3)
    for x,y in STUDS:
        h=91.9 if top else -6.6
        add(a,post(3.1,5,x,y,h).cut(post(1.25,6,x,y,h-.5)),PLASTIC)
    finish(a,"Lid" if top else "Tray")


def support(lower=False):
    a=cq.Assembly(name="Stand")
    for points,z in ((LOW,0),(HIGH,25)):
        if lower and z:
            continue
        for x,y in points:
            x-=12
            y+=4
            # Separate blind inserts, on the two faces of the spacer.
            body=cq.Workplane().polygon(6,5.6).extrude(23.4).translate((x,y,z))
            add(a,body.cut(post(1.4,24,x,y,z)),BRASS)
            for level in (z-3.1,z+25):
                head=post(2.45,1.5,x,y,level)
                add(a,head.cut(block(.7,4,3,x,y,level+.75)),TIN)
    for x,z in corners(56,38):
        add(a,along_y(2.7,18.55,x,-65.6,44+z),BRASS)
    for x,z in corners(33,5):
        sleeve=along_y(2,6.15,x,84.15,65-z).cut(along_y(1.1,7,x,84.5,65-z))
        add(a,sleeve,BRASS)
        add(a,along_y(1,12,x,86.15,65-z),TIN)
        nut=cq.Workplane("XZ").polygon(6,4.5).extrude(1.6).translate((x,76.4,65-z))
        add(a,nut.cut(along_y(1,2,x,76.5,65-z)),TIN)
    finish(a,"LowerMounts" if lower else "Mounts")


def display():
    a=cq.Assembly(name="TFT")
    box(a,RED,0,-80,37,86,1.6,50)
    box(a,WHITE,0,-82.25,37.2,69.2,2.9,49.6)
    box(a,"#102333",0,-83.83,39.1,65.5,.26,45.8)
    box(a,"#263a50",0,-83.99,40.4,57.6,.06,43.2)
    for i in range(14):
        box(a,GOLD,-40,-79.65,45+i*2.54,1.4,5.5,1.25)
    for x,z in corners(40,22):
        add(a,along_y(2.3,3.35,x,-80.8,z+62),BRASS)
    finish(a,"TFT")
    a=cq.Assembly(name="Keypad")
    board=block(68,1.6,37,0,-72,15)
    for x,z in KEY_FIXINGS:
        board=board.cut(along_y(1.4,4,x,-70,z))
    add(a,board,GREEN)
    for x,z in KEYS:
        box(a,DARK,x,-75,z-3.5,7,4.4,7)
        box(a,METAL,x,-77.55,z-3.3,6.6,.7,6.6)
        add(a,along_y(2.8,9.8,x,-77.9,z),BLACK)
        box(a,"#40454b",x,-88.1,z-1.95,3.9,.8,3.9)
    for x in (-18.54,-16,-13.46):
        box(a,GOLD,x,-69.1,0,.6,4.2,.6)
    finish(a,"Keys")

    # One reusable M2.5 stack, local origin at the outer face of the panel.
    a=cq.Assembly(name="KeyBolt")
    add(a,screw(2.5,18).rotate((0,0,0),(1,0,0),90),TIN)
    pcb_front=-72.8-KEY_SEAT_Y
    sleeve=along_y(2.25,pcb_front-2,0,pcb_front,0)
    add(a,sleeve.cut(along_y(1.4,14,0,14,0)),BRASS)
    nut_end=pcb_front+1.6+2
    nut=cq.Workplane("XZ").polygon(6,5.77).extrude(2).translate((0,nut_end,0))
    add(a,nut.cut(along_y(1.25,3,0,nut_end+.5,0)),TIN)
    finish(a,"KeyBolt")


def power():
    a=cq.Assembly(name="UPS")
    side_board(a,39.65,28,89,42,UPS_FIXINGS)
    for z in (17.9,38.1):
        for y in (-2.65,65.95):
            box(a,BLACK,CELL_X+3.45,y,z-9.6,16.9,3,19.2)
        for dz in (-9.45,9.45):
            box(a,BLACK,CELL_X+8.25,31.65,z+dz-.5,7.3,65.6,1)
    for z in (15,41):
        box(a,DARK,62,74,z-4,2.4,7,8)
    shell=block(9,7,3.2,57,80.65,PORT_Z).edges("|Y").fillet(1.53)
    add(a,shell.cut(block(8.4,7,2.6,57,81,PORT_Z).edges("|Y").fillet(1.23)),TIN)
    box(a,BLACK,57,81,PORT_Z-.3,6,6,.6)
    box(a,BLACK,61,80,PORT_Z-1.6,4.4,6,3.2)
    finish(a,"Power")
    a=cq.Assembly(name="Cell")
    add(a,along_y(9.12,64.4,0,32.2,0),"#238bc6")
    add(a,along_y(8.9,.25,0,-32.2,0),METAL)
    add(a,along_y(8.7,.2,0,32.4,0),BLACK)
    add(a,along_y(5.6,.35,0,32.75,0),TIN)
    finish(a,"Cell")
    a=cq.Assembly(name="Filter")
    side_board(a,-33,28,50,28,FILTER_FIXINGS)
    for y in (-52.5,-13.5):
        box(a,"#448753",59,y,21,8.4,9,14)
        for z in (25,31):
            add(a,cq.Solid.makeCylinder(2.2,.42,(54.38,y,z),(1,0,0)),TIN)
    for z in (21.8,34.2):
        add(a,cq.Solid.makeCylinder(5.55,9,(54.2,-33,z),(1,0,0)),BLACK)
        add(a,cq.Solid.makeCylinder(4.85,.25,(53.95,-33,z),(1,0,0)),PLASTIC)
    for y in (-43,-23):
        add(a,cq.Solid.makeCylinder(3.6,8.1,(55.1,y,28),(1,0,0)),BLUE)
        add(a,cq.Solid.makeCylinder(3,.2,(54.9,y,28),(1,0,0)),TIN)
    finish(a,"Filter")


if __name__=="__main__":
    generate()
    if "case" in sys.argv or "all" in sys.argv:
        panel(True)
        panel(False)
        half(False)
        half(True)
        port_hardware()
        side_hardware()
        support()
        support(True)
        display()
        keycaps()
        rf_jack()
        power()
