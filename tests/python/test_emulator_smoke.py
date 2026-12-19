"""Unit tests for ESP-EMU smoke evaluators and pure helpers."""

from __future__ import annotations

import ast
import importlib.util
import json
import re
import shlex
import subprocess
from pathlib import Path

import pytest


REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "tools" / "run_emulator_smoke.py"
FIXTURES = REPO_ROOT / "tests" / "python" / "fixtures" / "emulator"
SPEC = importlib.util.spec_from_file_location("run_emulator_smoke", TOOL_PATH)
assert SPEC is not None and SPEC.loader is not None
smoke = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(smoke)


def read_log(name: str) -> str:
    return (FIXTURES / name).read_text(encoding="utf-8")


def read_json(name: str) -> dict:
    return json.loads((FIXTURES / name).read_text(encoding="utf-8"))


def test_evaluate_s1_accepts_boot_markers_and_sixty_second_run():
    ok, reasons = smoke.evaluate_s1(read_log("s1_boot_ok.log"), {"duration_seconds": 60.1})
    assert ok, reasons


_S1_PRESSURE_MARKERS = (
    "TEST_STARTUP_HEAP: pressure_ready free_internal=5455 largest_internal=3584 free_psram=100000",
    "TEST_STARTUP_HEAP: control_rejected free_internal=5455 largest_internal=3584 free_psram=100000",
    "TEST_STARTUP_HEAP service=topology result=ESP_OK",
    "TEST_STARTUP_HEAP service=estop result=ESP_OK",
    "TEST_STARTUP_HEAP service=pod_bridge result=ESP_OK",
    "TEST_STARTUP_HEAP: release free_internal=20000 largest_internal=8192 free_psram=100000",
)


def _s1_base_log() -> str:
    return "\n".join(line for line in read_log("s1_boot_ok.log").splitlines()
                     if "TEST_STARTUP_HEAP" not in line)


@pytest.mark.parametrize("warning", [
    "nRF topology service unavailable: ESP_ERR_NO_MEM",
    "nRF emergency-stop monitor unavailable: ESP_ERR_NO_MEM",
    "Pod status bridge unavailable: ESP_ERR_NO_MEM",
])
def test_evaluate_s1_rejects_service_no_mem(warning: str):
    log = _s1_base_log() + "\n" + "\n".join(_S1_PRESSURE_MARKERS) + "\n" + warning
    ok, reasons = smoke.evaluate_s1(log, {"duration_seconds": 60.1})
    assert not ok
    assert any(warning in reason for reason in reasons)


@pytest.mark.parametrize("missing", _S1_PRESSURE_MARKERS)
def test_evaluate_s1_rejects_missing_pressure_or_service_marker(missing: str):
    markers = (marker for marker in _S1_PRESSURE_MARKERS if marker != missing)
    log = _s1_base_log() + "\n" + "\n".join(markers)
    ok, reasons = smoke.evaluate_s1(log, {"duration_seconds": 60.1})
    assert not ok
    assert reasons


@pytest.mark.parametrize("index,old,new", [
    (0, "free_internal=5455", "free_internal=4095"),
    (0, "free_internal=5455", "free_internal=6145"),
    (0, "largest_internal=3584", "largest_internal=3585"),
    (0, "free_internal=5455", "free_internal=nan"),
    (1, "free_internal=5455", "free_internal=4095"),
    (1, "largest_internal=3584", "largest_internal=3585"),
])
def test_evaluate_s1_rejects_invalid_pressure_metrics(index: int, old: str, new: str):
    markers = list(_S1_PRESSURE_MARKERS)
    markers[index] = markers[index].replace(old, new)
    ok, reasons = smoke.evaluate_s1(_s1_base_log() + "\n" + "\n".join(markers), {"duration_seconds": 60.1})
    assert not ok
    assert any("metrics" in reason for reason in reasons)


@pytest.mark.parametrize("markers", [
    (_S1_PRESSURE_MARKERS[0], _S1_PRESSURE_MARKERS[-1], *_S1_PRESSURE_MARKERS[1:-1]),
    (_S1_PRESSURE_MARKERS[1], _S1_PRESSURE_MARKERS[0], *_S1_PRESSURE_MARKERS[2:]),
    (*_S1_PRESSURE_MARKERS, "TEST_STARTUP_HEAP: FAIL pressure changed after control task"),
])
def test_evaluate_s1_rejects_early_release_wrong_order_and_hook_failure(markers: tuple[str, ...]):
    ok, reasons = smoke.evaluate_s1(_s1_base_log() + "\n" + "\n".join(markers), {"duration_seconds": 60.1})
    assert not ok
    assert reasons


