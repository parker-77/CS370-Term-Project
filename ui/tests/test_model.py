"""bouquetui.model: what the interface claims, from synthetic logs and a fake machine.

The core-down and sensor-FAULT paths are the ones graded at the demo (handout 11).
"""
import os
import tempfile
import unittest

from bouquetui import model
from tests import fakes
from tests.fakes import S, encode

BOOT = 7
LOGICD_START_S = 100.2   # logicd's process start, seconds since boot


class Box:
    """A synthetic box: data dir, fake /proc, fake systemctl."""

    def __init__(self, test, status="logd up, logicd up, scaled up, pird up", active="active",
                 sub="running", show_error=None, boot_state=True, procs=True):
        self.tmp = tempfile.TemporaryDirectory()
        test.addCleanup(self.tmp.cleanup)
        self.dir = os.path.join(self.tmp.name, "data")
        os.makedirs(self.dir)
        if boot_state:
            fakes.write_boot_state(self.dir, BOOT)
        boot_id = os.path.join(self.tmp.name, "boot_id")
        fakes.write_boot_id(boot_id)
        proc = fakes.FakeProc(os.path.join(self.tmp.name, "proc"), uptime_s=1000.0)
        if procs:
            proc.add(812, "bouquetd", 1, start_s=100.0, rss_kb=1100)
            proc.add(815, "logd", 812, start_s=100.1)
            proc.add(816, "logicd", 812, start_s=LOGICD_START_S)
            proc.add(817, "scaled", 812, start_s=100.3)
            proc.add(818, "pird", 812, start_s=100.4)
        self.machine = fakes.FakeMachine(proc.root, boot_id, show_error=show_error,
                                         show=fakes.show_text(active=active, sub=sub, status=status),
                                         mono_ns=1000 * S)
        self.records = []

    def add(self, rtype, value=0, t_s=200.0, boot=BOOT, seq=None):
        seq = len(self.records) + 1 if seq is None else seq
        self.records.append(encode(rtype, seq=seq, mono_ns=int(t_s * S), boot_id=boot, value=value,
                                   wall_s=1_700_000_000 + int(t_s)))
        return self

    def write(self):
        fakes.write_segment(self.dir, 1, self.records)
        return self

    def snap(self, **kw):
        self.write()
        kw.setdefault("live_dir", self.dir)
        return model.build(self.dir, "bouquetd.service", self.machine, **kw)


def sensor(snap, name):
    return next(s for s in snap["sensors"] if s["name"] == name)


def daemon(snap, name):
    return next(d for d in snap["daemons"] if d["name"] == name)


def both_ok(box, t_s=200.0):
    return box.add(fakes.SENSOR_OK, 0, t_s).add(fakes.SENSOR_OK, 1, t_s + 1)


class Healthy(unittest.TestCase):
    def test_everything_up_and_ok(self):
        snap = both_ok(Box(self)).add(fakes.DEPOSIT, 0, 300).add(fakes.WEIGHT_DELTA, -450, 310) \
            .add(fakes.PAID, 450, 310).snap()
        self.assertEqual(snap["overall"]["state"], "OK", snap["overall"])
        self.assertEqual(snap["core"]["state"], "UP")
        self.assertEqual([d["state"] for d in snap["daemons"]], ["up", "up", "up", "up", "off"])
        self.assertEqual(daemon(snap, "logicd")["pid"], 816)
        self.assertAlmostEqual(daemon(snap, "logicd")["uptime_s"], 1000.0 - LOGICD_START_S)
        self.assertEqual([s["state"] for s in snap["sensors"]], ["OK", "OK"])
        self.assertEqual(snap["last_verdict"]["type"], "PAID")
        self.assertTrue(snap["source"]["live"])

    def test_events_are_described_with_exact_ages(self):
        snap = both_ok(Box(self)).add(fakes.WEIGHT_DELTA, -450, 310).add(fakes.UNPAID, 450, 400).snap()
        last = snap["events"][-1]
        self.assertEqual((last["type"], last["seq"], last["value"]), ("UNPAID", 4, 450))
        self.assertIn("450 g", last["detail"])
        self.assertTrue(last["alert"])
        self.assertTrue(last["age_exact"])
        self.assertAlmostEqual(last["age_s"], 600.0)   # mono 1000 s now, 400 s then
        self.assertIn("removed 450 g", snap["events"][-2]["detail"])
        self.assertFalse(snap["events"][-2]["alert"])

    def test_counts_this_boot_only(self):
        box = both_ok(Box(self))
        box.add(fakes.DEPOSIT, 0, 300).add(fakes.DEPOSIT, 0, 50, boot=BOOT - 1)
        box.add(fakes.WEIGHT_DELTA, -450, 310).add(fakes.WEIGHT_DELTA, 440, 320).add(fakes.PAID, 450, 310)
        snap = box.snap()
        c = snap["counts"]["this_boot"]
        self.assertEqual((c["DEPOSIT"], c["weight_removed"], c["weight_added"], c["PAID"]), (1, 1, 1, 1))
        self.assertEqual(snap["counts"]["read"]["DEPOSIT"], 2)

    def test_data_dir_other_than_the_live_one_is_labelled(self):
        snap = both_ok(Box(self)).snap(live_dir="/var/lib/bouquet")
        self.assertFalse(snap["source"]["live"])


