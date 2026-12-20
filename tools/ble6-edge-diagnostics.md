# Five-node BLE range diagnostics

Do not ask the operator for tape measurements or hand-entered reference distances. Use the logged observations. Label rejected or reused pairs explicitly. A check that includes a rejected distance is a diagnostic counterexample only, never a replacement for accepted geometry.

Run offline with Python 3.13 and mpmath 1.3.0 (also required by the Python regression).
Install mpmath in the test environment with `python -m pip install mpmath==1.3.0`.
No device access, barometer inputs, edge deletion, recording decisions or solver configuration changes.

```sh
python tools/ble6_edge_diagnostics.py input.json --radius-mm 0.5 --out report
```

One input file covers a single fixed deployment and acquisition session. Node 0 is MAIN.
Use a new file after a restart, counter wrap, node remapping, or repositioning. Here is a synthetic example.

```json
[
  {
    "cycle": 1,
    "distances_mm": {
      "01": 2123,
      "02": 2123,
      "03": 2500,
      "04": 3115,
      "12": 3600,
      "13": 3280,
      "14": 3354,
      "23": 3280,
      "24": 4274,
      "34": 1732
    }
  }
]
```

Use original consecutive acquisition IDs, never row numbers. Each cycle must contain ten fresh integer millimetre readings in canonical order within each key. Omit incomplete cycles and preserve numbering gaps. Duplicated or decreasing IDs are errors. The tool cannot detect cached measurements relabelled with new IDs. `conflict_run` counts consecutive conflicts for that holdout, regardless of sign or magnitude. Gaps and inconclusive or compatible rows break the run.

## Interpretation

The supplied radius bounds the absolute error of each input including quantization. 0.5 mm covers **rounding alone**. It is unsuitable as an assumed radio accuracy. Choose the bound from independent evidence before interpreting acquisitions. The firmware's 750 mm tolerance applies to a different quantity.

For each missing edge, the three remaining nodes define a triangle. Trilateration locates each endpoint up to reflection in that plane. The two distances use equal and opposite height signs respectively. See [Liberti et al., Euclidean Distance Geometry and Applications, §3](https://www.math.ucdavis.edu/~saito/data/distmat/liberti-etal_euclidean-dist-geom.pdf#page=27).
The longest base and both predicted distances are independent of the withheld value.
The CSV reports both nominal lengths, measured minus predicted in mm and the conflict run. CSV `branch_status` (formerly `status`) describes the nine-edge prediction. JSON retains each edge's `status` and includes interval bounds and per-branch overlap. The CSV `mesh` column corresponds to the cycle's JSON `status`.

Before prediction, check all ten triangles. For sorted lengths x ≤ y ≤ z and common radius r, a triangle is impossible when z − r > (x + r) + (y + r). Equality permits collinear nodes. JSON `triangle_conflicts` lists impossible node triples, e.g. `013` for MAIN, G1 and G3. These conflicts affect the mesh only. The per-edge `conflict` and `conflict_run` still describe the two-branch test alone.

- A nine-edge prediction is ambiguous. No unmeasured side of the plane is assumed. Empty bounds mean the calculation was infeasible or ill-conditioned. Nominal values alone carry no vote.
- Interval arithmetic conservatively propagates the supplied bound. Reject a nonpositive squared height lower bound or a height interval whose width reaches its lower endpoint, including for the anchor triangle. This conditioning guard can lose sensitivity.
- A mesh is `conflict` if any triangle is impossible or any stable prediction excludes the observation on both branches. This contradicts the joint 3D distance model under the supplied bound. The edge is not identified as faulty.
- Otherwise the mesh is `ambiguous` if any holdout lacks reliable bounds or admits both branches. `compatible` means exactly one overlapping interval per edge. Overlap does not prove a simultaneous realization or absolute scale. A uniform rescaling of all lengths preserves embeddability.
