# REMOTE GND zone candidate

Baseline 3c82ced9fcf1d06cd3c7bd459356a765b8145e56. Two unfilled REMOTE_GND zones, explicit 0.2 mm clearance, 0.25 mm minimum width, 0.25 mm thermal gap, 0.3 mm spokes, island removal mode 0. Existing copper tracks and vias retained; 6 added candidate stitching vias. Edge.Cuts includes Ø26 mm geophone hole; native fill must clip it. No fabricated fill geometry in this file.

## Native verification (KiCad 10, isolated workspace)

Run from this directory in a disposable checkout. Save-board modifies the experimental PCB. Do not export manufacturing files or energize until electrical and mechanical gates pass.

```sh
kicad-cli version
python project_remote_pcb_nets.py --kicad-cli kicad-cli
kicad-cli pcb drc --refill-zones --save-board --all-track-errors --severity-all --exit-code-violations --format json -o remote_main_gnd_drc.json remote_main_gnd_zone_candidate.kicad_pcb
kicad-cli pcb drc --all-track-errors --severity-all --exit-code-violations --format json -o remote_indicator_drc.json remote_indicator_routing_candidate.kicad_pcb
```

The projection verifier targets the earlier routing candidate; independently compare the new candidate pad net partition against that verified board before acceptance. Do not enable full schematic parity on the partitioned board without a partition-aware source schematic. Review all DRC errors, warnings, isolated copper, thermal spokes, hole/edge clearance, and continuity of filled GND on both layers. Confirm each stitching via connects both intended zone regions. Check actual RJ45 harness before power. Export native STEP and integrate in REMOTE assembly only after these gates pass. Cross-layer intersections and free-area raster in the JSON are diagnostic proxies, not EMC evidence.
