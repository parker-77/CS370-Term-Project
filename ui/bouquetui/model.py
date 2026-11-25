"""One snapshot of the box: what the interface reports, and exactly why.

build() combines systemd's view of bouquetd, /proc, boot.state and the event
log into a plain dict (JSON-ready) that both bouquetctl and the LAN page render.
The rules, in the order they are applied:

Core (systemd's view of bouquetd.service)
    UP        ActiveState is active (or reloading)
    STARTING  activating/start*: bouquetd runs but has not sent READY=1
    DOWN      anything else: failed, inactive, stopping, waiting to auto-restart,
              not installed
    UNKNOWN   systemctl could not be asked
  bouquetd's STATUS= text is used only while the core is UP or STARTING;
  systemd keeps the last text after bouquetd dies, so when the core is DOWN
  every daemon is reported "down", never the stale text.

Sensors (pir = pird, logicd source 0; scale = scaled, source 1); first match wins
    UNKNOWN   the core is down, or logicd is not up (nobody judges the sensors)
    FAULT     the newest fresh record says logicd faulted the sensor
    DOWN      the sensor's daemon is not up (starting, restarting, OFFLINE, off)
    OK        the newest fresh record is SENSOR_OK and no GAP follows it
    UNKNOWN   otherwise: no fresh record, events lost, or a disconnect the log
              cannot attribute
  "Fresh" means stamped with the current boot counter and not older than
  logicd's process start: logicd silently holds both sensors in doubt when it
  starts, so older records no longer say what it believes.

  logicd logs a sensor record only on a transition (update_fault() in
  logicd.c). Its SENSOR_FAULT for a dropped connection (value 1) does not name
  the sensor, so it is replayed with that rule: it belongs to whichever sensor
  was OK; if both were, the next record settles it (an OK is logged only for a
  sensor that was faulted; a named fault only for one that was OK).

Nothing here re-applies logicd's thresholds or windows: weight changes are
shown raw and verdicts are logicd's own. That logic stays in the core.
"""
import os
import shutil
import time

from . import logstore as L
from .system import DAEMONS, SourceError, boot_seconds, children, parse_status_text, read_proc

LIVE_DATA_DIR = "/var/lib/bouquet"
EVENTS_SHOWN = 20

ALERT_TYPES = (L.UNPAID, L.UNKNOWN, L.SENSOR_FAULT, L.GAP, L.RECOVERY)

# SENSOR_FAULT values: logicd_config.h and sensord_common.h
FAULT_DISCONNECT = 1      # LOGICD_FAULT_DISCONNECT: the connection dropped; sensor not named
FAULT_PIR_STUCK = 101     # BQ_FAULT_PIR_STUCK
FAULT_SCALE_NO_DATA = 201  # BQ_FAULT_SCALE_NO_DATA


class Sensor:
    def __init__(self, name, source, daemon, what, reasons):
        self.name, self.source, self.daemon, self.what, self.reasons = name, source, daemon, what, reasons


SENSORS = (
    Sensor("pir", 0, "pird", "deposit sensor (PIR in the cash box)", {FAULT_PIR_STUCK: "PIR stuck active"}),
    Sensor("scale", 1, "scaled", "shelf scale (load cell + HX711)", {FAULT_SCALE_NO_DATA: "no HX711 data"}),
)
_BY_SOURCE = {s.source: s for s in SENSORS}
_BY_REASON = {r: s for s in SENSORS for r in s.reasons}


def fault_text(value):
    if value == FAULT_DISCONNECT:
        return "a sensor disconnected from logicd (logicd does not record which)"
    s = _BY_REASON.get(value)
    if s:
        return "%s: %s (reason %d)" % (s.name, s.reasons[value], value)
    return "sensor fault, reason %d" % value


def describe(r):
    """One line saying what a record means."""
    t, v = r.type, r.value
    if t == L.DEPOSIT:
        return "deposit" + (", beam broken %d ms" % v if v > 0 else "")
    if t == L.WEIGHT_DELTA:
        return "weight %s %d g" % ("removed" if v < 0 else "added", abs(v))
    if t == L.SENSOR_FAULT:
        return fault_text(v)
    if t == L.SENSOR_OK:
        s = _BY_SOURCE.get(v)
        return "%s OK" % (s.name if s else "sensor %d" % v)
    if t == L.PAID:
        return "PAID: %d g taken, matched to a deposit" % v
    if t == L.UNPAID:
        return "UNPAID: %d g taken, no deposit in the window" % v
    if t == L.UNKNOWN:
        return "UNKNOWN: %d g taken, not judged (a sensor was in doubt or too many open takes)" % v
    if t == L.DONATION:
        return "DONATION: a deposit with no take"
    if t == L.GAP:
        return "%d log events lost (sequence gap)" % v
    if t == L.RECOVERY:
        return "logd restarted after an abrupt stop (%d damaged records skipped)" % v
    if t == L.SHUTDOWN:
        return "logd shut down cleanly"
    return "type %d value %d" % (t, v)


