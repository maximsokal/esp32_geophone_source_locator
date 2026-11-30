# Issue 45 physical capture

Exact bytes copied from `logs/phone-lab/2026-11-29_230028/saves`.

| Fixture suffix | Capture file | Scan frame or result |
| --- | --- | --- |
| `base.bin` | `2026-11-29T21-02-31-600Z_scan_144420.bin` | `scan-crc32:de7873d5` |
| `tags.json` | `2026-11-29T21-02-32-861Z_tags_862.bin` | G1/G3/G4, best altitude 4.385692224573105 mm |
| `extension-1.bin` | `2026-11-29T21-03-39-763Z_continuation_b_rejected_70498.bin` | `scan-crc32:249abdb2`, 1103 points |
| `extension-2.bin` | `2026-11-29T21-03-56-811Z_continuation_b_rejected_12314.bin` | `scan-crc32:d69d69bc`, 16 points |
| `outcome.json` | `2026-11-29T21-03-40-041Z_continuation_seed_json_374.bin` | `collinear`, identical to the second outcome's bytes |

The fixture has no raw AprilTag camera frames. The test uses synthetic agreeing observations only to isolate the base triangle gate; the separate overlap comparison decodes the real captured scan pairs.
