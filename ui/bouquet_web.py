#!/usr/bin/python3 -I
"""bouquet_web: the bouquet box's read-only LAN status page.

THIS FILE IS THE PRODUCT'S ONLY NETWORKING CODE (handout 10.3). It listens on
one TCP port and answers GET/HEAD for "/" (HTML) and "/status.json". It opens
no outbound connection of any kind (no cloud, no model, no DNS: see
server_bind below), and serves only clients on the LAN, checked here and again
by the kernel (IPAddressDeny/IPAddressAllow in deploy/bouquet-ui.service).

It runs as its own systemd unit, outside bouquetd's supervision, so it still
reports when the core is down (Design.md, failure row 21). It never slows the
core: one request at a time, a 5 s socket timeout, and at most one snapshot per
cache period however many browsers are open. Row 21: a self-test line at start
and an hourly heartbeat line with request counts, both to the journal.
"""
import argparse
import http.server
import ipaddress
import json
import os
import signal
import socketserver
import sys
import time
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))

from bouquetui import htmlview, logstore, model  # noqa: E402

DEFAULT_PORT = 8370
DEFAULT_ALLOW = ("127.0.0.0/8", "::1/128", "169.254.0.0/16", "fe80::/10",
                 "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "fc00::/7")
REFRESH_S = 5
CACHE_S = 2.0
HEARTBEAT_S = 3600.0


def say(line):
    sys.stderr.write("bouquet-ui: %s\n" % line)
    sys.stderr.flush()


def parse_allow(text):
    """Comma-separated CIDR list -> networks. Raises ValueError."""
    return [ipaddress.ip_network(p.strip(), strict=False) for p in text.split(",") if p.strip()]


def allowed(addr, nets):
    try:
        ip = ipaddress.ip_address(addr.split("%")[0])
    except ValueError:
        return False
    if ip.version == 6 and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    return any(ip.version == n.version and ip in n for n in nets)


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "bouquet-ui"
    sys_version = ""
    timeout = 5  # seconds per connection: a stalled client cannot hold the server

    def parse_request(self):
        if not super().parse_request():
            return False
        if not allowed(self.client_address[0], self.server.allow):
            self.server.counters["rejected"] += 1
            self.send_error(403, "LAN only", "This page is served to the local network only.")
            return False
        self.server.counters["requests"] += 1
        return True

    def log_message(self, fmt, *args):
        pass  # counted instead; the hourly heartbeat reports the numbers

    def _reply(self, body, ctype, send_body):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy",
                         "default-src 'none'; style-src 'unsafe-inline'; base-uri 'none'; "
                         "form-action 'none'; frame-ancestors 'none'")
        self.end_headers()
        if send_body:
            self.wfile.write(body)

    def _serve(self, send_body):
        path = urllib.parse.urlsplit(self.path).path
        if path not in ("/", "/status.json"):
            self.send_error(404)
            return
        try:
            snap, ui = self.server.snapshot()
            if path == "/":
                body = htmlview.page(snap, ui, self.server.refresh_s).encode("utf-8")
                ctype = "text/html; charset=utf-8"
            else:
                doc = {k: v for k, v in snap.items() if k != "all_events"}
                doc["ui"] = ui
                body = (json.dumps(doc, indent=1, sort_keys=True) + "\n").encode("utf-8")
                ctype = "application/json"
        except Exception as e:  # report, keep serving
            self.server.counters["errors"] += 1
            self.server.log("ERROR snapshot failed: %s: %s" % (type(e).__name__, e))
            self.send_error(500)
            return
        self._reply(body, ctype, send_body)

    def do_GET(self):
        self._serve(True)

    def do_HEAD(self):
        self._serve(False)