def test_evaluate_s1_rejects_panic_and_short_runtime():
    ok, reasons = smoke.evaluate_s1(
        read_log("s1_boot_ok.log") + read_log("panic_excerpt.log"),
        {"duration_seconds": 59.9},
    )
    assert not ok
    assert any("panic/fatal marker" in reason for reason in reasons)
    assert any("at least 60s" in reason for reason in reasons)


def test_evaluate_s2_accepts_reset_ack_and_distinct_boot_ids():
    ok, reasons = smoke.evaluate_s2(
        read_log("s2_two_boots.log"), {"control": {"reset": "ok"}}
    )
    assert ok, reasons


@pytest.mark.parametrize("reset_reply", ["", "err"])
def test_evaluate_s2_rejects_empty_or_invalid_reset_ack(reset_reply: str):
    ok, reasons = smoke.evaluate_s2(
        read_log("s2_two_boots.log"), {"control": {"reset": reset_reply}}
    )
    assert not ok
    assert any("acknowledge reset" in reason for reason in reasons)


def test_evaluate_s2_rejects_single_boot_or_missing_reset_ack():
    ok, reasons = smoke.evaluate_s2(
        read_log("s2_one_boot.log"), {"control_reply": "timeout"}
    )
    assert not ok
    assert any("two Hardware bring-up" in reason for reason in reasons)
    assert any("two RESET_REASON" in reason for reason in reasons)
    assert any("acknowledge reset" in reason for reason in reasons)


def test_s2_control_client_builds_timeout_read_loop():
    script = smoke.build_scenario_script(
        "S2",
        "/mnt/e/repo",
        smoke.DEFAULT_EMU,
        "/mnt/e/image.bin",
        "/mnt/e/app.elf",
        "/mnt/e/out/s2.log",
        "/mnt/e/out",
    )
    inline_python = script.split("python3 - <<'PY'\n", 1)[1].split("\nPY\n", 1)[0]
    tree = ast.parse(inline_python)

    calls = [node for node in ast.walk(tree) if isinstance(node, ast.Call)]
    assert any(
        isinstance(call.func, ast.Attribute)
        and call.func.attr == "settimeout"
        and call.args
        and isinstance(call.args[0], ast.Constant)
        and call.args[0].value == 5
        for call in calls
    )
    read_loops = [node for node in ast.walk(tree) if isinstance(node, ast.While)]
    assert any(
        any(
            isinstance(child, ast.Call)
            and isinstance(child.func, ast.Attribute)
            and child.func.attr == "recv"
            for child in ast.walk(loop)
        )
        for loop in read_loops
    )
    assert any(
        isinstance(handler, ast.ExceptHandler)
        and isinstance(handler.type, ast.Attribute)
        and handler.type.attr == "timeout"
        for handler in ast.walk(tree)
    )


def test_evaluate_s3_accepts_four_megabyte_psram_boot():
    ok, reasons = smoke.evaluate_s3(read_log("s3_psram_4m.log"))
    assert ok, reasons


def test_evaluate_s3_rejects_missing_psram_marker():
    ok, reasons = smoke.evaluate_s3(read_log("s3_missing_psram.log"))
    assert not ok
    assert any("4096 KB" in reason for reason in reasons)


def test_evaluate_s4_accepts_setup_redirects_and_http_status_404():
    ok, reasons = smoke.evaluate_s4(
        read_log("s4_http_boot.log"), {"http": read_json("http_redirects_ok.json")}
    )
    assert ok, reasons


def test_evaluate_s4_rejects_http_200_instead_of_redirect():
    ok, reasons = smoke.evaluate_s4(
        read_log("s4_http_boot.log"), {"http": read_json("http_redirects_200.json")}
    )
    assert not ok
    assert any("GET /setup returned 200" in reason for reason in reasons)


def test_merge_flash_image_uses_offsets_and_ff_padding():
    image = smoke.merge_flash_image(b"BOOT", b"PART", b"APP")

    assert len(image) == 16 * 1024 * 1024
    assert image[:4] == b"BOOT"
    assert image[0x8000:0x8004] == b"PART"
    assert image[0x10000:0x10003] == b"APP"
    assert image[4:0x8000] == b"\xff" * (0x8000 - 4)
    assert image[0x8004:0x10000] == b"\xff" * (0x10000 - 0x8004)
    assert image[-1:] == b"\xff"


def test_merge_flash_image_rejects_segment_overflow():
    with pytest.raises(ValueError, match="exceeds"):
        smoke.merge_flash_image(b"", b"", b"X" * 0x21, flash_size=0x10020)


def test_wsl_path_conversion_keeps_space_inside_mounted_path():
    assert (
        smoke.to_wsl_path(
            r"E:\Beetroot Academy\Embedded\esp32_geophone_source_locator\out dir\boot.log"
        )
        == "/mnt/e/Beetroot Academy/Embedded/esp32_geophone_source_locator/out dir/boot.log"
    )


