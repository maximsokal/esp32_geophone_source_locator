# REMOTE native verification gate

Native KiCad 10 CLI is required. Run in a disposable checkout, with a fresh output directory outside this project directory:

```sh
python -m unittest test_verify_remote_native.py
python verify_remote_native.py --out /tmp/remote-native-result
```

The gate copies the project, exports the real XML netlist, compares the actual latest main and indicator board partitions (including singleton and interboard net membership), runs ERC, refills and saves the main board in the copy, runs both DRCs, and requires both GND zones to contain native filled polygons before exporting centered board-only STEP files. Existing source files are not overwritten. Reports and command logs are retained. A nonzero exit is a blocking failure. KiCad version must be 10.x. See https://docs.kicad.org/10.0/en/cli/cli.html.

Board-only STEP exports intentionally omit components; no complete assembly is claimed. Missing footprint model bindings: main JX1, JG1, JB1, JGE1, JL1; indicator JL2. The source contract positions the main board at z=4.4..6 mm and indicator at z=21..22.6 mm, center (0,27,21.8); these transforms must be checked against actual exported STEP axes and board thickness. Do not replace carriers in the superseded reference PCB or duplicate components until fit is verified. Review thermal relief and actual GND island/via connectivity after fill. Physical RJ45 and XIAO auxiliary pin access remain unresolved. No manufacturing or power authorization.

Development evidence: Python syntax and eight equivalent synthetic checks executed in the isolated chat container; no native KiCad present and DNS unavailable. The full native flow, persisted test suite, and actual STEP assembly remain unverified at publication.
