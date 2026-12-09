"""Offline unit transactions on a staged PB2 root (systemd 257.9).

Set PB2_BOOT_STAGE to the prepared Linux root and, when needed,
PB2_SYSTEMD_ANALYZE to the matching systemd-analyze executable.
"""

import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess

import pytest


CONFIG = Path(__file__).resolve().parents[2] / "PocketBeagle2" / "config"
MODULE = "etc/modules-load.d/pb2-cdc-acm.conf"
EARLY = "etc/systemd/system/pb2-storage.service.d/20-early-start.conf"
SERVICE = "pb2-storage.service"
MULTI_USER = "multi-user.target"
BASIC = "basic.target"
BOOT_HASH = "cae84945099901f88c6a96cb1260ab53d930ef7af5cbb7b8fd8893668a0cd8f6"


def analyze(root, *args, debug=False):
    result = subprocess.run(
        [os.environ.get("PB2_SYSTEMD_ANALYZE", "systemd-analyze"), f"--root={root}", *args],
        env={**os.environ, "LC_ALL": "C.UTF-8", "SYSTEMD_LOG_COLOR": "0",
             "SYSTEMD_LOG_LEVEL": "debug" if debug else "info"},
        capture_output=True, text=True, encoding="utf-8", timeout=45,
    )
    assert result.returncode == 0, result.stdout[-4000:] + result.stderr[-8000:]
    assert not re.search(r"ordering cycle|job .*deleted to break", result.stderr, re.I), result.stderr
    return result.stdout


def module_list(root):
    return {
        line.split("#", 1)[0].strip().replace("-", "_")
        for line in analyze(root, "cat-config", "modules-load.d").splitlines()
        if line.split("#", 1)[0].strip()
    }


def unit_dump(root):
    output = analyze(
        root, "--recursive-errors=yes", "--man=no", "--generators=no", "verify",
        SERVICE, MULTI_USER, debug=True,
    )
    return dict(re.findall(r"^\t→ Unit (\S+):\n(.*?)(?=^\t→ Unit |\Z)", output, re.M | re.S))


def dependencies(unit, kind):
    return set(re.findall(rf"^\t\t{kind}: (\S+)", unit, re.M))


@pytest.fixture(scope="module")
def baseline():
    if "PB2_BOOT_STAGE" not in os.environ:
        pytest.skip("offline PB2 root not configured; set PB2_BOOT_STAGE to run the matrix")
    root = Path(os.environ["PB2_BOOT_STAGE"])
    version = analyze(root, "--version").splitlines()[0]
    assert version == "systemd 257 (257.9-1~deb13u1)", version
    assert not any((root / path).exists() for path in (MODULE, EARLY))
    assert hashlib.sha256((root / "boot/firmware/extlinux/extlinux.conf").read_bytes()).hexdigest() == BOOT_HASH
    units = unit_dump(root)
    assert BASIC in dependencies(units[SERVICE], "After")
    assert "cdc_acm" not in module_list(root)
    return root, units[SERVICE], module_list(root)


@pytest.mark.parametrize(("preload", "early"), [
    (False, False), (True, False), (False, True), (True, True),
], ids=["A-baseline", "B-cdc-acm", "C-early-app", "D-combined"])
def test_pb2_boot_variant(baseline, tmp_path, preload, early):
    root, baseline_service, baseline_modules = baseline
    staged = tmp_path / "root"
    shutil.copytree(root, staged, symlinks=True)
    for enabled, path in ((preload, MODULE), (early, EARLY)):
        source = CONFIG / Path(path).name
        if enabled and source.is_file():
            destination = staged / path
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)

    units = unit_dump(staged)
    service = units[SERVICE]
    after = dependencies(service, "After")
    assert (BASIC in after) == (not early), f"{SERVICE} After={sorted(after)}"
    assert module_list(staged) == baseline_modules | ({"cdc_acm"} if preload else set())
    assert dependencies(service, "Requires") == {"sysinit.target", "system.slice", "-.mount"}
    assert dependencies(service, "Wants") == {"sys-kernel-debug.mount"}
    assert after == dependencies(baseline_service, "After") - ({BASIC} if early else set())
    assert {MULTI_USER, "shutdown.target"} <= dependencies(service, "Before")
    assert "shutdown.target" in dependencies(service, "Conflicts")
    assert SERVICE in dependencies(units[MULTI_USER], "Wants")
    for kind in ("BindsTo", "Requisite", "RequiresMountsFor"):
        assert dependencies(service, kind) == dependencies(baseline_service, kind)
    service_settings = "\t\tService State:"
    assert service_settings in service and service_settings in baseline_service
    assert service.split(service_settings, 1)[1] == baseline_service.split(service_settings, 1)[1]
    assert hashlib.sha256((staged / "boot/firmware/extlinux/extlinux.conf").read_bytes()).hexdigest() == BOOT_HASH
