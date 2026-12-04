"""Idealized ring neutral-axis geometry; no force, material or assembly qualification."""
import math

def state(coverage_deg, inset_deg, tab_len, radius, r0=.815, thickness=.12):
    if not (0<coverage_deg<360 and 0<=inset_deg<coverage_deg/2 and radius>=r0>thickness/2 and tab_len>0):raise ValueError('invalid ring geometry')
    half=math.radians(coverage_deg)*r0/(2*radius)
    a=half-math.radians(inset_deg)
    if a<=0:raise ValueError('tab angle crossed symmetry axis')
    # coordinates relative to local cap normal and tangent-cross-normal.
    d=(math.cos(a), math.sin(a))
    tip=radius-.005+tab_len
    return dict(angleRad=a,tip=(tip*d[0],tip*d[1]),axis=d,gap=2*(radius-thickness/2)*math.sin(half),surfaceBendingStrain=thickness/2*abs(1/radius-1/r0))

def open_radius(coverage_deg,gap):
    from scipy.optimize import brentq
    return brentq(lambda r:state(coverage_deg,8,.16,r)['gap']-gap,.815,1.2)

def contract(coverage_deg,negative_inset,positive_inset,negative_len,positive_len,target=1.54):
    R=open_radius(coverage_deg,target);sides=[]
    for sign,inset,length in ((-1,negative_inset,negative_len),(1,positive_inset,positive_len)):
        a,b=state(coverage_deg,inset,length,.815),state(coverage_deg,inset,length,R)
        delta=(b['tip'][0]-a['tip'][0],sign*(b['tip'][1]-a['tip'][1]))
        sides.append(dict(sign=sign,insetDeg=inset,rotationDeg=sign*math.degrees(b['angleRad']-a['angleRad']),deltaLocalMm=delta,tipTravelMm=math.hypot(*delta),initial=a,opened=b))
    return dict(coverageDeg=coverage_deg,meanRadiusMm=R,targetGapMm=target,surfaceBendingStrain=sides[0]['opened']['surfaceBendingStrain'],sides=sides,parallelJawTranslationSufficient=False)
