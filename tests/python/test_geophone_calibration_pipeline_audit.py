from pathlib import Path
import subprocess
import sys

REPO_ROOT = Path(__file__).resolve().parents[2]


def _run_host_target(manifest: str, target: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            sys.executable,
            "tools/run_host_tests.py",
            "--manifest",
            manifest,
            "--only",
            target,
        ],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
        check=False,
    )


def test_d2a_app_shutdown_calls_workflow_service_shutdown_before_local_bus_deinit():
    result = _run_host_target(
        "tests/host/manifest.d/geophone-calibration-audit.json",
        "app_shutdown_workflow_audit",
    )
    assert result.returncode == 0, result.stdout + result.stderr


def test_d8b_web_control_calibrate_heights_guards_active_workflow_calibration():
    result = _run_host_target(
        "tests/host/manifest.d/coverage-wf1.json",
        "workflow_control_http",
    )
    assert result.returncode == 0, result.stdout + result.stderr
