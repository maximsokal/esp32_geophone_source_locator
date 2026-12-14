"""Run VS Code commands in an isolated checkout. No probe or real west is reachable."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

import pytest

ROOT = Path(__file__).resolve().parents[2]
pytestmark = pytest.mark.skipif(sys.platform != "win32", reason="Windows PowerShell and SUBST")
FLASH = "nRF54L15: Flash firmware"
FORCE = "nRF54L15: Rebuild + Flash firmware"

WEST = r'''
import os, sys, subprocess
from pathlib import Path

args = sys.argv[1:]
mode = os.environ.get("MODE")
root = Path(os.environ["CHECKOUT"])
with open(os.environ["EVENTS"], "a") as f:
    print(args[0], file=f)
if args[0] == "flash":
    assert "--skip-rebuild" in args and "--verify" in args and "--cmd-load=nrf54l-load-committed" in args
    sys.exit(7 if mode == "flash-error" else 0)
assert args[:3] == ["build", "-p", "always"]
b = Path(args[args.index("-d")+1])
if mode == "cancel":
    import time
    marker = root.parent / "waiting"
    marker.write_text(Path(args[7]).drive)
    for _ in range(300):
        if not marker.exists():
            break
        time.sleep(0.1)
    sys.exit(9)
if mode == "build-error":
    sys.exit(8)
z = b/"zephyr"/"zephyr"
z.mkdir(parents=True, exist_ok=True)
for p in [b/"domains.yaml", b/"CMakeCache.txt", z/"runners.yaml", z/"zephyr.hex", z/"zephyr.bin", z/"zephyr.elf"]:
    p.write_text("fixture")
(b/"zephyr"/"CMakeCache.txt").write_text("APPLICATION_SOURCE_DIR:PATH="+Path(args[7]).as_posix()+"\n")
(z/".config").write_text("CONFIG_GPIO=y\nCONFIG_I2C=y\nCONFIG_I2C_TARGET=y\nCONFIG_I2C_NRFX_TWIS_BUF_SIZE=144\nCONFIG_HWINFO=y\n")
h = b/"zephyr"/"nrf_build_info"/"nrf_build_info.h"
h.parent.mkdir(exist_ok=True)
commit = subprocess.check_output(["git","-C",root,"rev-parse","HEAD"], text=True, env={k:v for k,v in os.environ.items() if k!="GIT_DIR"}).strip()
if mode == "wrong-sha":
    commit = "0"*40
h.write_text(f'#define NRF_BUILD_GIT_COMMIT "{commit}"\n#define NRF_BUILD_GIT_DIRTY {int(mode=="wrong-dirty")}\n')
if mode == "edit":
    (root/"changed").touch()
'''


@pytest.fixture
def wrapper(tmp_path):
    root = tmp_path / "test checkout"
    project = root / "nRF54L15"
    (project / "zephyr").mkdir(parents=True)
    (project / "scripts").mkdir()
    (root / "tools").mkdir()
    for name in ["nRF54L15/ncs.ps1", "tools/tool_encoding.ps1"]:
        shutil.copy(ROOT / name, root / name)
    for name, event in [("pad_hex_rram_line.ps1", "pad"), ("verify_rram_tail.ps1", "readback")]:
        (project / name).write_text(f"Add-Content $env:EVENTS {event} -Encoding ascii\n")
    (project / "scripts/nrf54l_rram_commit.tcl").touch()
    (project / "scripts/nrf_image_integrity.py").write_text(
        'import os\nwith open(os.environ["EVENTS"], "a") as f: print("integrity", file=f)\n'
    )
    sdk = tmp_path / "sdk"
    (sdk / ".west").mkdir(parents=True)
    (sdk / "zephyr/boards/seeed/xiao_nrf54l15").mkdir(parents=True)
    (sdk / "nrf").mkdir()
    (sdk / "nrf/VERSION").write_text("VERSION_MAJOR = 3\nVERSION_MINOR = 4\nPATCHLEVEL = 0\n")
    (sdk / "nrf/west.yml").write_text("sdk version 1")
    launcher = tmp_path / "launcher"
    launcher.mkdir()
    (launcher / "nrfutil.cmd").write_text(
        '@echo off\nset "PATH=%~dp0..\\sdk;%PATH%"\n"%PYTHON_EXE%" "%~dp0launch.py" %*\n'
    )
    (launcher / "launch.py").write_text(
        'import subprocess, sys\nargs = sys.argv[1:]\n'
        'assert args[:6] == ["sdk-manager","toolchain","launch","--ncs-version","v3.4.0","--"]\n'
        'sys.exit(subprocess.call(args[6:]))\n'
    )
    events = tmp_path / "events"
    events.touch()
    (sdk / "west.py").write_text(WEST)
    (sdk / "west.cmd").write_text('@echo off\n"%PYTHON_EXE%" "%~dp0west.py" %*\n')
    (sdk / "python.cmd").write_text('@echo off\n"%PYTHON_EXE%" %*\n')
    (sdk / "arm-zephyr-eabi-gcc.cmd").write_text("@echo fixture\n")
    tasks = {t["label"]: t for t in json.loads((ROOT / ".vscode/tasks.json").read_text())["tasks"]}
    env = dict(os.environ, USERPROFILE=str(tmp_path), CHECKOUT=str(root), EVENTS=str(events),
               PYTHON_EXE=sys.executable, NRF_BASE=str(sdk / "nrf"), ZEPHYR_SDK_INSTALL_DIR=str(sdk),
               PATH=os.pathsep.join([str(sdk), str(Path(shutil.which("git")).parent),
                                     str(Path(shutil.which("powershell")).parent),
                                     os.environ["SystemRoot"] + r"\System32"]))
    for key in list(env):
        if key.startswith("GIT_"):
            del env[key]

    def git(*args):
        subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                        "-c", "commit.gpgsign=false", *args], cwd=root, env=env, check=True)

    git("init", "-q")
    git("add", ".")
    git("commit", "-qm", "fixture")
    build = tmp_path / ".ncs-workspaces/esp32_geophone_source_locator/nrf54l15-production-v3.4.0"

    def run(label=FLASH, *, mode="", action=None, fail=False, **extra):
        task = tasks[label]
        args = [a.replace("${workspaceFolder}", str(root)) for a in task["args"]]
        if action:
            args[-1] = action
        events.write_text("")
        if mode == "pinned":
            extra["PATH"] = env["PATH"].replace(str(sdk), str(launcher), 1)
        if mode == "cancel":
            return subprocess.Popen([task["command"], *args], cwd=root, env=dict(env, MODE=mode))
        proc = subprocess.run([task["command"], *args], cwd=root, env=dict(env, MODE=mode, **extra),
                              capture_output=True, timeout=60)
        output = (proc.stdout + proc.stderr).decode(errors="replace")
        assert (proc.returncode != 0) == fail, output
        return events.read_text().splitlines(), output

    return run, git, root, build


HIT = ["pad", "integrity", "flash", "readback"]
MISS = ["build", *HIT]


def test_five_vscode_flashes(wrapper):
    run, _, _, _ = wrapper
    calls = []
    for i in range(5):
        events, output = run()
        calls.extend(events)
        assert events == (HIT if i else MISS), output
        assert "PRODUCTION_PROBE: PASS" in output
    assert calls.count("build") == 1
    assert calls.count("flash") == calls.count("readback") == 5



def test_git_and_recovery(wrapper):
    run, git, root, b = wrapper
    manifest = b / "production-cache.json"
    assert run()[0] == MISS
    git("commit", "--allow-empty", "-qm", "new commit")
    events, output = run()
    assert events == MISS and "new commit" in output
    for mode in ["wrong-sha", "wrong-dirty", "edit"]:
        assert run(FORCE, mode=mode)[0] == MISS
        assert not manifest.exists()
    for _ in range(2):
        events, output = run()
        assert events == MISS and "dirty checkout" in output and not manifest.exists()
    git("add", "changed")
    assert run()[0] == MISS and not manifest.exists()
    git("commit", "-qm", "tracked")
    assert run(action="build")[0] == ["build"]
    assert run()[0] == HIT
    (root / "changed").write_text("unstaged")
    assert run()[0] == MISS and not manifest.exists()
    git("commit", "-qam", "updated")
    assert run()[0] == MISS
    assert run(GIT_DIR=str(root / "missing"))[0] == MISS and not manifest.exists()
    assert run()[0] == MISS
    assert run(mode="flash-error", fail=True)[0] == HIT[:-1]
    assert run()[0] == HIT
    events, output = run(FORCE, mode="pinned")
    assert events == MISS and "forced rebuild" in output and "Launching pinned" in output
    assert run(FORCE, mode="build-error", fail=True)[0] == ["build"]
    assert not manifest.exists()
    assert run()[0] == MISS
    assert run(action="clean")[0] == [] and not b.exists()
    assert run()[0] == MISS


def test_artifacts_sdk_and_subst(wrapper):
    run, _, root, b = wrapper
    assert run()[0] == MISS
    manifest = b / "production-cache.json"
    manifest.unlink()
    assert run()[0] == MISS
    manifest.write_text("{")
    assert run()[0] == MISS
    data = json.loads(manifest.read_text(encoding="utf-8-sig"))
    for name in ["zephyr/zephyr/zephyr.hex", "zephyr/zephyr/zephyr.bin", "zephyr/zephyr/zephyr.elf",
                 "zephyr/zephyr/.config", "domains.yaml", "zephyr/zephyr/runners.yaml",
                 "CMakeCache.txt", "zephyr/CMakeCache.txt", "zephyr/nrf_build_info/nrf_build_info.h"]:
        (b / name).write_text("corrupt")
        events, output = run()
        assert events == MISS and "artifact checksum mismatch" in output
    (b / "domains.yaml").unlink()
    assert run()[0] == MISS
    drive = Path(data["inputs"]["application"]).drive
    assert drive and not Path(drive + "\\").exists()
    subprocess.run(["subst", drive, str(root)], check=True)
    try:
        assert run()[0] == MISS
        assert run()[0] == HIT
    finally:
        subprocess.run(["subst", drive, "/D"], check=True)
    assert run()[0] == MISS
    (root.parent / "sdk/nrf/west.yml").write_text("sdk version 2")
    assert run()[0] == MISS
    assert run(CFLAGS="-Os")[0] == MISS
    assert run(CFLAGS="-Os")[0] == HIT
    assert run(ZEPHYR_SDK_INSTALL_DIR=str(root))[0] == MISS
    assert run(ZEPHYR_SDK_INSTALL_DIR=str(root))[0] == HIT
    (root.parent / "sdk/arm-zephyr-eabi-gcc.cmd").write_text("@echo updated\n")
    assert run(ZEPHYR_SDK_INSTALL_DIR=str(root))[0] == MISS


def test_cancel_and_exclusion(wrapper):
    run, _, root, b = wrapper
    assert run()[0] == MISS
    # The fake west waits inside a pristine build while another wrapper tries clean.
    marker = root.parent / "waiting"
    proc = run(FORCE, mode="cancel")
    try:
        for _ in range(200):
            if marker.exists() and marker.stat().st_size:
                break
            time.sleep(0.1)
        assert marker.exists()
        assert not (b / "production-cache.json").exists()
        assert run(action="clean", fail=True)[0] == []
        assert b.exists()
    finally:
        proc.kill()
        proc.wait(timeout=10)
        if marker.exists():
            drive = marker.read_text()
            marker.unlink()
            if drive and Path(drive + "\\").resolve() == (root / "nRF54L15").resolve():
                subprocess.run(["subst", drive, "/D"], check=True)
    assert run()[0] == MISS


def test_compare_refreshes_only_production_cache(wrapper):
    run, _, root, b = wrapper
    sdk = root.parent / "sdk"
    (sdk / "arm-zephyr-eabi-size.cmd").write_text("@exit /b 0\n")
    overlay = (ROOT / "nRF54L15/ncs/channel_sounding.conf").read_text()
    proof = [f"# {line[:-2]} is not set" if line.endswith("=n") else line
             for line in overlay.splitlines() if line.startswith("CONFIG_")]
    with (sdk / "west.py").open("a") as f:
        f.write('\nif "--" in args:\n    with (z/".config").open("a") as cfg:\n')
        f.write(f'        print({chr(10).join(proof)!r}, file=cfg)\n')
    assert run()[0] == MISS
    assert run(action="compare")[0] == ["build", "build"]
    assert (b / "production-cache.json").exists()
    assert run()[0] == HIT