def test_wsl_path_conversion_handles_other_drive_letters_and_spaces():
    assert (
        smoke.to_wsl_path(r"C:\Program Files\ESP Tools\runner.sh")
        == "/mnt/c/Program Files/ESP Tools/runner.sh"
    )


def test_shell_command_quotes_paths_and_round_trips_argv():
    argv = [
        smoke.DEFAULT_EMU,
        "--firmware",
        "/mnt/e/Beetroot Academy/Embedded/merged image.bin",
        "--elf",
        "/mnt/e/Beetroot Academy/Embedded/app.elf",
    ]
    quoted = smoke.shell_join(argv)
    assert shlex.split(quoted) == argv
    assert "'" in quoted

    script = smoke.build_scenario_script(
        "S1",
        "/mnt/e/Beetroot Academy/Embedded/repo",
        smoke.DEFAULT_EMU,
        "/mnt/e/Beetroot Academy/Embedded/merged image.bin",
        "/mnt/e/Beetroot Academy/Embedded/app.elf",
        "/mnt/e/Beetroot Academy/Embedded/out dir/s1.log",
        "/mnt/e/Beetroot Academy/Embedded/out dir",
    )
    assert "cd -- '/mnt/e/Beetroot Academy/Embedded/repo'" in script
    assert "'/mnt/e/Beetroot Academy/Embedded/merged image.bin'" in script
    assert "set -u\n" in script
    assert "\r\n" not in script
    assert "pkill" not in script


def test_wsl_argv_passes_script_path_as_one_argument():
    script_path = "/mnt/e/Beetroot Academy/Embedded/emu smoke/s1.sh"
    assert smoke.build_wsl_argv(script_path) == [
        "wsl.exe",
        "-d",
        "Ubuntu",
        "-u",
        "root",
        "--",
        "bash",
        script_path,
    ]


def test_all_scenario_scripts_use_lf_line_endings():
    paths = (
        "/mnt/e/repo",
        smoke.DEFAULT_EMU,
        "/mnt/e/out/merged image.bin",
        "/mnt/e/out/app.elf",
        "/mnt/e/out/smoke.log",
        "/mnt/e/out",
    )
    for scenario in ("S1", "S2", "S3", "S4"):
        script = smoke.build_scenario_script(scenario, *paths)
        assert "\r\n" not in script
        assert script.endswith("\n")
        if scenario in ("S2", "S4"):
            assert " &\nEP=$!\n" in script


@pytest.mark.parametrize("scenario", ["S1", "S10"])
def test_offline_boot_and_recording_use_explicit_user_network(scenario):
    argv, _, _ = smoke.build_emulator_argv(scenario, smoke.DEFAULT_EMU, "image.bin", "app.elf")
    assert argv[argv.index("--net") + 1] == "user"
    assert "--skip-rom" not in argv and "--skip-bootloader" not in argv


@pytest.mark.parametrize("output", ["WSL partial output", b"WSL partial output"])
def test_outer_timeout_preserves_partial_runner_output(tmp_path, monkeypatch, output):
    monkeypatch.setattr(smoke, "to_wsl_path", lambda path: str(path))

    def timeout(*args, **kwargs):
        (tmp_path / "s1.log").write_text("[INFO] Starting emulation\n", encoding="utf-8")
        raise subprocess.TimeoutExpired(args[0], kwargs["timeout"], output=output, stderr=output)

    monkeypatch.setattr(smoke.subprocess, "run", timeout)
    log, evidence = smoke._run_scenario(
        "S1", emu=smoke.DEFAULT_EMU, image=tmp_path / "image.bin",
        elf=tmp_path / "app.elf", out_dir=tmp_path,
    )
    assert "Starting emulation" in log
    assert evidence["runner_stage"] == "windows-wsl-timeout"
    assert evidence["wsl_stdout"] == evidence["wsl_stderr"] == "WSL partial output"
    assert evidence["first_guest_uart_wall_seconds"] is None
    assert not smoke.evaluate_s1(log, evidence)[0]


def test_scenario_argv_includes_measured_flags():
    argv, timeout, outer_timeout = smoke.build_emulator_argv(
        "S4", smoke.DEFAULT_EMU, "/mnt/e/image.bin", "/mnt/e/app.elf"
    )
    assert timeout == 100
    assert outer_timeout > timeout
    assert argv[argv.index("--wifi-fw-ap-password") + 1] == "GEOLOCATOR"
    assert argv[argv.index("--net") + 1] == "user,hostfwd=tcp::18080-:80"
    assert smoke.build_wsl_argv("true")[:6] == [
        "wsl.exe",
        "-d",
        "Ubuntu",
        "-u",
        "root",
        "--",
    ]


def onb_extra(name: str) -> dict:
    return {"onb": read_json(name)}


