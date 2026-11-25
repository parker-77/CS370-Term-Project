"""The read-only segment reader (bouquetui.logstore) against synthetic segment files."""
import os
import random
import tempfile
import unittest
import zlib

from bouquetui import logstore
from tests import fakes
from tests.fakes import encode


def c_log_crc32(data):
    """log_crc32() from src/log/logrec.c, transliterated line by line."""
    tab = [0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4,
           0x4DB26158, 0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
           0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C]
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        crc = (crc >> 4) ^ tab[crc & 0x0F]
        crc = (crc >> 4) ^ tab[crc & 0x0F]
    return ~crc & 0xFFFFFFFF


class Crc(unittest.TestCase):
    def test_zlib_crc32_is_logd_crc32(self):
        rng = random.Random(370)
        for n in [0, 1, 27, 28, 48, 1000]:
            data = bytes(rng.randrange(256) for _ in range(n))
            self.assertEqual(zlib.crc32(data), c_log_crc32(data))


class ReadLog(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_fields_decode_at_logrec_offsets(self):
        fakes.write_segment(self.dir, 1, [encode(fakes.WEIGHT_DELTA, seq=7, mono_ns=123456789012,
                                                 boot_id=3, value=-450, wall_s=1700000123)])
        scan = logstore.read_log(self.dir)
        self.assertIsNone(scan.error)
        [r] = scan.records
        self.assertEqual((r.type, r.seq, r.mono_ns, r.boot_id, r.value, r.wall_s),
                         (fakes.WEIGHT_DELTA, 7, 123456789012, 3, -450, 1700000123))
        self.assertEqual((r.segment, r.index), ("seg-00000001.log", 0))
        self.assertEqual(r.type_name, "WEIGHT_DELTA")

    def test_segments_read_in_index_order_oldest_first(self):
        fakes.write_segment(self.dir, 10, [encode(fakes.PAID, seq=3)])
        fakes.write_segment(self.dir, 2, [encode(fakes.DEPOSIT, seq=1), encode(fakes.WEIGHT_DELTA, seq=2)])
        for junk in ["seg-1.log", "seg-0000000x.log", "seg-00000003.log.tmp", "boot.state"]:
            fakes.put(os.path.join(self.dir, junk), encode(fakes.UNPAID, seq=99))
        scan = logstore.read_log(self.dir)
        self.assertEqual([r.seq for r in scan.records], [1, 2, 3])
        self.assertEqual(scan.segments, 2)
        self.assertEqual(scan.bytes, 3 * 32)
        self.assertFalse(scan.limited)

    def test_damaged_records_are_counted_not_returned(self):
        good = [encode(fakes.DEPOSIT, seq=i) for i in range(1, 6)]
        bad_crc = bytearray(good[1]); bad_crc[20] ^= 0x01
        bad_magic = encode(fakes.DEPOSIT, seq=3, magic=0x1234)
        bad_version = encode(fakes.DEPOSIT, seq=4, version=2)
        not_stored = encode(fakes.HELLO, seq=0)  # HELLO is never stored (log_type_is_stored)
        fakes.write_segment(self.dir, 1, [good[0], bytes(bad_crc), bad_magic, bad_version,
                                          not_stored, good[4]])
        scan = logstore.read_log(self.dir)
        self.assertEqual([r.seq for r in scan.records], [1, 5])
        self.assertEqual(scan.damaged, 4)
        self.assertEqual(scan.tail_bytes, 0)

    def test_torn_tail_of_newest_segment_is_ignored_and_reported(self):
        fakes.write_segment(self.dir, 1, [encode(fakes.DEPOSIT, seq=1)])
        bad = bytearray(encode(fakes.PAID, seq=2)); bad[5] ^= 0xFF
        fakes.write_segment(self.dir, 2, [encode(fakes.DEPOSIT, seq=2), bytes(bad)], extra=b"\x01" * 10)
        scan = logstore.read_log(self.dir)
        self.assertEqual([r.seq for r in scan.records], [1, 2])
        self.assertEqual(scan.damaged, 0)
        self.assertEqual(scan.tail_bytes, 32 + 10)

    def test_read_is_bounded_to_the_newest_records(self):
        fakes.write_segment(self.dir, 1, [encode(fakes.DEPOSIT, seq=i) for i in range(1, 11)])
        fakes.write_segment(self.dir, 2, [encode(fakes.DEPOSIT, seq=i) for i in range(11, 16)])
        scan = logstore.read_log(self.dir, max_records=7)
        self.assertEqual([r.seq for r in scan.records], list(range(9, 16)))
        self.assertTrue(scan.limited)
        scan = logstore.read_log(self.dir, max_records=5)
        self.assertEqual([r.seq for r in scan.records], list(range(11, 16)))
        self.assertTrue(scan.limited)

    def test_empty_and_missing_directories(self):
        scan = logstore.read_log(self.dir)
        self.assertEqual((scan.records, scan.segments, scan.error), ([], 0, None))
        scan = logstore.read_log(os.path.join(self.dir, "nope"))
        self.assertIsNotNone(scan.error)
        self.assertIn("nope", scan.error)

    def test_never_opens_for_writing(self):
        fakes.write_segment(self.dir, 1, [encode(fakes.DEPOSIT, seq=1)])
        opened = []
        real_open = open

        def spy(path, mode="r", *a, **kw):
            opened.append(mode)
            return real_open(path, mode, *a, **kw)
        logstore.open = spy
        try:
            logstore.read_log(self.dir)
        finally:
            del logstore.open
        self.assertTrue(opened)
        self.assertTrue(all(m == "rb" for m in opened), opened)


class BootState(unittest.TestCase):
    def test_reads_counter_and_uuid(self):
        with tempfile.TemporaryDirectory() as d:
            fakes.write_boot_state(d, 7)
            self.assertEqual(logstore.read_boot_state(os.path.join(d, "boot.state")), (7, fakes.BOOT_UUID))

    def test_damaged_or_missing_is_none(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "boot.state")
            self.assertIsNone(logstore.read_boot_state(p))
            fakes.write_boot_state(d, 7, magic=0xDEADBEEF)
            self.assertIsNone(logstore.read_boot_state(p))
            fakes.write_boot_state(d, 7)
            with open(p, "rb") as f:
                data = bytearray(f.read())
            data[4] ^= 1
            fakes.put(p, bytes(data))
            self.assertIsNone(logstore.read_boot_state(p))


if __name__ == "__main__":
    unittest.main()
