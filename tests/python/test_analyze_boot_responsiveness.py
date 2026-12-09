from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import subprocess
import sys

import pytest


REPO_ROOT = Path(__file__).resolve().parents[2]
ANALYZER_PATH = REPO_ROOT / "tools" / "analyze_boot_responsiveness.py"

_spec = importlib.util.spec_from_file_location("analyze_boot_responsiveness", ANALYZER_PATH)
assert _spec is not None and _spec.loader is not None
analyzer = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = analyzer
_spec.loader.exec_module(analyzer)


PB2_BOOT = (
    "rst:0x1 (POWERON),boot:0x8 (SPI_FAST_FLASH_BOOT)\n"
    "I (1362) PB2_BRIDGE: Native USB data bridge ready (ADC owner=2)\n"
    "I (3022) APP: BOOT_TIMING: local_services_ready=1660 ms\n"
    "I (4902) HW_INVENTORY: HW_MODULE id=sd_card state=unknown req=required "
    "reason=waiting for PocketBeagle storage\n"
    "I (20852) STORAGE_MANAGER: Storage ready: /sdcard/geolocator\n"
    "I (21072) RUNTIME_OBSERVABILITY: MEM_RUNTIME stage=pb2-storage-ready internal_free=45575\n"
    "I (21282) APP: BOOT_TIMING: interactive_ready=19920 ms\n"
)


def pb2_report(tmp_path, log):
    path = tmp_path / "esp32.log"
    path.write_text(log, encoding="utf-8")
    result = subprocess.run(
        [sys.executable, str(ANALYZER_PATH), str(path), "--json"],
        capture_output=True, text=True, check=False,
    )
    assert result.returncode in (0, 1, 2), result.stderr
    return json.loads(result.stdout)["pb2_storage"]


def test_pb2_boot_reports_esp_log_clock_without_hardware_readiness_claim(tmp_path):
    report = pb2_report(tmp_path, PB2_BOOT)
    assert report["clock"] == "esp32_log_ms"
    assert len(report["boots"]) == 1
    boot, = report["boots"]
    assert boot["reset_reason"] == "POWERON"
    assert boot["status"] == "OBSERVED"
    assert boot["timestamps_ms"] == {
        "local_services": 3022, "storage_directory": 20852,
        "remote_generation_log": 21072, "interactive_ui": 21282,
    }
    assert boot["intervals_ms"] == {
        "local_services_to_directory": 17830,
        "directory_to_generation_log": 220,
        "directory_to_interactive_ui": 430,
    }


@pytest.mark.parametrize(
    ("log", "statuses"),
    [
        (PB2_BOOT.partition("I (20852)")[0], ["INCOMPLETE"]),
        (PB2_BOOT.replace("I (20852)", "I (2900)"), ["INVALID"]),
        (PB2_BOOT.replace("stage=pb2-storage-ready", "stage=other"), ["INCOMPLETE"]),
        (PB2_BOOT.partition("\n")[2], []),
        (
            PB2_BOOT.partition("I (20852)")[0]
            + "rst:0xc (RTC_SW_CPU_RST),boot:0x8 (SPI_FAST_FLASH_BOOT)\n"
            + PB2_BOOT[PB2_BOOT.index("I (20852)"):],
            ["INCOMPLETE", "INCOMPLETE"],
        ),
    ],
    ids=["truncated", "regressing-clock", "no-remote-generation", "no-rom-boundary", "mixed-boots"],
)
def test_pb2_boot_preserves_incomplete_attempts(tmp_path, log, statuses):
    report = pb2_report(tmp_path, log)
    assert [boot["status"] for boot in report["boots"]] == statuses
    assert all(boot["status"] != "OBSERVED" for boot in report["boots"])


def test_pb2_boot_allows_ui_to_log_before_diagnostic_snapshot(tmp_path):
    lines = PB2_BOOT.splitlines()
    lines[-2], lines[-1] = lines[-1].replace("(21282)", "(21070)"), lines[-2]
    boot, = pb2_report(tmp_path, "\n".join(lines))["boots"]
    assert boot["status"] == "OBSERVED"
    assert boot["intervals_ms"]["directory_to_interactive_ui"] == 218


def test_pb2_boot_does_not_attribute_local_sd_intervals_to_pb2(tmp_path):
    local_sd = "\n".join(
        line for line in PB2_BOOT.splitlines()
        if not any(marker in line for marker in ("PB2_BRIDGE", "HW_INVENTORY", "pb2-storage-ready"))
    )
    remote, local = pb2_report(tmp_path, PB2_BOOT + local_sd)["boots"]
    assert remote["status"] == "OBSERVED"
    assert local["status"] == "INCOMPLETE"
    assert all(value is None for value in local["intervals_ms"].values())


