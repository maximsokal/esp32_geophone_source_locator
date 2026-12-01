# Stage 5.5.17.4.5.2 — interboard routes and endpoint contract (partial)

Geometry baseline `0ef3e19fc1d04342333a2ff6d1de6966c45132ca`. The subsequently observed main commit `45f8dc275f1791d9af4297161d38db174ca7b445` changes WebXR files only; no KiCad baseline drift was found in the comparison. This slice preserves all electrical PCBs and existing spatial previews. Native grill skills are unavailable; source review was manual.

## JL1–JL2

Five complete geometric wire paths between the ideal crimp exits are defined by `remote_interboard_route_contract.json`. They replace the ten old JL launch sweeps, not the other 26 initial segments. Do not overlay the old JL launch models with these new paths. All five connector pad nets were inspected in both pinned candidate PCB files (main `da5410d0280d546e8148e25f0bade7a6432d6a64`, indicator `61582017d6837fbe895e65b1b32f67124f0d6cca`), and the five pin identities match. No claim of native netlist equivalence.

CadQuery 2.8.0 / OpenCascade: 42 tangent quarter-circle bends at centerline radius 3 mm, five copper solids and five jacket solids. Native length total 283.820337 mm, individual lengths 57.166723, 70.303890, 64.016279, 45.166723 and 47.166723 mm. These exclude already modeled crimp wire portions, service slack and manufacturing allowances, not production cut lengths. The 0.7 mm jacket diameter and 0.32 mm core diameter are inherited unqualified assumptions. Twenty material joins with the two terminal ends per wire pass single-valid-solid union and no positive common volume. Native screening against 247 reconstructed obstacles (including 26 other launch sweeps and a 0.6 mm Z guard on both faces of the indicator PCB) gives 1,235 pair checks and zero positive-volume overlap. Ten wire pairs have zero overlaps and minimum jacket separation 0.418034 mm. Both STEP files re-import as five valid solids each, preserving volumes and bounds. The extra 0.6 mm solder envelope is a provisional design margin, not actual solder geometry. Complete case, populated board and full imported assembly remain unaudited. No electrical, material, mechanical, strain-relief or physical qualification.

## Endpoint contract

`remote_endpoint_contract_candidate.json` captures all 31 wire identities and 36 socket endings, with actual source board pad numbers/nets for JL1/JL2 and nominal XIAO pad centers from the pinned actual vendor PCB. Nine U9 back copper pad records and three test point records retain the source coordinates. The nominal world transform comes from the prior XIAO layout and orientation; it is not a verified solder center. BMI160, BMP280 and geophone coordinates are explicitly local footprint candidates, with null world coordinates. Their actual pad mapping, mating part, terminal height and solder geometry must be verified before complete routing. The previous `JL1`/`JL2` logical signal targets are not separate wires to XIAO; they are paired across the two PCB headers.

For XIAO pin 17/D11, TP13 is separated from the signal by R16 (0R, `smd dnp`); pin 18/D12, TP14 by R17 (0R, `smd dnp`). These are verified source PCB facts, not evidence of actual hardware population. Pin 26 uses source GND/TP3. Actual module revision and Sense/non-Sense population must be established; verify unpowered continuity before accepting access; select manufacturer-supported access or separately review any hardware alteration. No board, jumper, resistor or firmware pin change performed. All 26 component-side endpoint routes remain blocked by physical endpoint qualification; none counted as completed. The existing guide has not been converted to qualified strain relief.

## Reproduction and checks

```sh
python build_remote_endpoint_contract.py > /tmp/remote_endpoint_contract_candidate.json
python -m unittest -v test_remote_interboard_routes
python generate_remote_interboard_routes.py --out /tmp/remote-interboard-routes
```

9/9 tests passed (15.886 s), including independent native geometry validation, incorrect pin, radius, tangent, discontinuity and fail-closed provisional endpoint checks. A tuple/list serialization test initially failed; the generator now emits lists consistently. Six previous local source Git blobs are checked by the generator; endpoint facts were extracted from the pinned source files through GitHub and recorded with blob identifiers, not automatically extracted by the endpoint fixture generator. Full regression, DRC/ERC and actual assembly were not run. Stage 5.5.17.4.5 remains open. Do not fabricate or energize.
