"""Finite-pool joint selection of individually screened XIAO route envelopes.

This is a search helper, not an assembly or fabrication acceptance gate.
Candidates must already pass source, terminal, fixed-scene and STEP gates.
Do not include a replaceable route in that fixed scene. The selected set must
still be validated together against the complete assembly and round-tripped.
"""
from dataclasses import dataclass
import math


@dataclass(frozen=True)
class Candidate:
    pin: int
    name: str
    length_mm: float
    envelope: object


def select_joint(candidates, expected_pins, *, min_gap_mm=.1, node_limit=100000):
    """Maximize covered pins, then minimize total length in a finite pool.

    All cross-pin pair checks use native solid distance, not only overlap
    volume (coincident imported shapes can defeat an OCCT Boolean common).
    A capped search returns optimal=False even when a full set was found.
    A finite-pool optimum is not proof of physical routing impossibility.
    """
    pins = tuple(expected_pins)
    if not pins or len(set(pins)) != len(pins) or any(type(p) is not int or not 1 <= p <= 12 for p in pins):
        raise ValueError('Invalid expected pins')
    if not math.isfinite(min_gap_mm) or min_gap_mm < .1 or type(node_limit) is not int or node_limit < 1:
        raise ValueError('Invalid search limits')
    groups = {p: [] for p in pins}
    seen = set()
    for c in candidates:
        key = (c.pin, c.name)
        if c.pin not in groups or not c.name or key in seen or not math.isfinite(c.length_mm) or c.length_mm <= 0:
            raise ValueError('Invalid candidate identity or length')
        if len(c.envelope.Solids()) != 1 or not c.envelope.isValid() or not math.isfinite(c.envelope.Volume()) or c.envelope.Volume() <= 0:
            raise ValueError('Invalid candidate envelope')
        seen.add(key)
        groups[c.pin].append(c)
    for group in groups.values():
        group.sort(key=lambda c: (c.length_mm, c.name))
    cache = {}
    def compatible(a, b):
        key = tuple(sorted(((a.pin, a.name), (b.pin, b.name))))
        if key not in cache:
            gap = a.envelope.distance(b.envelope)
            if not math.isfinite(gap) or gap < 0:
                raise ValueError('Invalid native distance')
            # Strict conservative threshold; never allow a near-zero contact.
            cache[key] = gap
        return cache[key] >= min_gap_mm

    best = ()
    best_length = 0.
    nodes = 0
    capped = False
    def visit(remaining, chosen, length):
        nonlocal best, best_length, nodes, capped
        if nodes >= node_limit:
            capped = True
            return
        nodes += 1
        if len(chosen) > len(best) or (len(chosen) == len(best) and length < best_length):
            best, best_length = chosen, length
        if not remaining or len(chosen) + len(remaining) < len(best):
            return
        feasible = {p: [c for c in groups[p] if all(compatible(c, old) for old in chosen)] for p in remaining}
        possible = sum(bool(cs) for cs in feasible.values())
        if len(chosen) + possible < len(best):
            return
        if len(chosen) + possible == len(best) and length + sum(cs[0].length_mm for cs in feasible.values() if cs) >= best_length:
            return
        pin = min(remaining, key=lambda p: (len(feasible[p]), p))
        rest = tuple(p for p in remaining if p != pin)
        for c in feasible[pin]:
            visit(rest, chosen + (c,), length + c.length_mm)
            if capped:
                return
        visit(rest, chosen, length)

    visit(pins, (), 0.)
    selected = tuple(sorted(best, key=lambda c: c.pin))
    return {'selected': selected, 'missingPins': tuple(sorted(set(pins) - {c.pin for c in selected})),
            'fullPoolCoverage': len(selected) == len(pins), 'optimalInFinitePool': not capped,
            'nodes': nodes, 'nativePairChecks': len(cache),
            'rejectedPairs': tuple((k, v) for k, v in sorted(cache.items()) if v < min_gap_mm),
            'totalLengthMm': best_length}