def healthy_log() -> str:
    lines = [
        "I APP_EVENTS: KEYPAD_EVENT_GATE state=ARMED",
        "I APP: BOOT_TIMING: interactive_ready=2800 ms",
        "I APP: BOOT_TIMING: startup_total=3200 ms",
        "I OBJECT_RECOVERY: OBJECT_RECOVERY_BACKGROUND state=START",
        "I OBJECT_RECOVERY: OBJECT_RECOVERY_PROGRESS object=OBJ_0001 index=1 total=2 removed=0 elapsed_ms=120",
        "I OBJECT_RECOVERY: OBJECT_RECOVERY_PROGRESS object=OBJ_0002 index=2 total=2 removed=0 elapsed_ms=135",
    ]

    names = {1: "LEFT", 2: "UP", 3: "DOWN", 4: "RIGHT", 5: "OK"}
    for key in range(1, 6):
        name = names[key]
        lines.extend(
            [
                f"I KEYPAD: KEYPAD_RAW_TRANSITION raw={100 * key} from=NONE to={name}",
                f"I KEYPAD: KEYPAD_BUTTON_PRESS key={name} value={key}",
                f"I APP_EVENTS: KEYPAD_EVENT_POST key={key}",
                f"I UI_EVENT: KEYPAD_EVENT_DISPATCH key={key} age_ms={10 + key}",
                f"I UI_EVENT: UI_KEY_RESULT key={key} screen_before=0 screen_after={1 if key == 4 else 0} selected_before=0 selected_after={key % 5}",
                f"I KEYPAD: KEYPAD_RAW_TRANSITION raw=4095 from={name} to=NONE",
            ]
        )

    lines.extend(
        [
            "I RUNTIME: RUNTIME_TASK rank=1 name=web_status_cache core=0 priority_current=1 priority_base=1 inherited=0",
            "I OBJECT_RECOVERY: OBJECT_RECOVERY_BACKGROUND state=STOP",
            "I WEB: WEB_STATUS_CACHE refresh=done",
        ]
    )
    return "\n".join(lines) + "\n"


def test_healthy_log_passes_full_key_chain():
    result = analyzer.analyze(healthy_log())

    assert result.status == "PASS"
    assert result.missing == ()
    assert result.violations == ()
    assert result.interactive_ready_ms == 2800
    assert result.startup_total_ms == 3200
    assert result.startup_ms == 3200
    assert result.max_recovery_window_ms == 135
    assert result.raw_keys == (1, 2, 3, 4, 5)
    assert result.button_keys == (1, 2, 3, 4, 5)
    assert result.posted_keys == (1, 2, 3, 4, 5)
    assert result.dispatched_keys == (1, 2, 3, 4, 5)
    assert result.ui_result_keys == (1, 2, 3, 4, 5)


def test_dispatch_without_ui_result_is_blocked_not_pass():
    content = healthy_log().replace(
        "I UI_EVENT: UI_KEY_RESULT key=5 screen_before=0 screen_after=0 selected_before=0 selected_after=0\n",
        "",
    )

    result = analyzer.analyze(content)

    assert result.status == "BLOCKED"
    assert any(item == "UI_KEY_RESULT missing=5" for item in result.missing)
    assert result.violations == ()


def test_slow_interactive_ready_and_recovery_are_failures():
    content = healthy_log().replace("interactive_ready=2800", "interactive_ready=6001")
    content = content.replace("startup_total=3200", "startup_total=6500")
    content = content.replace("elapsed_ms=135", "elapsed_ms=251")

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert any("interactive_ready=6001ms" in item for item in result.violations)
    assert not any("startup_total=6500ms exceeds" in item for item in result.violations)
    assert any("recovery_window=251ms" in item for item in result.violations)


def test_interactive_ready_threshold_boundary_is_inclusive():
    below = healthy_log().replace("interactive_ready=2800", "interactive_ready=4999")
    below = below.replace("startup_total=3200", "startup_total=5500")
    exact = healthy_log().replace("interactive_ready=2800", "interactive_ready=5000")
    exact = exact.replace("startup_total=3200", "startup_total=5500")
    above = healthy_log().replace("interactive_ready=2800", "interactive_ready=5001")
    above = above.replace("startup_total=3200", "startup_total=5500")

    assert analyzer.analyze(below).status == "PASS"
    assert analyzer.analyze(exact).status == "PASS"

    above_result = analyzer.analyze(above)
    assert above_result.status == "FAIL"
    assert any(
        "interactive_ready=5001ms exceeds limit=5000ms" in item
        for item in above_result.violations
    )