class StatusServer(http.server.HTTPServer):
    def __init__(self, address, data_dir, unit, machine, allow, refresh_s=REFRESH_S, cache_s=CACHE_S,
                 heartbeat_s=HEARTBEAT_S, max_records=logstore.DEFAULT_MAX_RECORDS, log=say):
        self.data_dir, self.unit, self.machine, self.allow = data_dir, unit, machine, allow
        self.refresh_s, self.cache_s, self.heartbeat_s, self.max_records = refresh_s, cache_s, heartbeat_s, max_records
        self.log = log
        self.counters = {"requests": 0, "rejected": 0, "errors": 0}
        self.started = time.monotonic()
        self.next_beat = self.started + heartbeat_s
        self._snap, self._snap_at = None, 0.0
        super().__init__(address, Handler)

    def server_bind(self):
        # HTTPServer.server_bind() would call socket.getfqdn(), which can send a
        # DNS query: an outbound call this product must not make.
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]

    def ui_numbers(self):
        return dict(self.counters, uptime_s=time.monotonic() - self.started)

    def snapshot(self):
        now = time.monotonic()
        if self._snap is None or now - self._snap_at >= self.cache_s:
            self._snap = model.build(self.data_dir, self.unit, self.machine, max_records=self.max_records)
            self._snap_at = now
        return self._snap, self.ui_numbers()

    def service_actions(self):  # called by serve_forever() every poll interval
        now = time.monotonic()
        if now >= self.next_beat:
            self.next_beat = now + self.heartbeat_s
            c = self.counters
            self.log("INFO heartbeat: alive uptime=%ds requests=%d rejected=%d errors=%d rss=%s"
                     % (now - self.started, c["requests"], c["rejected"], c["errors"], _own_rss()))


def _own_rss():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return line.split()[1] + "kB"
    except OSError:
        pass
    return "?"


def self_test(srv):
    """One snapshot at start, so a permission or path problem shows in the journal at once."""
    snap = model.build(srv.data_dir, srv.unit, srv.machine, max_records=srv.max_records)
    core, log, boot = snap["core"], snap["log"], snap["boot"]
    parts = ["systemd %s" % (core["error"] or "ok (%s %s)" % (core["unit"], core["active_state"])),
             "log %s" % (log["error"] or "ok (%d records)" % log["records"]),
             "boot.state %s" % ("ok" if boot["counter"] is not None else boot["note"])]
    bad = core["error"] or log["error"] or boot["counter"] is None
    srv.log("%s self-test: %s" % ("WARN" if bad else "INFO", "; ".join(parts)))


def main(argv=None):
    p = argparse.ArgumentParser(prog="bouquet_web", description="Read-only LAN status page.")
    p.add_argument("--bind", default="0.0.0.0", help="IPv4 address to listen on (default %(default)s)")
    p.add_argument("--port", type=int, default=DEFAULT_PORT, help="TCP port (default %(default)s)")
    p.add_argument("--allow", default=",".join(DEFAULT_ALLOW),
                   help="clients served, comma-separated CIDRs; keep in sync with IPAddressAllow= in the unit")
    p.add_argument("--data-dir", default=model.LIVE_DATA_DIR)
    p.add_argument("--unit", default="bouquetd.service")
    args = p.parse_args(argv)
    try:
        allow = parse_allow(args.allow)
    except ValueError as e:
        p.error("--allow: %s" % e)

    from bouquetui.system import Machine
    try:
        srv = StatusServer((args.bind, args.port), args.data_dir, args.unit, Machine(), allow)
    except OSError as e:
        say("ERROR cannot listen on %s:%d: %s" % (args.bind, args.port, e))
        return 1

    def stop(signum, frame):
        raise SystemExit(0)
    signal.signal(signal.SIGTERM, stop)
    say("INFO up: http://%s:%d/ (read-only), data %s, serving %s" % (args.bind, args.port, args.data_dir, args.allow))
    try:
        self_test(srv)
        srv.serve_forever(poll_interval=0.5)
    except (SystemExit, KeyboardInterrupt):
        say("INFO stopping")
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