@pytest.mark.parametrize(
    ("result", "expected"),
    [
        ({"status": None, "error": "ConnectionResetError: connection reset by peer"}, True),
        ({"status": None, "error": "ConnectionRefusedError: connection refused"}, True),
        (
            {
                "status": None,
                "error": "RemoteDisconnected: Remote end closed connection without response",
            },
            True,
        ),
        ({"status": None, "error": "TimeoutError: timed out"}, False),
        ({"status": None, "error": "unexpected TLS protocol error"}, False),
        (
            read_json("onb_s7_port80_setup.json")["port80_after_reset"],
            False,
        ),
        ({"status": 200, "body": "", "location": ""}, False),
    ],
)
def test_port80_is_not_setup_classifies_no_listener_and_setup_results(
    result: dict, expected: bool
):
    assert smoke._port80_is_not_setup(result) is expected


def test_scenario_selection_includes_s5_through_s8_and_all():
    assert smoke.parse_scenarios("S5,S6,S7,S8") == ["S5", "S6", "S7", "S8"]
    assert smoke.parse_scenarios("all") == list(smoke.SCENARIOS)
    assert smoke.parse_scenarios("S9") == ["S9"]


def test_evaluate_s5_accepts_measured_onboarding_status_and_control():
    ok, reasons = smoke.evaluate_s5(
        read_log("onb_measured.log"), onb_extra("onb_s5_ok.json")
    )
    assert ok, reasons


def test_evaluate_s5_rejects_unacknowledged_wifi_setup_and_status_000():
    ok, reasons = smoke.evaluate_s5(
        read_log("onb_measured.log"), onb_extra("onb_s5_fail.json")
    )
    assert not ok
    assert any("returned '403'" in reason for reason in reasons)
    assert any("returned '000'" in reason for reason in reasons)


def _expected_trace_cores(fixture: str = "trace_onb_ok.json") -> dict[str, int]:
    config = (REPO_ROOT / "components" / "app_config" / "include" / "app_task_config.h").read_text(encoding="utf-8")
    events = read_json(fixture)
    observed = {event.get("name") for event in events if event.get("ph") == "X"}
    return smoke.expected_trace_task_cores(config, observed)


def test_task_core_map_resolves_policy_macros_and_trace_name_truncation():
    expected = _expected_trace_cores()
    config = (REPO_ROOT / "components" / "app_config" / "include" / "app_task_config.h").read_text(encoding="utf-8")
    assert smoke.trace_task_name("runtime_observability") == "runtime_observa"
    assert smoke.trace_task_name("localization_job") == "localization_jo"
    assert expected["seismic_test"] == 1
    assert expected["httpd"] == 1
    assert expected["wifi"] == 0
    assert expected["workflow_poll"] == 0
    assert expected["nrf_topology"] == 0
    assert expected["runtime_observa"] == 0
    assert expected["ina3221"] == 0
    assert expected["localization_jo"] == 1
    assert "localization_jo" not in smoke.expected_trace_task_cores(config)


def test_evaluate_s6_accepts_measured_trace_excerpt():
    ok, reasons = smoke.evaluate_s6(
        read_log("onb_measured.log"),
        {
            "_trace_events": read_json("trace_onb_ok.json"),
            "expected_task_cores": _expected_trace_cores(),
        },
    )
    assert ok, reasons


def test_evaluate_s6_rejects_httpd_wrong_core_and_missing_task():
    expected = _expected_trace_cores()
    wrong_ok, wrong_reasons = smoke.evaluate_s6(
        read_log("onb_measured.log"),
        {
            "_trace_events": read_json("trace_httpd_wrong_core.json"),
            "expected_task_cores": expected,
        },
    )
    assert not wrong_ok
    assert any("task httpd" in reason and "wrong core" in reason for reason in wrong_reasons)

    missing_ok, missing_reasons = smoke.evaluate_s6(
        read_log("onb_measured.log"),
        {
            "_trace_events": read_json("trace_missing_task.json"),
            "expected_task_cores": expected,
        },
    )
    assert not missing_ok
    assert any("ina3221 never appeared" in reason for reason in missing_reasons)


def test_evaluate_s7_accepts_saved_sta_boot_and_port80_shutdown():
    ok, reasons = smoke.evaluate_s7(
        read_log("onb_reset_ok.log"), onb_extra("onb_s7_ok.json")
    )
    assert ok, reasons


def test_evaluate_s7_accepts_port80_connection_reset_but_rejects_timeout():
    reset_extra = onb_extra("onb_s7_ok.json")
    reset_extra["onb"]["port80_after_reset"] = {
        "status": None,
        "error": "ConnectionResetError: [Errno 104] Connection reset by peer",
    }
    reset_ok, reset_reasons = smoke.evaluate_s7(
        read_log("onb_reset_ok.log"), reset_extra
    )
    assert reset_ok, reset_reasons

    timeout_extra = onb_extra("onb_s7_ok.json")
    timeout_extra["onb"]["port80_after_reset"] = {
        "status": None,
        "error": "TimeoutError: timed out",
    }
    timeout_ok, timeout_reasons = smoke.evaluate_s7(
        read_log("onb_reset_ok.log"), timeout_extra
    )
    assert not timeout_ok
    assert any("port 80 served /setup" in reason for reason in timeout_reasons)