class CoreDown(unittest.TestCase):
    def test_stale_status_text_is_never_reported_as_up(self):
        snap = both_ok(Box(self, active="failed", sub="failed", procs=False)).snap()
        self.assertEqual(snap["core"]["state"], "DOWN")
        self.assertEqual(snap["overall"]["state"], "CORE DOWN")
        self.assertEqual({d["state"] for d in snap["daemons"]}, {"down"})
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})
        self.assertIn("core is down", sensor(snap, "scale")["detail"])
        # the history is still shown
        self.assertEqual(len(snap["events"]), 2)

    def test_waiting_to_auto_restart_is_down(self):
        snap = both_ok(Box(self, active="activating", sub="auto-restart", procs=False)).snap()
        self.assertEqual(snap["core"]["state"], "DOWN")

    def test_starting_uses_the_fresh_status(self):
        snap = Box(self, active="activating", sub="start", status="logd up, logicd starting").snap()
        self.assertEqual(snap["core"]["state"], "STARTING")
        self.assertEqual(snap["overall"]["state"], "DEGRADED")
        self.assertEqual(daemon(snap, "logicd")["state"], "starting")
        self.assertEqual(daemon(snap, "pird")["state"], "off")

    def test_not_installed_is_down(self):
        box = Box(self)
        box.machine._show = fakes.show_text(load="not-found", active="inactive", sub="dead", status="")
        self.assertEqual(box.snap()["core"]["state"], "DOWN")

    def test_systemd_unreadable_is_unknown_not_ok(self):
        snap = both_ok(Box(self, show_error="systemctl not found")).snap()
        self.assertEqual(snap["core"]["state"], "UNKNOWN")
        self.assertEqual(snap["overall"]["state"], "UNKNOWN")
        self.assertIn("systemctl not found", snap["core"]["error"])
        self.assertEqual({d["state"] for d in snap["daemons"]}, {"unknown"})


class SensorFault(unittest.TestCase):
    def test_unplugged_scale(self):
        # scaled: SM_SENSOR_FAULT 201, exits 5, bouquetd restarts it
        snap = both_ok(Box(self, status="logd up, logicd up, scaled restarting, pird up")) \
            .add(fakes.SENSOR_FAULT, 201, 400).snap()
        s = sensor(snap, "scale")
        self.assertEqual(s["state"], "FAULT")
        self.assertIn("no HX711 data", s["detail"])
        self.assertIn("restarting", s["detail"])
        self.assertEqual(s["record"]["seq"], 3)
        self.assertEqual(sensor(snap, "pir")["state"], "OK")
        self.assertEqual(snap["overall"]["state"], "DEGRADED")
        self.assertTrue(snap["events"][-1]["alert"])

    def test_pir_stuck(self):
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 101, 400).snap()
        self.assertEqual(sensor(snap, "pir")["state"], "FAULT")
        self.assertIn("PIR stuck", sensor(snap, "pir")["detail"])

    def test_scale_back_online(self):
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 201, 400).add(fakes.SENSOR_OK, 1, 500).snap()
        self.assertEqual(sensor(snap, "scale")["state"], "OK")
        self.assertEqual(snap["overall"]["state"], "OK")

    def test_fault_then_spurious_ok_then_fault_ends_fault(self):
        # logicd's on_reading() logs OK right before FAULT for a stale sensor
        snap = Box(self).add(fakes.SENSOR_OK, 0).add(fakes.SENSOR_OK, 1, 300) \
            .add(fakes.SENSOR_FAULT, 201, 300).snap()
        self.assertEqual(sensor(snap, "scale")["state"], "FAULT")

    def test_sensor_daemon_offline_without_a_fault_record_is_down(self):
        snap = both_ok(Box(self, status="logd up, logicd up, scaled up, pird OFFLINE")).snap()
        self.assertEqual(sensor(snap, "pir")["state"], "DOWN")
        self.assertIn("OFFLINE", sensor(snap, "pir")["detail"])

    def test_logicd_not_up_means_nobody_judges(self):
        snap = both_ok(Box(self, status="logd up, logicd restarting, scaled up, pird up")).snap()
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})
        self.assertIn("logicd", sensor(snap, "pir")["detail"])


