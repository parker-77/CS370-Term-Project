"""bouquetctl: argument parsing, output and exit codes."""
import io
import json
import os
import subprocess
import sys
import unittest

import bouquetctl
from tests import fakes
from tests.test_model import Box, both_ok

UI_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(box, *argv):
    out, err = io.StringIO(), io.StringIO()
    box.write()
    code = bouquetctl.main(list(argv) + ["--data-dir", box.dir], machine=box.machine, out=out, err=err)
    return code, out.getvalue(), err.getvalue()


class Status(unittest.TestCase):
    def test_healthy_exit_0(self):
        code, out, _ = run(both_ok(Box(self)), "status")
        self.assertEqual(code, 0)
        self.assertIn("Bouquet box: OK", out)
        self.assertIn("logd up", out)
        self.assertRegex(out, r"pir\s+OK")

    def test_sensor_fault_exit_1_names_reason_and_log_seq(self):
        box = both_ok(Box(self, status="logd up, logicd up, scaled restarting, pird up"))
        code, out, _ = run(box.add(fakes.SENSOR_FAULT, 201, 400), "status")
        self.assertEqual(code, 1)
        self.assertIn("DEGRADED", out)
        self.assertRegex(out, r"scale\s+FAULT\s+scale: no HX711 data \(reason 201\).*log seq 3")
        self.assertIn("scaled restarting", out)

    def test_core_down_exit_2_and_no_daemon_claimed_up(self):
        code, out, _ = run(both_ok(Box(self, active="failed", sub="failed", procs=False)), "status")
        self.assertEqual(code, 2)
        self.assertIn("CORE DOWN", out)
        self.assertNotRegex(out, r"\bup\b")

    def test_systemd_unknown_exit_1(self):
        code, out, _ = run(both_ok(Box(self, show_error="systemctl not found")), "status")
        self.assertEqual(code, 1)
        self.assertIn("UNKNOWN", out)

    def test_json(self):
        code, out, _ = run(both_ok(Box(self)), "status", "--json")
        doc = json.loads(out)
        self.assertEqual(code, 0)
        self.assertEqual(doc["overall"]["state"], "OK")
        self.assertEqual([s["state"] for s in doc["sensors"]], ["OK", "OK"])
        self.assertNotIn("all_events", doc)

    def test_not_live_data_is_labelled(self):
        _, out, _ = run(both_ok(Box(self)), "status")
        self.assertIn("NOT the live log", out)


class Events(unittest.TestCase):
    def box(self):
        box = both_ok(Box(self))
        box.add(fakes.DEPOSIT, 0, 300).add(fakes.WEIGHT_DELTA, -450, 310).add(fakes.PAID, 450, 310)
        box.add(fakes.WEIGHT_DELTA, -300, 400).add(fakes.UNPAID, 300, 490).add(fakes.SENSOR_FAULT, 201, 500)
        return box

    def test_newest_n_oldest_first(self):
        code, out, _ = run(self.box(), "events", "-n", "3")
        self.assertEqual(code, 0)
        lines = out.strip().splitlines()
        self.assertTrue(lines[0].startswith("TIME"))
        self.assertEqual([l.split()[5] for l in lines[1:]], ["WEIGHT_DELTA", "UNPAID", "SENSOR_FAULT"])
        self.assertTrue(lines[-1].endswith("!"))

    def test_type_and_alerts_filters(self):
        _, out, _ = run(self.box(), "events", "--type", "paid,deposit", "--json")
        self.assertEqual([e["type"] for e in json.loads(out)["events"]], ["DEPOSIT", "PAID"])
        _, out, _ = run(self.box(), "events", "--alerts", "--json")
        self.assertEqual([e["type"] for e in json.loads(out)["events"]], ["UNPAID", "SENSOR_FAULT"])

    def test_nothing_matches(self):
        code, out, _ = run(self.box(), "events", "--type", "GAP")
        self.assertEqual(code, 0)
        self.assertIn("no matching records", out)

    def test_unreadable_log_exit_4(self):
        box = Box(self)
        err = io.StringIO()
        code = bouquetctl.main(["events", "--data-dir", os.path.join(box.dir, "x")], machine=box.machine,
                               out=io.StringIO(), err=err)
        self.assertEqual(code, 4)
        self.assertIn("does not exist", err.getvalue())


class Health(unittest.TestCase):
    def test_numbers(self):
        code, out, _ = run(both_ok(Box(self)).add(fakes.DEPOSIT, 0, 300), "health")
        self.assertEqual(code, 0)
        self.assertRegex(out, r"logicd\s+up\s+816")
        self.assertIn("deposits 1", out)
        self.assertIn("used", out)

    def test_json(self):
        _, out, _ = run(both_ok(Box(self)), "health", "--json")
        doc = json.loads(out)
        self.assertEqual(doc["core"]["proc"]["pid"], 812)
        self.assertEqual(doc["log"]["records"], 2)


class Usage(unittest.TestCase):
    def check_usage(self, *argv):
        err = io.StringIO()
        code = bouquetctl.main(list(argv), machine=None, out=io.StringIO(), err=err)
        self.assertEqual(code, 3, argv)
        self.assertIn("usage", err.getvalue())

    def test_bad_usage_exits_3_like_the_daemons(self):
        self.check_usage()
        self.check_usage("frobnicate")
        self.check_usage("events", "-n", "0")
        self.check_usage("events", "-n", "lots")
        self.check_usage("events", "--type", "BOGUS")
        self.check_usage("status", "--max-records", "0")

    def test_help_documents_the_exit_codes(self):
        done = subprocess.run([sys.executable, "-I", os.path.join(UI_DIR, "bouquetctl.py"), "--help"],
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0)
        for text in ("status", "events", "health", "exit codes", "core down"):
            self.assertIn(text, done.stdout)


if __name__ == "__main__":
    unittest.main()
