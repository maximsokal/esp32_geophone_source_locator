# REMOTE module clearance candidate

Baseline 79e3ed4a76ae1fd5a855d1cb0d078b10ba0495f7. Candidate mechanical-only plan. The existing 54 x 80 x 46 mm partition contract is the coordinate authority. The older 80 x 54 mm case and carrier STEP files are not compatible with this geometry and are not silently reused.

The three proposed vertical module placements in remote_spatial_assembly_candidate.json clear the modeled headers and both PCB bounding boxes. XIAO local bounds are derived from STEP vertices, BMI160/BMP280 from current recipes. Keep all actual board placements, copper, centered geophone and RJ45 unchanged. These are provisional transforms, not a released assembly. Do not infer cable fit from the 3.5 mm bare-header separation. The physical mating connector, strain relief, auxiliary XIAO pad wiring and RF endpoint still need measured geometry. The coax corridor covers only two straight sections, not the end connections or bends.

Before integrating native STEP, execute verify_remote_native.py and validate export axes and Z datum. Replace legacy case/carriers with partition-compatible geometry only after reviewing support and access. Do not fabricate or energize; physical harness conflict is unresolved.