class Disconnect(unittest.TestCase):
    """SENSOR_FAULT value 1: logicd lost a sensor's connection and does not say which."""

    def test_only_one_sensor_was_ok(self):
        snap = Box(self).add(fakes.SENSOR_OK, 1).add(fakes.SENSOR_FAULT, 1, 300).snap()
        self.assertEqual(sensor(snap, "scale")["state"], "FAULT")
        self.assertIn("disconnected", sensor(snap, "scale")["detail"])
        self.assertEqual(sensor(snap, "pir")["state"], "UNKNOWN")

    def test_kill_9_pird_then_restart(self):
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 1, 400).add(fakes.SENSOR_OK, 0, 401).snap()
        self.assertEqual([s["state"] for s in snap["sensors"]], ["OK", "OK"])

    def test_ambiguous_until_resolved(self):
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 1, 400).snap()
        self.assertEqual([s["state"] for s in snap["sensors"]], ["UNKNOWN", "UNKNOWN"])
        self.assertIn("does not record which", sensor(snap, "pir")["detail"])

    def test_named_fault_resolves_the_other(self):
        # a named fault is logged only on OK -> faulted, so the disconnect was the other sensor's
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 1, 400).add(fakes.SENSOR_FAULT, 201, 401).snap()
        self.assertEqual(sensor(snap, "pir")["state"], "FAULT")
        self.assertIn("disconnected", sensor(snap, "pir")["detail"])
        self.assertEqual(sensor(snap, "scale")["state"], "FAULT")

    def test_both_disconnected(self):
        snap = both_ok(Box(self)).add(fakes.SENSOR_FAULT, 1, 400).add(fakes.SENSOR_FAULT, 1, 401).snap()
        self.assertEqual([s["state"] for s in snap["sensors"]], ["FAULT", "FAULT"])


class Freshness(unittest.TestCase):
    def test_previous_boot_records_do_not_count(self):
        snap = Box(self).add(fakes.SENSOR_OK, 0, boot=BOOT - 1).add(fakes.SENSOR_OK, 1, boot=BOOT - 1).snap()
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})
        self.assertIn("since logicd started", sensor(snap, "pir")["detail"])

    def test_records_before_logicd_started_do_not_count(self):
        snap = Box(self).add(fakes.SENSOR_OK, 0, t_s=50.0).add(fakes.SENSOR_OK, 1, t_s=60.0).snap()
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})

    def test_unknown_boot_means_nothing_is_fresh(self):
        snap = both_ok(Box(self, boot_state=False)).snap()
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})
        self.assertIsNone(snap["boot"]["counter"])
        self.assertFalse(snap["events"][-1]["age_exact"])

    def test_gap_after_the_last_record_makes_the_state_unknown(self):
        snap = both_ok(Box(self)).add(fakes.GAP, 3, 400, seq=0).snap()
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})
        self.assertIn("lost", sensor(snap, "scale")["detail"])
        self.assertEqual((snap["log"]["gaps"], snap["log"]["lost"]), (1, 3))


class LogProblems(unittest.TestCase):
    def test_unreadable_log_is_reported_and_degrades(self):
        box = Box(self)
        snap = model.build(os.path.join(box.dir, "missing"), "bouquetd.service", box.machine)
        self.assertIn("does not exist", snap["log"]["error"])
        self.assertEqual(snap["overall"]["state"], "DEGRADED")
        self.assertEqual({s["state"] for s in snap["sensors"]}, {"UNKNOWN"})


if __name__ == "__main__":
    unittest.main()
