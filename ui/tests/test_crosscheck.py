"""The Python reader against a log written by the real C code (make ui-crosscheck).

tests/gen_ui_fixture.c writes records with logrec.c/logstore.c, boot.state with
logboot.c, and the constants ui/ mirrors. Skipped unless BOUQUET_XCHECK_DIR is
set, i.e. outside `make ui-crosscheck` (it needs a C compiler).
"""
import os
import unittest

from bouquetui import logstore as L
from bouquetui import model, system

XDIR = os.environ.get("BOUQUET_XCHECK_DIR")
FAKE_UUID = "6a1b2c3d-0000-4000-8000-00000000c370"

# Must match SCENARIO in tests/gen_ui_fixture.c: (type, seq, value)
SCENARIO = [
    (L.SENSOR_OK, 1, 0), (L.SENSOR_OK, 2, 1), (L.DEPOSIT, 3, 0), (L.WEIGHT_DELTA, 4, -450),
    (L.PAID, 5, 450), (L.WEIGHT_DELTA, 6, -300), (L.UNPAID, 7, 300), (L.GAP, 0, 2),
    (L.SENSOR_FAULT, 10, 201), (L.SENSOR_FAULT, 11, 1), (L.DONATION, 12, 0), (L.UNKNOWN, 13, 200),
    (L.SHUTDOWN, 0, 0),
]


@unittest.skipUnless(XDIR, "run by make ui-crosscheck (needs cc)")
class CrossCheck(unittest.TestCase):
    def test_constants_match_the_c_headers(self):
        with open(os.path.join(XDIR, "constants.txt")) as f:
            c = {k: int(v) for k, v in (line.split() for line in f if line.strip())}
        ours = {
            "LOG_MAGIC": L.LOG_MAGIC, "LOG_VERSION": L.LOG_VERSION, "RECORD_SIZE": L.RECORD_SIZE,
            "DEPOSIT": L.DEPOSIT, "WEIGHT_DELTA": L.WEIGHT_DELTA, "SENSOR_FAULT": L.SENSOR_FAULT,
            "SENSOR_OK": L.SENSOR_OK, "PAID": L.PAID, "UNPAID": L.UNPAID, "UNKNOWN": L.UNKNOWN,
            "DONATION": L.DONATION, "GAP": L.GAP, "RECOVERY": L.RECOVERY, "SHUTDOWN": L.SHUTDOWN,
            "SRC_PIRD": model.SENSORS[0].source, "SRC_SCALED": model.SENSORS[1].source,
            "FAULT_DISCONNECT": model.FAULT_DISCONNECT, "FAULT_PIR_STUCK": model.FAULT_PIR_STUCK,
            "FAULT_SCALE_NO_DATA": model.FAULT_SCALE_NO_DATA, "CH_COUNT": len(system.DAEMONS),
        }
        self.assertEqual(c, ours)

    def test_reads_the_log_logd_code_wrote(self):
        scan = L.read_log(XDIR)
        self.assertIsNone(scan.error)
        self.assertEqual(scan.segments, 3)  # 5-record segments: the reader crosses files
        self.assertEqual((scan.damaged, scan.tail_bytes), (0, 0))
        self.assertEqual([(r.type, r.seq, r.value) for r in scan.records], SCENARIO)
        for i, r in enumerate(scan.records):
            self.assertEqual((r.boot_id, r.mono_ns, r.wall_s), (1, 1_000_000_000 * (i + 1) + 7, 1_700_000_000 + i))

    def test_reads_boot_state_logboot_wrote(self):
        self.assertEqual(L.read_boot_state(os.path.join(XDIR, "boot.state")), (1, FAKE_UUID))


if __name__ == "__main__":
    unittest.main()