def test_evaluate_s7_rejects_setup_ap_after_reset_and_same_boot_id():
    extra = onb_extra("onb_s7_ok.json")
    setup_ok, setup_reasons = smoke.evaluate_s7(
        read_log("onb_reset_setup_ap.log"), extra
    )
    assert not setup_ok
    assert any("Setup AP started again" in reason for reason in setup_reasons)

    same_boot_ok, same_boot_reasons = smoke.evaluate_s7(
        read_log("onb_reset_same_boot.log"), extra
    )
    assert not same_boot_ok
    assert any("boot_id" in reason for reason in same_boot_reasons)

    port80_extra = onb_extra("onb_s7_port80_setup.json")
    port80_ok, port80_reasons = smoke.evaluate_s7(
        read_log("onb_reset_ok.log"), port80_extra
    )
    assert not port80_ok
    assert any("port 80 served /setup" in reason for reason in port80_reasons)


def test_evaluate_s8_accepts_stable_120_second_post_reset_log():
    ok, reasons = smoke.evaluate_s8(read_log("onb_reset_ok.log"))
    assert ok, reasons


def test_evaluate_s8_rejects_watchdog_marker():
    ok, reasons = smoke.evaluate_s8(read_log("onb_watchdog.log"))
    assert not ok
    assert any("watchdog/stability marker" in reason for reason in reasons)


def test_onb_script_uses_quoted_repo_path_lf_and_timed_control_client():
    argv, timeout, outer_timeout = smoke.build_onb_emulator_argv(
        smoke.DEFAULT_EMU,
        "/mnt/e/out/merged image.bin",
        "/mnt/e/out/app.elf",
        "/mnt/e/out/onb/trace.json",
    )
    assert timeout == 240
    assert outer_timeout > timeout
    assert argv[argv.index("--wifi-fw-ap-password") + 1] == "GEOLOCATOR"
    assert argv[argv.index("--net") + 1] == "user,hostfwd=tcp::18080-:80,hostfwd=tcp::18443-:443"
    assert argv[argv.index("--control-tcp") + 1] == "127.0.0.1:5556"
    assert argv[argv.index("--trace") + 1] == "/mnt/e/out/onb/trace.json"
    script = smoke.build_onb_script(
        "/mnt/e/Beetroot Academy/Embedded/repo",
        smoke.DEFAULT_EMU,
        "/mnt/e/out/merged image.bin",
        "/mnt/e/out/app.elf",
        "/mnt/e/out/onb/emu.log",
        "/mnt/e/out/onb/trace.json",
        "/mnt/e/out/onb",
    )
    assert "\r\n" not in script
    assert script.endswith("\n")
    assert "cd -- '/mnt/e/Beetroot Academy/Embedded/repo'" in script
    assert "'user,hostfwd=tcp::18080-:80,hostfwd=tcp::18443-:443'" in script
    assert "--timeout 240s" in script
    assert "control.settimeout(5)" in script
    assert "wsl.exe" not in script


def test_evaluate_s9_accepts_interrupt_watchdog_panic_and_recovery():
    ok, reasons = smoke.evaluate_s9(read_log("s9_wdt_recovery_ok.log"), {"wsl_returncode": 0})
    assert ok, reasons


@pytest.mark.parametrize(
    ("fixture", "expected_reason"),
    [
        ("s9_no_panic.log", "exactly one panic"),
        ("s9_reboot_loop.log", "exactly one interrupt-WDT trigger"),
        ("s9_second_boot_poweron.log", "expected INT_WDT or PANIC"),
        ("s9_no_recovery.log", "Hardware bring-up completed"),
        ("s9_missing_skipped.log", "missing TEST_WDT: skipped"),
        ("s9_skipped_before_panic.log", "appeared before the interrupt-WDT panic"),
        ("s9_skipped_poweron.log", "reported POWERON"),
    ],
)
def test_evaluate_s9_rejects_incomplete_or_invalid_watchdog_recovery(
    fixture: str, expected_reason: str
):
    ok, reasons = smoke.evaluate_s9(read_log(fixture))
    assert not ok
    assert any(expected_reason in reason for reason in reasons)


def test_s9_emulator_argv_runs_100_seconds_with_firmware_panic_handler():
    argv, timeout, outer_timeout = smoke.build_emulator_argv(
        "S9", smoke.DEFAULT_EMU, "/mnt/e/wdt.bin", "/mnt/e/wdt.elf"
    )
    assert timeout == 100
    assert outer_timeout > timeout
    assert argv[argv.index("--firmware") + 1] == "/mnt/e/wdt.bin"
    assert argv[argv.index("--elf") + 1] == "/mnt/e/wdt.elf"
    assert "--no-panic-intercept" in argv
    s1_argv, _, _ = smoke.build_emulator_argv(
        "S1", smoke.DEFAULT_EMU, "/mnt/e/normal.bin", "/mnt/e/normal.elf"
    )
    assert "--no-panic-intercept" not in s1_argv


