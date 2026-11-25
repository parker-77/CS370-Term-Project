"""The machine around the log: systemd's view of bouquetd, /proc, clocks.

Everything here only reads. `systemctl show` asks systemd (over local D-Bus,
AF_UNIX) for properties of bouquetd.service, including the STATUS= text that
bouquetd itself sends with sd_notify(); /proc gives pid, uptime, RSS, fd count
and CPU time per daemon. Nothing here touches the core's sockets or files.
"""
import collections
import os
import subprocess
import time

# What we read from `systemctl show`. StatusText is bouquetd's own sd_notify STATUS=.
SHOW_PROPERTIES = ("LoadState", "ActiveState", "SubState", "MainPID", "NRestarts",
                   "StatusText", "StateChangeTimestampMonotonic")
SHOW_TIMEOUT_S = 2

# The children bouquetd supervises, in its start order (src/sup/child.c NAMES).
DAEMONS = ("logd", "logicd", "scaled", "pird", "alarmd")
# Words bouquetd's state_text() uses (src/sup/bouquetd.c).
CHILD_STATES = ("starting", "up", "restarting", "OFFLINE")

Proc = collections.namedtuple("Proc", "pid ppid comm state start_s cpu_s rss_kb fds")


class SourceError(Exception):
    """A data source could not be read; the message says why."""


def parse_show(text):
    """`systemctl show` output (Key=Value lines) as a dict."""
    props = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            props[key] = value
    return props


def run_systemctl_show(unit, runner=subprocess.run):
    cmd = ["systemctl", "show", unit, "--no-pager", "--property=" + ",".join(SHOW_PROPERTIES)]
    try:
        done = runner(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                      timeout=SHOW_TIMEOUT_S, env={"LC_ALL": "C", "PATH": "/usr/bin:/bin"},
                      check=False)
    except FileNotFoundError:
        raise SourceError("systemctl not found")
    except subprocess.TimeoutExpired:
        raise SourceError("systemctl show timed out after %d s" % SHOW_TIMEOUT_S)
    except OSError as e:
        raise SourceError("systemctl: %s" % e)
    if done.returncode != 0:
        raise SourceError("systemctl show failed: %s" % (done.stderr.strip() or done.returncode))
    return parse_show(done.stdout)


def parse_status_text(text):
    """bouquetd's STATUS= text ("logd up, logicd starting, pird OFFLINE") as
    {daemon: state}. Daemons bouquetd does not supervise (--only) are absent.
    None if bouquetd has not sent a status yet. A state word we do not know
    becomes "unknown"; names we do not know are ignored."""
    text = text.strip()
    if not text:
        return None
    states = {}
    if text == "no children":
        return states
    for item in text.split(","):
        name, _, state = item.strip().partition(" ")
        if name in DAEMONS:
            states[name] = state if state in CHILD_STATES else "unknown"
    return states


def _read(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def boot_seconds(proc_root):
    """Seconds since boot (/proc/uptime)."""
    return float(_read(os.path.join(proc_root, "uptime")).split()[0])


def read_proc(proc_root, pid, clk_tck):
    """Numbers for one process, or None if it is gone. fds is None when we may
    not list /proc/<pid>/fd (another user's process: run as root to see it)."""
    d = os.path.join(proc_root, str(pid))
    try:
        stat = _read(os.path.join(d, "stat"))
        status = _read(os.path.join(d, "status"))
    except OSError:
        return None
    # "pid (comm) state ppid ..."; comm may hold spaces and parens, so split at the last ')'
    comm = stat[stat.index("(") + 1:stat.rindex(")")]
    f = stat[stat.rindex(")") + 2:].split()
    state, ppid = f[0], int(f[1])
    cpu_s = (int(f[11]) + int(f[12])) / clk_tck  # utime + stime (fields 14, 15)
    start_s = int(f[19]) / clk_tck                # starttime (field 22), since boot
    rss_kb = None
    for line in status.splitlines():
        if line.startswith("VmRSS:"):
            rss_kb = int(line.split()[1])
    try:
        fds = len(os.listdir(os.path.join(d, "fd")))
    except OSError:
        fds = None
    return Proc(pid, ppid, comm, state, start_s, cpu_s, rss_kb, fds)


def children(proc_root, ppid, clk_tck):
    """Processes whose parent is ppid."""
    kids = []
    try:
        names = os.listdir(proc_root)
    except OSError:
        return kids
    for name in names:
        if name.isdigit():
            p = read_proc(proc_root, int(name), clk_tck)
            if p and p.ppid == ppid:
                kids.append(p)
    return kids


class Machine:
    """The real Pi. Tests use tests/fakes.FakeMachine instead."""

    proc_root = "/proc"
    boot_id_path = "/proc/sys/kernel/random/boot_id"

    def __init__(self):
        self.clk_tck = os.sysconf("SC_CLK_TCK")

    def systemd_show(self, unit):
        return run_systemctl_show(unit)

    def mono_ns(self):
        return time.clock_gettime_ns(time.CLOCK_MONOTONIC)

    def wall_s(self):
        return time.time()
