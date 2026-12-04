"""Local hollow jaw with exact coaxial translational swept volume.
The socket is a through-bore, not an axial latch; no force or tool qualification.
"""
import cadquery as cq
import math

def tube(start, axis, inner, outer, length):
    if not (0 < inner < outer and length > 0): raise ValueError('invalid tube')
    axis=axis.normalized()
    s=cq.Solid.makeCylinder(outer,length,start,axis).cut(cq.Solid.makeCylinder(inner,length,start,axis))
    if not s.isValid() or len(s.Solids())!=1: raise ValueError('invalid tube body')
    if abs(s.Volume()-math.pi*(outer**2-inner**2)*length)>1e-7:raise ValueError('tube volume drift')
    return s.Solids()[0]

def sweep_tube(start,axis,inner,outer,length,travel):
    if travel<0:raise ValueError('negative travel')
    return tube(start,axis,inner,outer,length+travel)