def local_time(wall_s):
    return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(wall_s))


# ---- core and daemons -------------------------------------------------------

def core_state(machine, unit, now_mono_ns):
    core = {"unit": unit, "state": "UNKNOWN", "error": None, "active_state": None, "sub_state": None,
            "main_pid": None, "n_restarts": None, "for_s": None, "status_text": None, "why": None}
    try:
        p = machine.systemd_show(unit)
    except SourceError as e:
        core["error"] = str(e)
        core["why"] = "cannot ask systemd about %s: %s" % (unit, e)
        return core
    load, active, sub = p.get("LoadState", ""), p.get("ActiveState", ""), p.get("SubState", "")
    core.update(active_state=active, sub_state=sub, status_text=p.get("StatusText", ""))
    for key, field in (("MainPID", "main_pid"), ("NRestarts", "n_restarts")):
        if p.get(key, "").isdigit():
            core[field] = int(p[key])
    since = p.get("StateChangeTimestampMonotonic", "")
    if since.isdigit() and int(since) > 0:
        core["for_s"] = max(0.0, (now_mono_ns - int(since) * 1000) / 1e9)
    if load != "loaded":
        core["state"], core["why"] = "DOWN", "%s is not installed (LoadState=%s)" % (unit, load or "?")
    elif active in ("active", "reloading"):
        core["state"] = "UP"
    elif active == "activating" and sub.startswith("start"):
        core["state"], core["why"] = "STARTING", "bouquetd is starting"
    else:
        core["state"], core["why"] = "DOWN", "%s is %s (%s): nothing is watching the box" % (unit, active, sub)
    return core


def _proc_row(name, state, proc, uptime_now):
    row = {"name": name, "state": state, "pid": None, "uptime_s": None, "rss_kb": None,
           "fds": None, "cpu_s": None}
    if proc:
        row.update(pid=proc.pid, rss_kb=proc.rss_kb, fds=proc.fds, cpu_s=proc.cpu_s,
                   uptime_s=None if uptime_now is None else max(0.0, uptime_now - proc.start_s))
    return row


def daemon_rows(core, machine):
    """bouquetd's children with the supervisor's word for each, plus /proc numbers."""
    procs, bouquetd, uptime_now = {}, None, None
    if core["state"] in ("UP", "STARTING") and core["main_pid"]:
        try:
            uptime_now = boot_seconds(machine.proc_root)
        except (OSError, ValueError, IndexError):
            uptime_now = None
        bouquetd = read_proc(machine.proc_root, core["main_pid"], machine.clk_tck)
        for p in children(machine.proc_root, core["main_pid"], machine.clk_tck):
            procs.setdefault(p.comm, p)
    if core["state"] == "UNKNOWN":
        states = {n: "unknown" for n in DAEMONS}
    elif core["state"] == "DOWN":
        states = {n: "down" for n in DAEMONS}
    else:
        told = parse_status_text(core["status_text"] or "")
        if told is None:
            states = {n: "unknown" for n in DAEMONS}  # bouquetd has not sent STATUS= yet
        else:
            states = {n: told.get(n, "off") for n in DAEMONS}
    rows = [_proc_row(n, states[n], procs.get(n), uptime_now) for n in DAEMONS]
    core["proc"] = _proc_row("bouquetd", core["state"].lower(), bouquetd, uptime_now)
    return rows, procs


# ---- boot and records -------------------------------------------------------

def current_boot(data_dir, machine):
    """The boot counter logd stamps on records now, if logd has run this boot."""
    state = L.read_boot_state(os.path.join(data_dir, "boot.state"))
    if state is None:
        return {"counter": None, "note": "boot.state missing or unreadable"}
    try:
        with open(machine.boot_id_path, "r") as f:
            kernel = f.read().strip()
    except OSError:
        return {"counter": None, "note": "cannot read the kernel boot id"}
    if state[1] != kernel:
        return {"counter": None, "note": "logd has not started this boot (boot.state is from boot %d)" % state[0]}
    return {"counter": state[0], "note": None}


