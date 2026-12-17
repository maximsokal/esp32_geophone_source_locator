"""Exercise the NCS host on either side of a simulated HCI transport."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import pytest

ROOT = Path(__file__).resolve().parents[2]


@pytest.mark.parametrize("fault", ["control", "send", "early", "normal"])
def test_hci_turn_reason(fault):
    sdk = Path(os.environ.get("BLE6_NCS_ROOT", "C:/ncs/v3.4.0/nrf"))
    src = sdk.parent / "zephyr/subsys/bluetooth/host/hci_core.c"
    if not src.is_file():
        pytest.skip("NCS Zephyr HCI host source unavailable")
    text = src.read_text(encoding="utf8")
    start = text.index("int bt_hci_disconnect(")
    end = text.index("\n}", text.index("static void hci_disconn_complete_prio(", start))
    code = text[start:end + 2]
    faults = {
        "send": ("disconn->reason = reason;", "disconn->reason = reason == 0x15 ? 0x13 : reason;", "wire[2] == reason"),
        "early": ("conn_handle_disconnected(handle, evt->reason);", "conn_handle_disconnected(handle, 0x13);", "conn_handle_is_disconnected(handle) == reason"),
        "normal": ("conn->err = evt->reason;", "conn->err = 0x13;", "peer.err == reason"),
    }
    if fault != "control":
        old, new, assertion = faults[fault]
        assert code.count(old) == 1
        code = code.replace(old, new)
    build = ROOT / ".test-build"
    build.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="turn-hci-", dir=build))
    (work / "hci_turn.inc").write_text(code + "\n", encoding="utf8")
    spec = work / "manifest.json"
    spec.write_text(json.dumps({"version": 1, "tests": [{
        "name": "hci_turn", "sources": ["tests/host/nrf_hci_turn_probe.c"],
        "include_dirs": ["nRF54L15/include", work.relative_to(ROOT).as_posix()],
    }]}), encoding="utf8")
    result = subprocess.run([sys.executable, "tools/run_host_tests.py", "--manifest", str(spec),
                             "--build-dir", str(work / "build")], cwd=ROOT,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if fault == "control":
        assert result.returncode == 0, result.stdout
    else:
        assert result.returncode != 0 and assertion in result.stdout and "Assertion" in result.stdout, result.stdout
