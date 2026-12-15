import json
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]


def test_vscode_tasks_cover_local_web_esp_and_canonical_nrf_surfaces_without_hidden_flash():
    tasks_path = REPO_ROOT / ".vscode" / "tasks.json"
    document = json.loads(tasks_path.read_text(encoding="utf-8"))
    tasks = document["tasks"]
    labels = {task["label"] for task in tasks}

    expected = {
        "Tests: Host C",
        "Tests: Python",
        "Tests: Web",
        "Tests: nRF54L15",
        "Build: nRF54L15 production (NCS)",
        "nRF54L15: Flash firmware",
        "nRF54L15: Monitor logs",
        "nRF54L15: PlatformIO compatibility build",
        "nRF54L15: PlatformIO native software tests",
        "nRF54L15: MAX-45 Channel Sounding proof",
        "Tests: All (no flash)",
        "Build: ESP Unity",
        "Build: ESP production",
        "ESP32-S3: Flash production",
        "Build: ESP production (pb2-split)",
        "ESP: Monitor logs (COM6)",
        "ESP: Unity tests (flash COM4 + logs COM6)",
        "ESP: Production pipeline HIL (COM4 + COM6)",
    }
    assert expected <= labels

    for task in tasks:
        dependencies = task.get("dependsOn", [])
        if isinstance(dependencies, str):
            dependencies = [dependencies]
        for dependency in dependencies:
            assert dependency in labels

    all_tests = next(task for task in tasks if task["label"] == "Tests: All (no flash)")
    assert all_tests["command"] == "powershell"
    assert any(str(arg).endswith("tools/run_suite.ps1") for arg in all_tests["args"])
    assert all_tests["args"][all_tests["args"].index("-Suite") + 1] == "All"
    assert "flash" not in json.dumps(all_tests["args"]).lower()
    assert "nrf54l15" in all_tests["detail"].lower()
    assert "ncs" in all_tests["detail"].lower()

    nrf_tests = next(task for task in tasks if task["label"] == "Tests: nRF54L15")
    assert nrf_tests["command"] == "python"
    assert any(str(arg).endswith("tools/run_local_verify.py") for arg in nrf_tests["args"])
    assert nrf_tests["args"][nrf_tests["args"].index("--scope") + 1] == "nrf"
    assert "pio.ps1" not in json.dumps(nrf_tests["args"]).lower()

    nrf_build = next(
        task for task in tasks if task["label"] == "Build: nRF54L15 production (NCS)"
    )
    assert any(str(arg).replace("\\", "/").endswith("nRF54L15/ncs.ps1") for arg in nrf_build["args"])
    assert nrf_build["args"][nrf_build["args"].index("-Action") + 1] == "build"

    nrf_flash = next(task for task in tasks if task["label"] == "nRF54L15: Flash firmware")
    assert nrf_flash["command"] == "powershell"
    assert any(str(arg).replace("\\", "/").endswith("nRF54L15/ncs.ps1") for arg in nrf_flash["args"])
    assert nrf_flash["args"][nrf_flash["args"].index("-Action") + 1] == "flash"
    assert "pio.ps1" not in json.dumps(nrf_flash["args"]).lower()

    forced = next(task for task in tasks if task["label"] == "nRF54L15: Rebuild + Flash firmware")
    assert "-ForceRebuild" not in nrf_flash["args"]
    assert forced["args"] == [*nrf_flash["args"], "-ForceRebuild"]
    assert forced["command"] == nrf_flash["command"]
    assert not any(task.get("dependsOn") for task in (forced, nrf_flash))

    nrf_monitor = next(task for task in tasks if task["label"] == "nRF54L15: Monitor logs")
    assert nrf_monitor["args"][nrf_monitor["args"].index("-Action") + 1] == "monitor"
    assert "${input:nrfMonitorPort}" in nrf_monitor["args"]

    compatibility = next(
        task for task in tasks if task["label"] == "nRF54L15: PlatformIO compatibility build"
    )
    assert "pio.ps1" in json.dumps(compatibility["args"])
    assert "not the production firmware" in compatibility["detail"].lower()

    native_tests = next(
        task for task in tasks if task["label"] == "nRF54L15: PlatformIO native software tests"
    )
    assert native_tests["command"] == "powershell"
    assert any(str(arg).replace("\\", "/").endswith("nRF54L15/pio.ps1") for arg in native_tests["args"])
    assert native_tests["args"][native_tests["args"].index("-Action") + 1] == "test"
    assert "without uploading" in native_tests["detail"].lower()

    web_tests = next(task for task in tasks if task["label"] == "Tests: Web")
    assert web_tests["command"] == "powershell"
    assert any(str(arg).endswith("tools/run_suite.ps1") for arg in web_tests["args"])
    assert web_tests["args"][web_tests["args"].index("-Suite") + 1] == "Web"

    unity_tasks = {
        "Build: ESP Unity",
        "ESP: Flash Unity app (COM4)",
        "ESP: Monitor Unity logs (COM6)",
        "ESP: Unity tests (flash COM4 + logs COM6)",
    }
    for task in tasks:
        if task["label"] in unity_tasks:
            assert "tests/target/test_app" in task["args"] or any(
                "tests/target/test_app" in str(arg) for arg in task["args"]
            )

    build_split = next(task for task in tasks if task["label"] == "Build: ESP production (pb2-split)")
    production_flash = next(task for task in tasks if task["label"] == "ESP32-S3: Flash production")
    for task, action in ((build_split, "build"), (production_flash, "flash")):
        args = task["args"]
        assert task["command"] == "powershell"
        assert args[args.index("-File") + 1].endswith("tools/run_idf.ps1")
        assert args[args.index("-Action") + 1] == action
        assert args[args.index("-Profile") + 1] == "pb2-split"
        assert "-BuildDir" not in args
    flash_args = production_flash["args"]
    assert flash_args[flash_args.index("-HardwareRevision") + 1] == "pb2-split"
    assert flash_args[flash_args.index("-Port") + 1] == "auto"
    assert not any("${input:" in arg for arg in flash_args)
    forced_esp = next(task for task in tasks if task["label"] == "ESP32-S3: Rebuild + Flash production")
    assert "-AutoBuild" in flash_args and "-ForceRebuild" not in flash_args
    assert forced_esp["args"] == [*flash_args, "-ForceRebuild"]
    assert not any(task.get("dependsOn") for task in (forced_esp, production_flash))
    assert production_flash["label"] not in all_tests.get("dependsOn", [])
    wrapper = (REPO_ROOT / "tools" / "run_idf.ps1").read_text(encoding="utf-8")
    flash_branch = wrapper[wrapper.index('        "flash" {'):]
    assert flash_branch.index('"verify-flash", "--profile", $Profile') < flash_branch.index("& $checkPortsPath")
    assert flash_branch.index('"verify-flash"') < flash_branch.index("resolve_esp32_flash_port.ps1") < flash_branch.index("& $checkPortsPath")
    assert flash_branch.index("& $checkPortsPath") < flash_branch.index('"write_flash", "@flash_args"')

    monitor = next(task for task in tasks if task["label"] == "ESP: Monitor logs (COM6)")
    assert "COM6" in monitor["args"]
    assert monitor["isBackground"] is True
    assert monitor["dependsOn"] == ["ESP: Check COM6"]

    pipeline_hil = next(
        task for task in tasks
        if task["label"] == "ESP: Production pipeline HIL (COM4 + COM6)"
    )
    assert pipeline_hil["command"] == "powershell"
    assert any(str(arg).endswith("tools/run_pipeline_hil.ps1") for arg in pipeline_hil["args"])
    assert "COM4" in pipeline_hil["args"]
    assert "COM6" in pipeline_hil["args"]
    assert "-RequireFullPipeline" in pipeline_hil["args"]
    assert "${input:pipelineBaseUrl}" in pipeline_hil["args"]
    assert "${input:pipelineObjectId}" in pipeline_hil["args"]
    assert pipeline_hil["dependsOn"] == ["Build: ESP production"]
    assert "ESP: Production pipeline HIL (COM4 + COM6)" not in all_tests.get("dependsOn", [])

    inputs = {entry["id"]: entry for entry in document["inputs"]}
    assert inputs["pipelineBaseUrl"]["type"] == "promptString"
    assert inputs["pipelineObjectId"]["type"] == "promptString"
    assert inputs["nrfMonitorPort"]["type"] == "promptString"
    assert "esp32FlashPort" not in inputs

