from pathlib import Path
import re

REPO_ROOT = Path(__file__).resolve().parents[2]


def test_d2a_app_shutdown_calls_workflow_service_shutdown_before_local_bus_deinit():
    src = (REPO_ROOT / "main" / "app_shutdown.c").read_text(encoding="utf-8")
    assert "workflow_service_shutdown(" in src, (
        "main/app_shutdown.c never calls workflow_service_shutdown(); "
        "ordinary PB2 shutdown and critical-battery local_sensor_bus_deinit() "
        "can tear down I2C1 / cut power while geo_cal_poll() or relays are active"
    )
    shut_idx = src.index("workflow_service_shutdown(")
    bus_idx = src.index("local_sensor_bus_deinit(")
    assert shut_idx < bus_idx


def test_d8b_web_control_calibrate_heights_guards_active_workflow_calibration():
    src = (REPO_ROOT / "components" / "web_server" / "web_api_control.c").read_text(encoding="utf-8")
    m = re.search(
        r"static esp_err_t web_control_calibrate_heights\(httpd_req_t \*request\)\s*\{(?P<body>.*?)^\}",
        src,
        re.MULTILINE | re.DOTALL,
    )
    assert m is not None, "web_control_calibrate_heights not found"
    body = m.group("body")
    assert any(
        tok in body
        for tok in ("WORKFLOW_STEP_CALIBRATING", "geo_cal", "workflow_service_get_snapshot")
    ), (
        "web_control_calibrate_heights() only checks measurement_service state and "
        "does not block concurrent Sensors-tab calibration while workflow calibration is active"
    )