def test_evaluate_s9_rejects_panic_after_recovery_bringup():
    log_text = read_log("s9_wdt_recovery_ok.log") + (
        "Guru Meditation Error: Core 0 panic'ed (after recovery).\n"
    )
    ok, reasons = smoke.evaluate_s9(log_text)
    assert not ok
    assert any("after recovery bring-up" in reason for reason in reasons)


def test_all_marks_s9_not_run_when_watchdog_image_is_missing(tmp_path, monkeypatch, capsys):
    normal_image = tmp_path / "normal.bin"
    normal_elf = tmp_path / "normal.elf"
    normal_image.touch()
    normal_elf.touch()
    output_dir = tmp_path / "out"
    monkeypatch.setattr(smoke, "SCENARIOS", ("S1",))
    monkeypatch.setitem(smoke.EVALUATORS, "S1", lambda _log, _extra: (True, []))
    monkeypatch.setattr(smoke, "_run_scenario", lambda *_args, **_kwargs: ("", {}))

    return_code = smoke.main(
        [
            "--scenario",
            "all",
            "--image",
            str(normal_image),
            "--elf",
            str(normal_elf),
            "--wdt-image",
            str(tmp_path / "missing-wdt.bin"),
            "--wdt-elf",
            str(tmp_path / "missing-wdt.elf"),
            "--out-dir",
            str(output_dir),
        ]
    )

    report = json.loads((output_dir / "report.json").read_text(encoding="utf-8"))
    assert return_code == 0
    assert "S9: NOT RUN (image missing)" in capsys.readouterr().out
    assert report["scenarios"]["S9"]["result"] == "NOT RUN"
    assert "image missing" in report["scenarios"]["S9"]["reasons"][0]


def test_all_runs_s9_with_its_own_watchdog_image_and_elf(tmp_path, monkeypatch):
    normal_image = tmp_path / "normal.bin"
    normal_elf = tmp_path / "normal.elf"
    wdt_image = tmp_path / "wdt.bin"
    wdt_elf = tmp_path / "wdt.elf"
    for path in (normal_image, normal_elf, wdt_image, wdt_elf):
        path.touch()
    calls = []
    monkeypatch.setattr(smoke, "SCENARIOS", ("S1",))
    monkeypatch.setitem(smoke.EVALUATORS, "S1", lambda _log, _extra: (True, []))

    def fake_run(scenario, *, emu, image, elf, out_dir):
        calls.append((scenario, image, elf))
        if scenario == "S9":
            return read_log("s9_wdt_recovery_ok.log"), {"wsl_returncode": 0}
        return "", {}

    monkeypatch.setattr(smoke, "_run_scenario", fake_run)
    return_code = smoke.main(
        [
            "--scenario",
            "all",
            "--image",
            str(normal_image),
            "--elf",
            str(normal_elf),
            "--wdt-image",
            str(wdt_image),
            "--wdt-elf",
            str(wdt_elf),
            "--out-dir",
            str(tmp_path / "out"),
        ]
    )

    assert return_code == 0
    assert [call[0] for call in calls] == ["S1", "S9"]
    assert calls[1][1:] == (wdt_image.resolve(), wdt_elf.resolve())


def test_explicit_s9_fails_clearly_when_watchdog_image_is_missing(tmp_path, capsys):
    output_dir = tmp_path / "out"
    return_code = smoke.main(
        [
            "--scenario",
            "S9",
            "--wdt-image",
            str(tmp_path / "missing-wdt.bin"),
            "--wdt-elf",
            str(tmp_path / "missing-wdt.elf"),
            "--out-dir",
            str(output_dir),
        ]
    )

    report = json.loads((output_dir / "report.json").read_text(encoding="utf-8"))
    output = capsys.readouterr().out
    assert return_code == 1
    assert "watchdog image missing" in output
    assert report["scenarios"]["S9"]["result"] == "FAIL"
    assert any("watchdog image missing" in reason for reason in report["scenarios"]["S9"]["reasons"])


