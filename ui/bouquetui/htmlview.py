"""The LAN status page: one self-contained HTML document, no JavaScript, no
external resources (it must work on a LAN with no internet). Every value from a
snapshot is escaped."""
from html import escape

from . import textview

COLORS = {"OK": "#1b7a35", "DEGRADED": "#a36200", "CORE DOWN": "#b3261e", "UNKNOWN": "#555"}
CELL = {"OK": "ok", "up": "ok", "FAULT": "bad", "DOWN": "bad", "down": "bad", "OFFLINE": "bad",
        "restarting": "warn", "starting": "warn", "UNKNOWN": "warn", "unknown": "warn"}

CSS = """
body{font:15px/1.4 system-ui,sans-serif;margin:0;background:#f6f6f4;color:#1d1d1b}
header{color:#fff;padding:12px 16px}header h1{margin:0;font-size:22px}
main{padding:8px 16px 24px;max-width:1100px}h2{font-size:16px;margin:18px 0 6px}
table{border-collapse:collapse;background:#fff;width:100%}td,th{border:1px solid #ddd;padding:4px 8px;text-align:left;vertical-align:top}
th{background:#eee}.ok{color:#1b7a35;font-weight:600}.bad{color:#b3261e;font-weight:700}.warn{color:#a36200;font-weight:600}
.alert td{background:#fff1ef}.note{color:#555;font-size:13px}.banner{background:#b3261e;color:#fff;padding:6px 16px;font-weight:700}
code{font-size:13px}
"""


def _state(word):
    return '<span class="%s">%s</span>' % (CELL.get(word, ""), escape(str(word)))


def _row(cells, cls=""):
    return "<tr%s>%s</tr>" % (' class="%s"' % cls if cls else "", "".join("<td>%s</td>" % c for c in cells))


def _table(head, rows):
    return "<table><tr>%s</tr>%s</table>" % ("".join("<th>%s</th>" % escape(h) for h in head), "".join(rows))


def page(snap, ui, refresh_s):
    o = snap["overall"]
    out = ["<!doctype html><html lang=en><head><meta charset=utf-8>",
           '<meta name=viewport content="width=device-width,initial-scale=1">',
           '<meta http-equiv="refresh" content="%d">' % refresh_s,
           "<title>Bouquet box: %s</title><style>%s</style></head><body>" % (escape(o["state"]), CSS),
           '<header style="background:%s"><h1>Bouquet box: %s</h1>%s</header>'
           % (COLORS.get(o["state"], "#555"), escape(o["state"]),
              "".join("<div>%s</div>" % escape(r) for r in o["reasons"]))]
    if not snap["source"]["live"]:
        out.append('<div class=banner>%s</div>' % escape(textview.source_line(snap)))
    out.append("<main><p class=note>Read-only view, %s. Refreshes every %d s. %s</p>"
               % (escape(snap["generated"]["time"]), refresh_s, escape(textview.source_line(snap))))
    out.append("<h2>Core</h2><p>%s</p>" % escape(textview.core_line(snap["core"])[9:]))

    procs = [snap["core"]["proc"]] + snap["daemons"]
    out.append("<h2>Daemons</h2>" + _table(
        ["process", "state", "pid", "uptime", "RSS", "fds", "CPU"],
        [_row([escape(d["name"]), _state(d["state"]), escape(str(d["pid"] or "-")),
               escape(textview.duration(d["uptime_s"])), escape(textview.mb(d["rss_kb"])),
               escape("n/a" if d["pid"] and d["fds"] is None else str(d["fds"] if d["fds"] is not None else "-")),
               escape("-" if d["cpu_s"] is None else "%.2f s" % d["cpu_s"])]) for d in procs]))

    out.append("<h2>Sensors</h2>" + _table(
        ["sensor", "state", "why"],
        [_row(["%s<br><span class=note>%s</span>" % (escape(s["name"]), escape(s["what"])),
               _state(s["state"]), escape(s["detail"])]) for s in snap["sensors"]]))

    out.append("<h2>Recent events</h2>")
    if snap["events"]:
        out.append(_table(["time", "age", "boot", "seq", "type", "detail"],
                          [_row([escape(e["time"]), escape(textview.age(e)), str(e["boot"]), str(e["seq"]),
                                 escape(e["type"]), escape(e["detail"])], "alert" if e["alert"] else "")
                           for e in reversed(snap["events"])]))
        out.append("<p class=note>Newest first. Highlighted rows are alerts. Age with ~ comes from the "
                   "wall clock (another boot); without, from CLOCK_MONOTONIC.</p>")
    else:
        out.append("<p>No records in the event log.</p>")

    log, dk, boot = snap["log"], snap["disk"], snap["boot"]
    c = snap["counts"]["this_boot"]
    nums = [("log", "cannot read: %s" % log["error"] if log["error"] else
             "%d segments, %.1f KB; read %d records%s; newest seq %s; damaged %d; gaps %d (%d events lost); "
             "recoveries %d" % (log["segments"], log["bytes"] / 1024.0, log["records"],
                                " (limit reached)" if log["limited"] else "", log["newest_seq"], log["damaged"],
                                log["gaps"], log["lost"], log["recoveries"])),
            ("boot", "counter %d" % boot["counter"] if boot["counter"] is not None else "unknown: %s" % boot["note"]),
            ("disk", "cannot read: %s" % dk["error"] if dk["error"] else
             "%.1f%% used, %.1f MB free" % (dk["used_pct"], dk["free"] / 1e6)),
            ("this boot", "unknown" if c is None else
             "deposits %d, weight removed %d, added %d, PAID %d, UNPAID %d, UNKNOWN %d, DONATION %d, faults %d"
             % (c["DEPOSIT"], c["weight_removed"], c["weight_added"], c["PAID"], c["UNPAID"], c["UNKNOWN"],
                c["DONATION"], c["SENSOR_FAULT"])),
            ("this page", "up %s; requests %d, rejected (not LAN) %d, errors %d"
             % (textview.duration(ui["uptime_s"]), ui["requests"], ui["rejected"], ui["errors"]))]
    out.append("<h2>Heartbeat numbers</h2>" + _table(["", ""], [_row([escape(k), escape(v)]) for k, v in nums]))
    out.append("<p class=note>Same data as <code>bouquetctl status|events|health</code> and "
               "<a href=\"/status.json\">/status.json</a>.</p></main></body></html>")
    return "".join(out)
