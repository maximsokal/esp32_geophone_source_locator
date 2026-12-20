from tools.pb2_com6_report import report


def sample(t, b="5,6,7,8,1,2,3,4", span="span2165"):
    return (f"I ({t}) PB2_BRIDGE: PB2_STATUS SUMMARY adc_n=496 {span}=300,12,401,0 "
            f"probe128={t} frst_mask=1 A12345678=1,2,3,4,5,6,7,8 B56781234={b} "
            "probe_n=31 frst_bad=0 Bspan12=300,12\n")


def test_replay_and_partial_shutdown():
    r = report(sample(5000) + sample(6000) + sample(5000) + "I (7000) STORAGE_DIR: IO_T")
    assert r["duplicates"] == r["backward_jumps"] == 1
    assert r["frames"] == 992 and r["probe_samples"] == 62
    assert r["span_median"] == [300, 12, 401, 0]
    assert r["channels"] == ["V2", "V1", "V6", "V5"] and r["level_median"] == [2, 1, 6, 5]
    assert r["last_line_incomplete"] and r["shutdown"] == "unconfirmed"


def test_logs_from_before_the_channel_order():
    r = report(sample(1, span="span1256"))
    assert r["channels"] == ["V1", "V2", "V5", "V6"] and r["level_median"] == [1, 2, 5, 6]
    # After a PocketBeagle update only the new layout is reported.
    r = report(sample(1, span="span1256") + sample(2))
    assert r["windows"] == 2 and r["channels"] == ["V2", "V1", "V6", "V5"]
    assert r["level_median"] == [2, 1, 6, 5]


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


def test_adc8_cable_events_and_live_ranges():
    def window(t, index, generation=4):
        return (f"I ({t}) APP: PB2_STATUS ADC8 v=1 first={index} last={index + 499} n=500 "
                f"gaps=0 frst_bad=0 ab_bad=0 map_bad=0 span=0,0,0,321,10,20,0,0 "
                f"ab_mask=0 lost=0 gen={generation} rx_lost=0\n")
    raw = (window(1, 0) + window(1000, 500) + window(2000, 1500) + window(3000, 0, 5)
           + "I (3050) APP: CABLE step=1 event=DOWN nrf=G2 tca=1 hw=AA12 gen=5 last=450\n"
           + "I (3150) ADC_WEB: gen=5 first=100 last=739 n=640 stride=1 points=128\n"
           + "I (6750) APP: CABLE_RESULT step=1 nrf=G2 candidate=V4 plot=none before=1494 after=12 last=1999\n"
           + "I (7000) APP: CABLE_RESULT step=2 nrf=G3 ambiguous=activity v_mask=0x18\n"
           + "I (7100) APP: PB2_STATUS ADC8 v=1 first=0")
    result = report(raw)
    assert result["adc8"]["frames"] == 2000
    assert result["adc8"]["span_max"][3] == 321
    assert result["adc8"]["discontinuities"] == 1 and result["adc8"]["invalid"] == 1
    assert result["cable_events"][0]["event"] == "DOWN"
    assert result["cable_events"][1]["candidate"] == "V4" and result["cable_events"][1]["nrf"] == "G2"
    assert "candidate" not in result["cable_events"][2]
    assert result["web_windows"] == 1
    assert result["frames"] == 0  # independent of five-second SUMMARY
    assert not report(raw + "\nESP-ROM:esp32s3\n").get("cable_events")
