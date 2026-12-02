import math

import cadquery as cq
from OCP.BRepAdaptor import BRepAdaptor_Surface
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_spatial_escape_candidate as spatial


def face_edge(face):
    a = BRepAdaptor_Surface(face.wrapped)
    kind = face.geomType()
    if kind == 'PLANE':
        return None
    if kind == 'CYLINDER':
        g = a.Cylinder()
        if abs(g.Radius() - .16) > w.TOL:
            raise ValueError('Unexpected core cylinder radius')
        p = cq.Vector(*g.Location().Coord())
        t = cq.Vector(*g.Axis().Direction().Coord())
        return cq.Edge.makeLine(p + t*a.FirstVParameter(), p + t*a.LastVParameter())
    if kind == 'TORUS':
        g = a.Torus()
        if abs(g.MajorRadius()-3.) > w.TOL or abs(g.MinorRadius()-.16) > w.TOL:
            raise ValueError('Unexpected torus radii')
        p = cq.Vector(*g.Location().Coord())
        x = cq.Vector(*g.Position().XDirection().Coord())
        y = cq.Vector(*g.Position().YDirection().Coord())
        u0, u1 = a.FirstUParameter(), a.LastUParameter()
        def pt(u):
            return p + 3*(x*math.cos(u)+y*math.sin(u))
        return cq.Edge.makeThreePointArc(pt(u0), pt((u0+u1)/2), pt(u1))
    raise ValueError('Unsupported core face '+kind)


def reverse(edge):
    a, b = edge.positionAt(0), edge.positionAt(1)
    if edge.geomType() == 'LINE':
        return cq.Edge.makeLine(b, a)
    return cq.Edge.makeThreePointArc(b, edge.positionAt(.5), a)


def recover(core, source, tangent, goal, goal_tangent):
    pool = [e for f in core.Faces() if (e := face_edge(f)) is not None]
    a, t = source, tangent.normalized()
    goal_tangent = goal_tangent.normalized()
    edges = []
    for _ in range(len(pool)+1):
        if (a-goal).Length < w.TOL:
            if not edges or (t-goal_tangent).Length > w.TOL:
                raise ValueError('Goal tangent drift')
            if edges[-1].geomType() == 'LINE':
                edges[-1] = cq.Edge.makeLine(edges[-1].positionAt(0), goal)
            return edges
        matches = []
        for i, e in enumerate(pool):
            for candidate in (e, reverse(e)):
                if ((candidate.positionAt(0)-a).Length < w.TOL
                        and (candidate.tangentAt(0)-t).Length < w.TOL):
                    matches.append((i, candidate))
        if len(matches) != 1:
            raise ValueError('Missing or ambiguous analytic centerline')
        i, e = matches[0]
        pool.pop(i)
        if e.geomType() == 'LINE':
            along = (goal-a).dot(t)
            if (0 < along <= e.Length()+w.TOL and (a+t*along-goal).Length < w.TOL
                    and (t-goal_tangent).Length < w.TOL):
                edges.append(cq.Edge.makeLine(a, goal))
                a = goal
                continue
            b = a + t*e.Length()
            edges.append(cq.Edge.makeLine(a, b))
        else:
            b = spatial.bend(edges, a, t, e.tangentAt(1))
        if (b-e.positionAt(1)).Length > w.TOL:
            raise ValueError('Reconstruction drift')
        a, t = b, edges[-1].tangentAt(1).normalized()
    raise ValueError('Centerline did not reach the terminal')
