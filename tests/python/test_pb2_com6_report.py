from tools.pb2_com6_report import report


def sample(t, b="5,6,7,8,1,2,3,4"):
    return (f"I ({t}) PB2_BRIDGE: PB2_STATUS SUMMARY adc_n=496 span1256=300,12,401,0 "
            f"probe128={t} frst_mask=1 A12345678=1,2,3,4,5,6,7,8 B56781234={b} "
            "probe_n=31 frst_bad=0 Bspan12=300,12\n")


def test_replay_and_partial_shutdown():
    r = report(sample(5000) + sample(6000) + sample(5000) + "I (7000) STORAGE_DIR: IO_T")
    assert r["duplicates"] == r["backward_jumps"] == 1
    assert r["frames"] == 992 and r["probe_samples"] == 62
    assert r["span_median"] == [300, 12, 401, 0]
    assert r["last_line_incomplete"] and r["shutdown"] == "unconfirmed"


def test_word_order_and_missing_data():
    r = report(sample(1) + sample(2, "5,6,7,8,1,-1,3,4") + sample(3).split(" B5678")[0])
    assert r["lane_mismatches"] == 1 and r["incomplete_probes"] == 1
    assert r["windows"] == 2 and r["last_line_incomplete"]


def test_shutdown_requires_safe_in_current_boot():
    start = "W (1) APP: Safe shutdown started (reason: button)\n"
    safe = "I (2) PB2_BRIDGE: PB2_SHUTDOWN SAFE, Linux acknowledged read-only storage\n"
    off = "I (3) APP: Rechecking PB2 SAFE before OFF pulse\n"
    assert report(start + safe + off)["shutdown"] == "safe_recheck_seen"
    assert report(start + off)["shutdown"] == "unconfirmed"
    assert report(start + safe + off + "ESP-ROM:esp32s3\n" + off)["shutdown"] == "unconfirmed"