def test_flash_auto_port_uses_only_a_unique_live_programmer():
    import shutil
    import subprocess

    import pytest

    shell = shutil.which("powershell") or shutil.which("pwsh")
    if not shell:
        pytest.skip("Windows task requires PowerShell")
    # Mock enumeration only. Do not invoke the flasher or open a COM port.
    script = r"""
$ErrorActionPreference = "Stop"
function Get-PnpDevice([string]$Class, [switch]$PresentOnly) {
    if ($Class -ne "Ports" -or !$PresentOnly) { throw "Expected live serial devices" }
    $devices
}
function Device($port, $id, $status="OK") {
    [pscustomobject]@{ FriendlyName="USB ($port)"; InstanceId="USB\$id\ABC"; Status=$status }
}
$selector = "./tools/resolve_esp32_flash_port.ps1"
$devices = @(
    Device COM6 'VID_1A86&PID_7523'
    Device COM12 'VID_1D6B&PID_0104&MI_02'
    Device COM4 'VID_2886&PID_0066'
    Device COM8 'VID_1A86&PID_55D3' 'Unknown'
)
try { & $selector; throw "Accepted wrong adapter" }
catch { if ($_.Exception.Message -notlike "*not found*") { throw } }
$devices += Device COM17 'VID_1A86&PID_55D3'
if ((& $selector) -ne "COM17") { throw "Incorrect port after renumbering" }
$devices += Device COM8 'VID_1A86&PID_55D3'
try { & $selector; throw "Accepted ambiguous ports" }
catch { if ($_.Exception.Message -notlike "Multiple CH343*") { throw } }
Write-Output "All selection cases passed"
"""
    subprocess.run([shell, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                    "-Command", script], cwd=REPO_ROOT, check=True, timeout=15)

