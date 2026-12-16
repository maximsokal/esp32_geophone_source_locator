"""Run BLE replay checks with mandatory SDK and dataset coverage (exit 2 if blocked)."""
import os
import sys
from pathlib import Path

import ble6_research_replay as replay


class RequiredCoverage:
    def __init__(self):
        self.missing = []

    def pytest_runtest_logreport(self, report):
        if report.skipped:
            self.missing.append(report.nodeid)


def main():
    import pytest
    os.environ.setdefault("BLE6_NCS_ROOT", str(replay.resolve_ncs_nrf_root().resolve()))
    os.chdir(replay.ROOT)
    sdk = Path(os.environ["BLE6_NCS_ROOT"])
    for path in (sdk / "subsys/bluetooth/cs_de/cs_de.c",
                 sdk / "subsys/bluetooth/services/ras/rreq/ras_rreq.c",
                 sdk.parent / "zephyr/subsys/bluetooth/host/cs.c",
                 replay.OWL / "owl-indoor.parquet", replay.OWL / "owl-outdoor.parquet",
                 replay.WIEME / "mapping.csv", replay.WIEME / "outdoor_mapping.csv",
                 replay.XU, replay.DATA / "cs_de_gaps_data_v1/cs_de_gaps_data_v1/tones.csv",
                 replay.DATA / "cs_de_gaps_data_v1/cs_de_gaps_data_v1/procedures.csv"):
        if not path.exists():
            print(f"BLOCKED missing {path}", file=sys.stderr)
            return 2
    coverage = RequiredCoverage()
    result = pytest.main(["-q", "-rs", "tests/python/test_ble6_replay_firmware_policy.py",
        "tests/python/test_ble6_research_datasets.py", "tests/python/test_ble6_series_benchmark.py",
        "tests/python/test_nrf_cs_production_handlers.py::test_production_cs_handlers_enforce_deadline_and_reject_foreign_steps[sdk-ras]"],
        plugins=[coverage])
    if result:
        return int(result)
    if coverage.missing:
        print("BLOCKED skipped mandatory checks", *coverage.missing, sep="\n", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
