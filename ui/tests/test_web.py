"""bouquet_web: the LAN page, served on 127.0.0.1 with a random port during the test."""
import http.client
import ipaddress
import json
import socket
import threading
import unittest
from unittest import mock

import bouquet_web
from tests import fakes
from tests.test_model import Box, both_ok


class Allowlist(unittest.TestCase):
    def test_lan_and_loopback_only(self):
        nets = bouquet_web.parse_allow(",".join(bouquet_web.DEFAULT_ALLOW))
        for ok in ("192.168.1.20", "10.1.2.3", "172.16.5.4", "169.254.7.7", "127.0.0.1", "::1", "fe80::1", "fd00::5"):
            self.assertTrue(bouquet_web.allowed(ok, nets), ok)
        for bad in ("8.8.8.8", "129.82.1.1", "172.32.0.1", "2001:db8::1", "not-an-ip", ""):
            self.assertFalse(bouquet_web.allowed(bad, nets), bad)

    def test_ipv4_mapped_ipv6(self):
        nets = bouquet_web.parse_allow("192.168.0.0/16")
        self.assertTrue(bouquet_web.allowed("::ffff:192.168.1.2", nets))

    def test_bad_allow_list(self):
        with self.assertRaises(ValueError):
            bouquet_web.parse_allow("192.168.0.0/33")


class Served(unittest.TestCase):
    def start(self, box, allow=bouquet_web.DEFAULT_ALLOW, cache_s=2.0, heartbeat_s=3600.0):
        box.write()
        srv = bouquet_web.StatusServer(("127.0.0.1", 0), box.dir, "bouquetd.service", box.machine,
                                       bouquet_web.parse_allow(",".join(allow)), cache_s=cache_s,
                                       heartbeat_s=heartbeat_s, log=self.logged.append)
        t = threading.Thread(target=srv.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        t.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(t.join, 5)
        self.addCleanup(srv.shutdown)
        return srv

    def setUp(self):
        self.logged = []

    def get(self, srv, path, method="GET"):
        c = http.client.HTTPConnection("127.0.0.1", srv.server_address[1], timeout=5)
        try:
            c.request(method, path)
            r = c.getresponse()
            return r.status, dict(r.getheaders()), r.read()
        finally:
            c.close()

    def test_page_shows_the_fault(self):
        box = both_ok(Box(self, status="logd up, logicd up, scaled restarting, pird up"))
        srv = self.start(box.add(fakes.SENSOR_FAULT, 201, 400))
        status, headers, body = self.get(srv, "/")
        self.assertEqual(status, 200)
        self.assertTrue(headers["Content-Type"].startswith("text/html"))
        self.assertIn("default-src 'none'", headers["Content-Security-Policy"])
        self.assertEqual(headers["Cache-Control"], "no-store")
        page = body.decode()
        for text in ("DEGRADED", "FAULT", "no HX711 data", "scaled", "restarting", "NOT the live log",
                     'http-equiv="refresh"'):
            self.assertIn(text, page)
        self.assertNotIn("<script", page)

    def test_json_and_head_and_404_and_post(self):
        srv = self.start(both_ok(Box(self)))
        status, headers, body = self.get(srv, "/status.json?x=1")
        self.assertEqual(status, 200)
        doc = json.loads(body)
        self.assertEqual(doc["overall"]["state"], "OK")
        self.assertEqual(doc["ui"]["requests"], 1)
        status, headers, body = self.get(srv, "/", method="HEAD")
        self.assertEqual((status, body), (200, b""))
        self.assertGreater(int(headers["Content-Length"]), 0)
        self.assertEqual(self.get(srv, "/etc/passwd")[0], 404)
        self.assertEqual(self.get(srv, "/", method="POST")[0], 501)
        self.assertEqual(self.get(srv, "/", method="DELETE")[0], 501)

    def test_core_down_page(self):
        srv = self.start(both_ok(Box(self, active="failed", sub="failed", procs=False)))
        page = self.get(srv, "/")[2].decode()
        self.assertIn("CORE DOWN", page)
        self.assertNotIn(">up<", page)

    def test_client_outside_the_allowlist_gets_403(self):
        srv = self.start(both_ok(Box(self)), allow=("192.168.0.0/16",))
        status, _, body = self.get(srv, "/")
        self.assertEqual(status, 403)
        self.assertNotIn(b"bouquetd", body)
        self.assertEqual(srv.counters["rejected"], 1)

    def test_at_most_one_snapshot_per_cache_period(self):
        box = both_ok(Box(self))
        srv = self.start(box, cache_s=60.0)
        for _ in range(5):
            self.get(srv, "/")
        self.assertEqual(box.machine.show_calls, 1)

    def test_status_text_is_escaped(self):
        srv = self.start(Box(self, status="<script>alert(1)</script> up"))
        self.assertNotIn(b"<script>", self.get(srv, "/")[2])

    def test_heartbeat_counts_requests(self):
        srv = self.start(both_ok(Box(self)), heartbeat_s=0.0)
        self.get(srv, "/")
        srv.service_actions()
        beats = [l for l in self.logged if "heartbeat:" in l]
        self.assertTrue(beats)
        self.assertIn("requests=", beats[-1])
        self.assertIn("rejected=", beats[-1])

    def test_snapshot_failure_is_500_not_a_crash(self):
        box = both_ok(Box(self))
        srv = self.start(box)
        with mock.patch.object(bouquet_web.model, "build", side_effect=RuntimeError("boom")):
            self.assertEqual(self.get(srv, "/")[0], 500)
        self.assertEqual(self.get(srv, "/")[0], 200)
        self.assertEqual(srv.counters["errors"], 1)


class NoNetworkLookups(unittest.TestCase):
    def test_bind_does_not_resolve_names(self):
        # HTTPServer.server_bind() calls socket.getfqdn(), which can send a DNS query
        box = Box(self)
        with mock.patch.object(socket, "getfqdn", side_effect=AssertionError("DNS lookup")):
            srv = bouquet_web.StatusServer(("127.0.0.1", 0), box.dir, "bouquetd.service", box.machine,
                                           bouquet_web.parse_allow("127.0.0.0/8"), log=lambda s: None)
            srv.server_close()


if __name__ == "__main__":
    unittest.main()
