# REMOTE preliminary routing candidate

Baseline 65923454259324a50526fb7dd10fb3f894461667. Direct sheet graph extraction, not native KiCad XML. Both candidate boards retain existing placement, centered Ø26 mm cutout and no geophone supports. Source nets derived from symbol pin coordinates and wires/labels; native export and equivalence check remain mandatory. Local labels are provisional names, not native hierarchical names. JX1 pin order remains provisional; 17/18/26 auxiliary access unresolved. All tracks 0.25 mm, clearance 0.2 mm, via 0.65/0.3 mm. Grid routing is not a substitute for copper/power/analog design review or native DRC. No ground plane, return path, EMI, thermal/current or fabrication sign-off. Original seeds remain unchanged.

main: 14/16 multi-pad nets, 47/50 connection edges, 599 segments, 24 vias. Unrouted: TCAx_SDA, GEO_N. 128636 static clearance comparisons.
indicator: 9/9 multi-pad nets, 12/12 connection edges, 161 segments, 1 vias. Unrouted: none. 8075 static clearance comparisons.

Native CLI not installed, container DNS blocked. Run project_remote_pcb_nets.py and native DRC on both candidates before accepting. No user PC accessed. Manual review, native grill unavailable.