def test_build_wdt_image_uses_emulator_wdt_profile(tmp_path, monkeypatch):
    wdt_elf = tmp_path / "wdt.elf"
    wdt_elf.touch()
    wdt_image = tmp_path / "merged-wdt.bin"
    build_calls = []
    monkeypatch.setattr(smoke, "REPO_ROOT", tmp_path)

    def fake_build(build_dir, image_path):
        build_calls.append((build_dir, image_path))
        image_path.touch()

    monkeypatch.setattr(smoke, "build_merged_image", fake_build)
    monkeypatch.setattr(
        smoke,
        "_run_scenario",
        lambda *_args, **_kwargs: (read_log("s9_wdt_recovery_ok.log"), {"wsl_returncode": 0}),
    )
    return_code = smoke.main(
        [
            "--scenario",
            "S9",
            "--build-wdt-image",
            "--wdt-image",
            str(wdt_image),
            "--wdt-elf",
            str(wdt_elf),
            "--out-dir",
            str(tmp_path / "out"),
        ]
    )

    assert return_code == 0
    assert build_calls == [(tmp_path / smoke.DEFAULT_WDT_BUILD_DIR, wdt_image.resolve())]


# ---- S10: real START -> record -> STOP on the flash FAT stand-in (docs/firmware-test-plan.md) ----

def test_evaluate_s10_accepts_a_clean_recording():
    ok, reasons = smoke.evaluate_s10(read_log("s10_recording_ok.log"))
    assert ok, reasons


@pytest.mark.parametrize("mutation, expected", [
    # A task overflowing its stack is a panic in the emulator; the evaluator must name it.
    (lambda log: log + "\n[WARN  machine] Firmware abort on hart0: '***ERROR*** A stack overflow in task seismic_recorde has been detected.'",
     "stack overflow"),
    (lambda log: log.replace("recording samples=5000 dropped=0", "recording samples=5000 dropped=7"), "dropped 7 frames"),
    (lambda log: log.replace("recording samples=5000 dropped=0", "recording samples=40 dropped=0"), "recorded only 40 samples"),
    (lambda log: re.sub(r"(stopped state=REVIEW samples=\d+ dropped=)0", r"\g<1>3", log), "dropped 3 frames by STOP"),
    (lambda log: re.sub(r"(stage=after-recorder-start free=)\d+( margin=1024)", r"\g<1>532\g<2>", log),
     "below its safety margin"),
    (lambda log: log + "\nW (24000) RUNTIME_OBSERVABILITY: RUNTIME_TASK_LOW_STACK name=seismic_recorde stack_free=372",
     "ran low on stack while recording"),
    (lambda log: log.replace("TEST_RECORDING: DONE", "TEST_RECORDING: FAIL stage=stop err=ESP_ERR_TIMEOUT"), "recording scenario failed"),
    (lambda log: log + "\nE (13000) spi_master: setup_dma_priv_buffer: Failed to allocate priv RX buffer (need 1536, largest DMA block 960, DMA free 2323)",
     "no DMA bounce buffer"),
    (lambda log: log.replace("sd dma bounce failures=0", "sd dma bounce failures=4"), "4 SD transfers found no DMA bounce buffer"),
    (lambda log: log.replace("applied=1", "applied=0"), "DMA budget could not be applied"),
    (lambda log: "\n".join(l for l in log.splitlines() if "TEST_SOURCE_HOLE" not in l), "hole repair was not exercised"),
    (lambda log: log.replace("repaired_samples=3", "repaired_samples=0"), "lost 3 conversions but the calculation repaired 0"),
    (lambda log: log + "\nW (24000) LOCALIZATION_CALCULATE: LOC_REJECT session_gap after 88 scanned frames: source_index expected=100 got=103 gap_flag=1 next_chunk_frames=64",
     "rejected the trace"),
    # The second recording at a rate chosen at run time (board log 2026-11-15 15:46).
    (lambda log: re.sub(r"second start in REVIEW result=\S+", "second start in REVIEW result=ESP_OK", log),
     "a finished recording in REVIEW accepted START"),
    (lambda log: re.sub(r"second set_rate=2000 result=ESP_OK now=2000", "second set_rate=2000 result=ESP_ERR_INVALID_STATE now=500", log),
     "the sample rate could not be changed at run time"),
    (lambda log: re.sub(r"second recording rate=2000", "second recording rate=500", log),
     "the second recording ran at 500 Hz, not at the chosen 2000 Hz"),
    (lambda log: re.sub(r"(second recording rate=2000 samples=)\d+", r"\g<1>1200", log), "kept only 1200 samples"),
    (lambda log: re.sub(r"(second recording rate=2000 samples=\d+ dropped=)\d+", r"\g<1>7", log),
     "the second recording dropped 7 frames"),
    (lambda log: log.replace("at 2000 Hz from source cursor", "at 500 Hz from source cursor"),
     "never started a session at 2000 Hz"),
    (lambda log: "\n".join(l for l in log.splitlines() if "TEST_RECORDING: second" not in l),
     "missing recording marker: TEST_RECORDING: second"),
    (lambda log: log.replace("TEST_RECORDING: psram ballast", "TEST_RECORDING: psram nothing"), "missing recording marker: TEST_RECORDING: psram ballast"),
    (lambda log: log + "\nE (23510) LOCALIZATION_CALCULATE: insufficient_memory: largest PSRAM block=3080192 bytes; need a 500-frame window",
     "found no memory for its window"),
    # The calculation of the recorded session (the user's "0/1 methods solved" fails before any method runs).
    (lambda log: "\n".join(l for l in log.splitlines() if "LOC_PICKS" not in l), "no LOC_PICKS line"),
    (lambda log: log.replace("LOC_PICKS accepted=3 of 3", "LOC_PICKS accepted=2 of 3"), "only 2 of 3 channel picks were accepted"),
    (lambda log: log + "\nW (24000) LOCALIZATION_CALCULATE: LOC_REJECT session_gap at frame 1200 of 5000: timestamp_us prev=1 cur=2",
     "rejected the trace"),
    (lambda log: re.sub(r"pos_m=\([-\d.]+,[-\d.]+,[-\d.]+\)", "pos_m=(2.5,1.0,0.0)", log),
     "method(s) located the source within"),
    (lambda log: log.replace("calculation job=1 state=succeeded", "calculation job=1 state=failed"), "calculation ended in state failed"),
    (lambda log: log.replace("TEST_RECORDING: dma ballast", "TEST_RECORDING: dma nothing"), "missing recording marker: TEST_RECORDING: dma ballast"),
    (lambda log: log.replace("TEST_RECORDING: setup seeded\n", ""), "missing recording marker: TEST_RECORDING: setup seeded"),
    (lambda log: log.replace("TEST_FLASH_STORAGE mounted", "storage absent"), "missing recording marker: TEST_FLASH_STORAGE mounted"),
    # The run ends on this marker; without it the cleanup after DONE was never observed.
    (lambda log: log.replace("TEST_RECORDING: settled", "cut here"), "missing recording marker: TEST_RECORDING: settled"),
])
def test_evaluate_s10_rejects_broken_recordings(mutation, expected):
    ok, reasons = smoke.evaluate_s10(mutation(read_log("s10_recording_ok.log")))
    assert not ok
    assert any(expected in reason for reason in reasons), reasons