def test_esp_flash_steps_without_hardware(tmp_path):
    import shutil
    import subprocess
    import sys

    import pytest

    shell = shutil.which("powershell") or shutil.which("pwsh")
    if not shell:
        pytest.skip("Windows task requires PowerShell")
    wrapper = (REPO_ROOT / "tools/run_idf.ps1").read_text(encoding="utf-8")
    # Execute only the routing logic. Never load the build or serial branches.
    routing = wrapper[wrapper.index("        $steps = @($Action)"):wrapper.index("        switch ($steps)")]
    helper = tmp_path / "check.py"
    helper.write_text(
        "import sys\n"
        "assert sys.argv[1:] == ['verify-flash', '--profile', 'pb2-split', '--check-inputs']\n"
        "sys.exit(int(open('status').read()))\n"
    )
    script = tmp_path / "route.ps1"
    script.write_text("""
param($pythonPath, [switch]$ForceRebuild)
$ErrorActionPreference = "Stop"
$AutoBuild = $true
$Profile = $HardwareRevision = "pb2-split"
$Action = "flash"
$resolveArgs = @("check.py", "resolve", "--profile", $Profile)
""" + routing + 'Write-Output ($steps -join ",")')
    for status, force, expected in [(0, False, "flash"), (2, False, "build,flash"), (0, True, "build,flash")]:
        (tmp_path / "status").write_text(str(status))
        args = [shell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script), sys.executable]
        result = subprocess.run(args + (["-ForceRebuild"] if force else []), cwd=tmp_path,
                                capture_output=True, text=True, check=True)
        assert result.stdout.strip().splitlines()[-1] == expected