def record_dict(r, boot, now_mono_ns, now_wall):
    exact = boot is not None and r.boot_id == boot
    age = (now_mono_ns - r.mono_ns) / 1e9 if exact else now_wall - r.wall_s
    return {"seq": r.seq, "type": r.type_name, "value": r.value, "boot": r.boot_id,
            "mono_ns": r.mono_ns, "wall_s": r.wall_s, "time": local_time(r.wall_s),
            "age_s": max(0.0, age), "age_exact": exact, "detail": describe(r),
            "alert": r.type in ALERT_TYPES, "segment": r.segment, "index": r.index}


def counts(records):
    c = {L.TYPE_NAMES[t]: 0 for t in (L.DEPOSIT, L.PAID, L.UNPAID, L.UNKNOWN, L.DONATION,
                                       L.SENSOR_FAULT, L.SENSOR_OK, L.GAP, L.RECOVERY)}
    c["weight_removed"] = c["weight_added"] = 0
    for r in records:
        if r.type == L.WEIGHT_DELTA:
            c["weight_removed" if r.value < 0 else "weight_added"] += 1
        elif r.type_name in c:
            c[r.type_name] += 1
    return c


# ---- sensors ----------------------------------------------------------------

def replay_sensors(fresh):
    """logicd's sensor transitions since it started, from its fresh records.

    Returns {name: (state, record, note)} with state OK, FAULT or DOUBT."""
    st = {s.name: ["DOUBT", None, None] for s in SENSORS}   # logicd starts with both in doubt
    pending = None   # (disconnect record, both states before it) while unattributed
    for r in fresh:
        if r.type == L.SENSOR_OK and r.value in _BY_SOURCE:
            s = _BY_SOURCE[r.value].name
            if pending:   # an OK is logged only for a faulted sensor: the disconnect was s's
                other = _other(s)
                st[other] = pending[1][other]
                pending = None
            st[s] = ["OK", r, None]
        elif r.type == L.SENSOR_FAULT and r.value in _BY_REASON:
            s = _BY_REASON[r.value].name
            if pending:   # a named fault is logged only for an OK sensor: the disconnect was the other's
                st[_other(s)] = ["FAULT", pending[0], "disconnected from logicd"]
                pending = None
            st[s] = ["FAULT", r, None]
        elif r.type == L.SENSOR_FAULT:
            ok = [n for n, v in st.items() if v[0] == "OK"]
            if pending:   # the second one takes the sensor that was still OK
                for n in st:
                    st[n] = ["FAULT", r, "disconnected from logicd (both sensors)"]
                pending = None
            elif len(ok) == 1:
                st[ok[0]] = ["FAULT", r, "disconnected from logicd"]
            elif len(ok) == 2:
                pending = (r, {n: list(v) for n, v in st.items()})
                for n in st:
                    st[n] = ["DOUBT", r, "a sensor disconnected at %s and logicd does not record which"
                             % local_time(r.wall_s)]
        elif r.type == L.GAP:
            for n in st:
                if st[n][0] != "DOUBT" or st[n][1] is not None:
                    st[n] = ["DOUBT", st[n][1], "%d log events were lost after the last record about it" % r.value]
    return {n: tuple(v) for n, v in st.items()}


def _other(name):
    return "scale" if name == "pir" else "pir"


def _when(r):
    return "at %s, log seq %d" % (local_time(r.wall_s), r.seq)


