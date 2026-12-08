from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def test_pb2_localization_result_uses_live_admission_and_run_timestamp():
    source = (ROOT / "main/main.c").read_text(encoding="utf-8")
    result = source.split("static void pb2_bridge_on_localization(", 1)[1].split(
        "static void pb2_bridge_keep_search_volume(", 1
    )[0]
    assert "pb2_live_session_matches(" in result
    assert "rec.computed_at_ms =" in result
    assert "pb2_store_live_localization(&rec" in result


def test_pb2_preview_cannot_run_the_live_recording_solver():
    source = (ROOT / "PocketBeagle2/src/runtime/storage_service.cpp").read_text(encoding="utf-8")
    assert "if (localization_active) run_dsp_window(" in source
    assert "active_geometry_ = {};" in source
