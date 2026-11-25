#!/usr/bin/python3 -I
"""bouquetctl: read-only queries over the bouquet box's own state.

Run on the Pi (installed by `sudo make install-ui`). It reads what the core
already writes and never changes anything; no networking here.
"""
import argparse
import contextlib
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))

from bouquetui import logstore, model, textview  # noqa: E402

EXIT_OK, EXIT_DEGRADED, EXIT_CORE_DOWN, EXIT_USAGE, EXIT_NO_LOG = 0, 1, 2, 3, 4
STATUS_EXIT = {"OK": EXIT_OK, "DEGRADED": EXIT_DEGRADED, "UNKNOWN": EXIT_DEGRADED, "CORE DOWN": EXIT_CORE_DOWN}
ALERTS = ("UNPAID", "UNKNOWN", "SENSOR_FAULT", "GAP", "RECOVERY")

EPILOG = """\
verbs:
  status   one screen: core (bouquetd.service as systemd sees it), each daemon as
           bouquetd reports it, each sensor (OK, FAULT, DOWN, UNKNOWN, with the
           reason and the log record behind it), the last verdict
  events   the newest N records of logd's event log, oldest first: takes and
           restocks (weight removed/added), deposits, verdicts, sensor faults,
           gaps, recoveries; "!" marks an alert (UNPAID, UNKNOWN, SENSOR_FAULT,
           GAP, RECOVERY); AGE with "~" is from the wall clock (other boot)
  health   heartbeat numbers: pid, uptime, RSS, fds, CPU per process; systemd
           restarts; log size, damage, gaps; disk use; event counts this boot

sensor states (first match wins): UNKNOWN if the core is down or logicd is not
up; FAULT if logicd's newest record about the sensor this boot is a fault; DOWN
if its daemon is not up; OK if that record is SENSOR_OK with no gap after it;
otherwise UNKNOWN. Records older than logicd's start do not count: logicd holds
both sensors in doubt when it starts.

exit codes:
  0  ok; for status: core up, every supervised daemon up, both sensors OK
  1  status: degraded or unknown (core starting, a daemon or sensor not OK)
  2  status: core down (bouquetd.service not active)
  3  bad usage (the daemons use 3 too)
  4  the event log could not be read (events, health)
"""


class Parser(argparse.ArgumentParser):
    def error(self, message):  # argparse exits 2; bad usage is 3 in this project
        self.print_usage(sys.stderr)
        self.exit(EXIT_USAGE, "%s: error: %s\n" % (self.prog, message))


def positive(text):
    try:
        n = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError("not a number: %r" % text)
    if not 1 <= n <= 10_000_000:
        raise argparse.ArgumentTypeError("must be 1..10000000: %r" % text)
    return n


def types(text):
    names = [t.strip().upper() for t in text.split(",") if t.strip()]
    bad = [t for t in names if t not in logstore.TYPES_BY_NAME]
    if bad or not names:
        raise argparse.ArgumentTypeError("unknown record type %s (known: %s)"
                                         % (",".join(bad), ",".join(logstore.TYPES_BY_NAME)))
    return names


def build_parser():
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--data-dir", default=model.LIVE_DATA_DIR, help="logd's directory (default %(default)s)")
    common.add_argument("--unit", default="bouquetd.service", help="systemd unit of the core (default %(default)s)")
    common.add_argument("--max-records", type=positive, default=logstore.DEFAULT_MAX_RECORDS,
                        help="read at most the newest N records of the log (default %(default)s)")
    common.add_argument("--json", action="store_true", help="print JSON instead of text")
    p = Parser(prog="bouquetctl", description="Read-only queries over the bouquet box's state.",
               epilog=EPILOG, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="verb", metavar="{status,events,health}", parser_class=Parser)
    sub.required = True
    sub.add_parser("status", parents=[common], help="core, daemons, sensors, last verdict")
    ev = sub.add_parser("events", parents=[common], help="newest records of the event log")
    ev.add_argument("-n", "--count", type=positive, default=20, help="newest N matching records (default 20)")
    ev.add_argument("--type", type=types, help="only these record types, comma separated")
    ev.add_argument("--alerts", action="store_true", help="only alerts: " + ",".join(ALERTS))
    sub.add_parser("health", parents=[common], help="heartbeat numbers")
    return p


def main(argv=None, machine=None, out=None, err=None):
    out = out or sys.stdout
    err = err or sys.stderr
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            args = build_parser().parse_args(argv)
    except SystemExit as e:
        return e.code if isinstance(e.code, int) else EXIT_USAGE
    if machine is None:
        from bouquetui.system import Machine
        machine = Machine()
    snap = model.build(args.data_dir, args.unit, machine, max_records=args.max_records)
    dump = lambda doc: out.write(json.dumps(doc, indent=1, sort_keys=True) + "\n")  # noqa: E731

    if args.verb == "status":
        keys = ("generated", "source", "overall", "core", "daemons", "sensors", "boot", "last_verdict")
        if args.json:
            dump({k: snap[k] for k in keys})
        else:
            out.write(textview.status(snap))
        return STATUS_EXIT[snap["overall"]["state"]]

    if snap["log"]["error"]:
        err.write("bouquetctl: event log: %s\n" % snap["log"]["error"])
        return EXIT_NO_LOG
    if args.verb == "events":
        wanted = set(args.type or []) | (set(ALERTS) if args.alerts else set())
        rows = [r for r in snap["all_events"] if not wanted or r["type"] in wanted][-args.count:]
        if args.json:
            dump({"generated": snap["generated"], "source": snap["source"], "log": snap["log"], "events": rows})
        else:
            out.write(textview.events(rows, snap))
        return EXIT_OK

    if args.json:
        dump({k: snap[k] for k in ("generated", "source", "core", "daemons", "log", "boot", "counts", "disk")})
    else:
        out.write(textview.health(snap))
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