def sensor_rows(core, daemons, procs, scan, boot):
    states = {d["name"]: d["state"] for d in daemons}
    logicd = procs.get("logicd")
    start_ns = int(logicd.start_s * 1e9) if logicd else 0
    fresh = []
    if boot["counter"] is not None:
        fresh = [r for r in scan.records if r.boot_id == boot["counter"] and r.mono_ns >= start_ns]
    replay = replay_sensors(fresh)
    rows = []
    for s in SENSORS:
        state, rec, note = replay[s.name]
        daemon_state = states.get(s.daemon, "unknown")
        if core["state"] == "DOWN":
            out = ("UNKNOWN", "the core is down: nothing reads this sensor")
        elif core["state"] == "UNKNOWN":
            out = ("UNKNOWN", "the core's state is unknown (%s)" % core["error"])
        elif scan.error:
            out = ("UNKNOWN", "the event log cannot be read: %s" % scan.error)
        elif states.get("logicd") != "up":
            out = ("UNKNOWN", "logicd is %s: nobody judges sensor input" % states.get("logicd"))
        elif state == "FAULT":
            what = note or describe(rec)
            out = ("FAULT", "%s %s; %s is %s" % (what, _when(rec), s.daemon, daemon_state))
        elif daemon_state != "up":
            out = ("DOWN", "%s is %s (supervisor)" % (s.daemon, daemon_state))
        elif state == "OK":
            out = ("OK", "since %s" % _when(rec)[3:])
        elif note:
            out = ("UNKNOWN", note)
        elif boot["counter"] is None:
            out = ("UNKNOWN", "cannot tell which records are from this boot: %s" % boot["note"])
        else:
            out = ("UNKNOWN", "no record about it since logicd started "
                              "(logicd holds a sensor in doubt until it reports OK)")
        rows.append({"name": s.name, "daemon": s.daemon, "what": s.what, "state": out[0],
                     "detail": out[1], "record": None if rec is None else {"seq": rec.seq, "type": rec.type_name,
                                                                             "value": rec.value, "time": local_time(rec.wall_s)}})
    return rows


# ---- the snapshot -----------------------------------------------------------

def disk(data_dir):
    try:
        u = shutil.disk_usage(data_dir)
    except OSError as e:
        return {"path": data_dir, "error": L.describe_os_error(e)}
    return {"path": data_dir, "total": u.total, "used": u.used, "free": u.free,
            "used_pct": 100.0 * u.used / u.total if u.total else 0.0, "error": None}


def overall(core, daemons, sensors, scan):
    if core["state"] == "DOWN":
        return {"state": "CORE DOWN", "reasons": [core["why"]]}
    if core["state"] == "UNKNOWN":
        return {"state": "UNKNOWN", "reasons": [core["why"]]}
    reasons = [core["why"]] if core["state"] == "STARTING" else []
    reasons += ["%s is %s" % (d["name"], d["state"]) for d in daemons if d["state"] not in ("up", "off")]
    reasons += ["%s: %s" % (s["name"], s["state"]) for s in sensors if s["state"] != "OK"]
    if scan.error:
        reasons.append("event log: %s" % scan.error)
    return {"state": "DEGRADED" if reasons else "OK", "reasons": reasons}


def build(data_dir, unit, machine, max_records=L.DEFAULT_MAX_RECORDS, live_dir=LIVE_DATA_DIR,
          events_shown=EVENTS_SHOWN):
    now_mono, now_wall = machine.mono_ns(), machine.wall_s()
    core = core_state(machine, unit, now_mono)
    daemons, procs = daemon_rows(core, machine)
    boot = current_boot(data_dir, machine)
    scan = L.read_log(data_dir, max_records)
    sensors = sensor_rows(core, daemons, procs, scan, boot)
    recs = [record_dict(r, boot["counter"], now_mono, now_wall) for r in scan.records]
    verdicts = [d for d in recs if d["type"] in ("PAID", "UNPAID", "UNKNOWN", "DONATION")]
    gaps = [r for r in scan.records if r.type == L.GAP]
    this_boot = None
    if boot["counter"] is not None:
        this_boot = counts([r for r in scan.records if r.boot_id == boot["counter"]])
    return {
        "generated": {"wall_s": now_wall, "time": local_time(now_wall)},
        "source": {"data_dir": data_dir,
                   "live": os.path.normpath(data_dir) == os.path.normpath(live_dir)},
        "overall": overall(core, daemons, sensors, scan),
        "core": core,
        "daemons": daemons,
        "sensors": sensors,
        "boot": boot,
        "events": recs[-events_shown:] if events_shown else [],
        "all_events": recs,
        "last_verdict": verdicts[-1] if verdicts else None,
        "log": {"dir": data_dir, "segments": scan.segments, "bytes": scan.bytes,
                "records": len(scan.records), "max_records": max_records, "limited": scan.limited,
                "damaged": scan.damaged, "tail_bytes": scan.tail_bytes,
                "newest_seq": max((r.seq for r in scan.records), default=None),
                "gaps": len(gaps), "lost": sum(r.value for r in gaps),
                "recoveries": sum(1 for r in scan.records if r.type == L.RECOVERY),
                "error": scan.error},
        "counts": {"this_boot": this_boot, "read": counts(scan.records)},
        "disk": disk(data_dir),
    }