def test_slow_full_startup_does_not_fail_interactive_budget():
    content = healthy_log().replace("startup_total=3200", "startup_total=8000")

    result = analyzer.analyze(content)

    assert result.status == "PASS"
    assert result.interactive_ready_ms == 2800
    assert result.startup_total_ms == 8000


def test_old_log_without_interactive_ready_is_blocked():
    content = healthy_log().replace(
        "I APP: BOOT_TIMING: interactive_ready=2800 ms\n",
        "",
    )

    result = analyzer.analyze(content)

    assert result.status == "BLOCKED"
    assert "BOOT_TIMING interactive_ready" in result.missing


def test_missing_gate_armed_is_blocked():
    content = healthy_log().replace(
        "I APP_EVENTS: KEYPAD_EVENT_GATE state=ARMED\n",
        "",
    )

    result = analyzer.analyze(content)

    assert result.status == "BLOCKED"
    assert "KEYPAD_EVENT_GATE state=ARMED" in result.missing


def test_interactive_marker_before_gate_fails():
    content = healthy_log().replace(
        "I APP_EVENTS: KEYPAD_EVENT_GATE state=ARMED\nI APP: BOOT_TIMING: interactive_ready=2800 ms",
        "I APP: BOOT_TIMING: interactive_ready=2800 ms\nI APP_EVENTS: KEYPAD_EVENT_GATE state=ARMED",
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert "interactive_ready logged before keypad gate was armed" in result.violations


def test_interactive_after_startup_total_fails():
    content = healthy_log().replace(
        "I APP: BOOT_TIMING: interactive_ready=2800 ms\nI APP: BOOT_TIMING: startup_total=3200 ms",
        "I APP: BOOT_TIMING: startup_total=3200 ms\nI APP: BOOT_TIMING: interactive_ready=2800 ms",
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert "startup_total logged before interactive_ready" in result.violations


def test_stale_shutdown_and_panic_markers_fail():
    content = healthy_log() + "\n".join(
        [
            "W UI_EVENT: Dropped stale keypad navigation age_ms=300 total=1",
            "W APP: Safe shutdown started",
            "E cpu: Guru Meditation Error: Core 0 panic'ed",
        ]
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert result.stale_drop_count == 1
    assert result.safe_shutdown_count == 1
    assert result.failure_marker_count == 1


def test_button_name_value_mismatch_fails():
    content = healthy_log().replace(
        "KEYPAD_BUTTON_PRESS key=LEFT value=1",
        "KEYPAD_BUTTON_PRESS key=LEFT value=2",
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert any("inconsistent name=LEFT value=2" in item for item in result.violations)


def test_priority_inheritance_consistency_is_checked():
    inherited = healthy_log().replace(
        "priority_current=1 priority_base=1 inherited=0",
        "priority_current=23 priority_base=1 inherited=1",
    )
    result = analyzer.analyze(inherited)
    assert result.status == "PASS"
    assert result.inherited_priority_observed is True

    inconsistent = inherited.replace("inherited=1", "inherited=0")
    bad = analyzer.analyze(inconsistent)
    assert bad.status == "FAIL"
    assert any("inconsistent with current=23 base=1" in item for item in bad.violations)


def test_priority_base_regression_fails():
    content = healthy_log().replace(
        "priority_current=1 priority_base=1 inherited=0",
        "priority_current=2 priority_base=2 inherited=0",
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert any("priority_base=2 expected=1" in item for item in result.violations)


def test_archive_ordering_is_checked():
    content = healthy_log()
    content = content.replace(
        "I APP: BOOT_TIMING: startup_total=3200 ms\nI OBJECT_RECOVERY: OBJECT_RECOVERY_BACKGROUND state=START",
        "I OBJECT_RECOVERY: OBJECT_RECOVERY_BACKGROUND state=START\nI APP: BOOT_TIMING: startup_total=3200 ms",
    )

    result = analyzer.analyze(content)

    assert result.status == "FAIL"
    assert "background recovery started before startup_total" in result.violations


def test_missing_recovery_or_cache_evidence_is_blocked():
    content = healthy_log()
    content = "\n".join(
        line
        for line in content.splitlines()
        if "OBJECT_RECOVERY_PROGRESS" not in line
        and "OBJECT_RECOVERY_BACKGROUND state=STOP" not in line
        and "WEB_STATUS_CACHE refresh=done" not in line
    )

    result = analyzer.analyze(content)

    assert result.status == "BLOCKED"
    assert "OBJECT_RECOVERY_PROGRESS" in result.missing
    assert "OBJECT_RECOVERY_BACKGROUND state=STOP" in result.missing
    assert "WEB_STATUS_CACHE refresh=done" in result.missing