def test_evaluate_s10_ignores_low_stack_of_idf_system_tasks_and_of_the_boot():
    log = read_log("s10_recording_ok.log")
    log = log.replace("TEST_RECORDING: begin", "TEST_RECORDING: begin\nW (12711) RUNTIME_OBSERVABILITY: RUNTIME_TASK_LOW_STACK name=ipc1 stack_free=468")
    ok, reasons = smoke.evaluate_s10(log)
    assert ok, reasons
    early = "W (610) RUNTIME_OBSERVABILITY: RUNTIME_TASK_LOW_STACK name=ina3221 stack_free=640\n" + read_log("s10_recording_ok.log")
    ok, reasons = smoke.evaluate_s10(early)
    assert ok, reasons


def test_s10_ends_on_the_settled_marker_and_keeps_the_timeout_as_a_ceiling():
    # DONE appears about 100 s into the run; without an exit marker the emulator idled to the 300 s timeout.
    argv, timeout, _ = smoke.build_emulator_argv("S10", "emu", "image.bin", "app.elf")
    assert argv[argv.index("--exit-on") + 1] == "TEST_RECORDING: settled"
    assert timeout == 300
    for scenario in ("S1", "S2", "S3", "S4", "S9"):
        assert "--exit-on" not in smoke.build_emulator_argv(scenario, "emu", "image.bin", "app.elf")[0]


def test_scenario_firmware_prints_the_exit_marker_after_cleanup_on_pass_and_fail():
    source = Path("main/app_test_recording.c").read_text(encoding="utf-8")
    tail = source[source.index("\ndone:\n"):source.index("void app_test_recording_scenario_start")]
    order = ("ballast_release(&s_psram_ballast)", 'runtime_observability_request_snapshot("recording-scenario-settled")',
             "vTaskDelay(pdMS_TO_TICKS(TEST_RECORDING_EXIT_SETTLE_MS))", 'ESP_LOGI(TAG, "settled")', "vTaskDeleteWithCaps")
    positions = [tail.index(item) for item in order]
    assert positions == sorted(positions)


def test_s10_is_an_explicit_scenario_on_its_own_recording_image():
    # It runs on the emulator-rec profile (flash FAT in place of the SD card), so "all" must not pick it up.
    assert "S10" not in smoke.SCENARIOS and smoke.EVALUATORS["S10"] is smoke.evaluate_s10
    assert smoke.parse_scenarios("S10") == ["S10"]
    assert "idf-emulator-rec" in smoke.DEFAULT_REC_ELF and smoke.DEFAULT_REC_IMAGE != smoke.DEFAULT_IMAGE
    argv, timeout, outer = smoke.build_emulator_argv("S10", "emu", "image.bin", "app.elf")
    assert timeout == 300 and outer > timeout
