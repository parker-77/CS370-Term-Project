"""bouquetui.system: systemctl output, bouquetd's STATUS= text, /proc, against fakes."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

from bouquetui import system
from tests import fakes


class ParseShow(unittest.TestCase):
    def test_key_value_lines(self):
        p = system.parse_show(fakes.show_text(status="logd up, logicd starting"))
        self.assertEqual(p["ActiveState"], "active")
        self.assertEqual(p["MainPID"], "812")
        self.assertEqual(p["StatusText"], "logd up, logicd starting")

    def test_value_may_contain_equals_and_blank_lines_are_skipped(self):
        p = system.parse_show("StatusText=a=b\n\nNRestarts=3\n")
        self.assertEqual(p, {"StatusText": "a=b", "NRestarts": "3"})


class RunShow(unittest.TestCase):
    def test_missing_systemctl_is_a_source_error(self):
        def runner(*a, **kw):
            raise FileNotFoundError("systemctl")
        with self.assertRaises(system.SourceError) as cm:
            system.run_systemctl_show("bouquetd.service", runner=runner)
        self.assertIn("systemctl", str(cm.exception))

    def test_timeout_and_failure_are_source_errors(self):
        def slow(*a, **kw):
            raise subprocess.TimeoutExpired("systemctl", 2)

        def fails(*a, **kw):
            return subprocess.CompletedProcess(a, 1, "", "Failed to connect to bus")
        for runner in (slow, fails):
            with self.assertRaises(system.SourceError):
                system.run_systemctl_show("bouquetd.service", runner=runner)

    def test_asks_only_for_the_properties_it_reads(self):
        seen = {}

        def runner(cmd, **kw):
            seen["cmd"], seen["kw"] = cmd, kw
            return subprocess.CompletedProcess(cmd, 0, fakes.show_text(), "")
        props = system.run_systemctl_show("bouquetd.service", runner=runner)
        self.assertEqual(props["SubState"], "running")
        self.assertEqual(seen["cmd"][:3], ["systemctl", "show", "bouquetd.service"])
        self.assertIn("--property=" + ",".join(system.SHOW_PROPERTIES), seen["cmd"])
        self.assertTrue(seen["kw"]["timeout"] <= 2)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("systemctl"),
                         "needs a Linux machine with systemctl")
    def test_real_systemctl_never_crashes(self):
        try:
            props = system.run_systemctl_show("bouquetd.service")
        except system.SourceError:
            return  # e.g. a container without systemd
        self.assertIn("LoadState", props)


class StatusText(unittest.TestCase):
    def test_bouquetd_format(self):
        # bouquetd.c notify_status(); format pinned by tests/test_bouquetd.c
        self.assertEqual(system.parse_status_text("logd up, logicd starting, scaled restarting, pird OFFLINE"),
                         {"logd": "up", "logicd": "starting", "scaled": "restarting", "pird": "OFFLINE"})

    def test_no_children_and_junk(self):
        self.assertEqual(system.parse_status_text("no children"), {})
        self.assertEqual(system.parse_status_text("logd up, bogus, mystery up, pird sleeping"),
                         {"logd": "up", "pird": "unknown"})
        self.assertIsNone(system.parse_status_text(""))


class Proc(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.proc = fakes.FakeProc(os.path.join(self.tmp.name, "proc"), uptime_s=1000.0)

    def tearDown(self):
        self.tmp.cleanup()

    def test_process_numbers(self):
        self.proc.add(812, "bouquetd", 1, start_s=100.0, rss_kb=1200, fds=8, cpu_ticks=21)
        p = system.read_proc(self.proc.root, 812, clk_tck=100)
        self.assertEqual((p.pid, p.ppid, p.comm, p.rss_kb, p.fds), (812, 1, "bouquetd", 1200, 8))
        self.assertAlmostEqual(p.start_s, 100.0)
        self.assertAlmostEqual(p.cpu_s, 0.24)  # utime 21 + stime 3 ticks
        self.assertAlmostEqual(system.boot_seconds(self.proc.root), 1000.0)

    def test_comm_with_spaces_and_parens(self):
        self.proc.add(900, "we (ird) name", 812, start_s=5.0)
        self.assertEqual(system.read_proc(self.proc.root, 900, clk_tck=100).comm, "we (ird) name")

    def test_children_of_a_pid(self):
        self.proc.add(812, "bouquetd", 1, start_s=100.0)
        self.proc.add(815, "logd", 812, start_s=100.1)
        self.proc.add(816, "logicd", 812, start_s=100.2)
        self.proc.add(999, "sshd", 1, start_s=3.0)
        kids = system.children(self.proc.root, 812, clk_tck=100)
        self.assertEqual(sorted(k.comm for k in kids), ["logd", "logicd"])

    def test_gone_process_is_none(self):
        self.assertIsNone(system.read_proc(self.proc.root, 4242, clk_tck=100))

    @unittest.skipUnless(sys.platform.startswith("linux"), "real /proc")
    def test_real_proc_self(self):
        p = system.read_proc("/proc", os.getpid(), clk_tck=os.sysconf("SC_CLK_TCK"))
        self.assertEqual((p.pid, p.ppid), (os.getpid(), os.getppid()))
        self.assertGreater(p.rss_kb, 0)
        self.assertGreaterEqual(p.fds, 3)
        self.assertLessEqual(p.start_s, system.boot_seconds("/proc"))


if __name__ == "__main__":
    unittest.main()
