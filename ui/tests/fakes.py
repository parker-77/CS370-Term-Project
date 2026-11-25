"""Test doubles. Everything here is SYNTHETIC data for the tests, never live data.

The record encoder writes each field at its byte offset from logrec.h with
int.to_bytes, on purpose independent of the reader's struct format string, so a
layout mistake in the reader cannot be repeated here and go unnoticed.
"""
import os
import zlib

# log_type values from src/log/logrec.h
DEPOSIT, WEIGHT_DELTA, SENSOR_FAULT, SENSOR_OK = 2, 3, 4, 5
PAID, UNPAID, UNKNOWN, DONATION = 16, 17, 18, 19
GAP, RECOVERY, SHUTDOWN = 0x40, 0x41, 0x42
HELLO = 1

BOOT_UUID = "6a1b2c3d-0000-4000-8000-00000000c370"
S = 1_000_000_000  # ns per second


def encode(rtype, seq=0, mono_ns=0, boot_id=1, value=0, wall_s=1_700_000_000,
           magic=0xB0C7, version=1, crc=None):
    """One 32-byte log_record, little-endian like the Pi."""
    b = bytearray(32)
    b[0:2] = magic.to_bytes(2, "little")
    b[2] = version
    b[3] = rtype
    b[4:8] = seq.to_bytes(4, "little")
    b[8:16] = mono_ns.to_bytes(8, "little")
    b[16:20] = boot_id.to_bytes(4, "little")
    b[20:24] = value.to_bytes(4, "little", signed=True)
    b[24:28] = wall_s.to_bytes(4, "little")
    b[28:32] = (zlib.crc32(bytes(b[:28])) if crc is None else crc).to_bytes(4, "little")
    return bytes(b)


def put(path, data):
    with open(path, "wb") as f:
        f.write(data)


def write_segment(data_dir, index, records, extra=b""):
    path = os.path.join(data_dir, "seg-%08u.log" % index)
    with open(path, "wb") as f:
        f.write(b"".join(records) + extra)
    return path


def write_boot_state(data_dir, counter, uuid=BOOT_UUID, magic=0xB007C0DE):
    body = bytearray(48)
    body[0:4] = magic.to_bytes(4, "little")
    body[4:8] = counter.to_bytes(4, "little")
    u = uuid.encode()
    body[8:8 + len(u)] = u
    with open(os.path.join(data_dir, "boot.state"), "wb") as f:
        f.write(bytes(body) + zlib.crc32(bytes(body)).to_bytes(4, "little"))


def show_text(active="active", sub="running", status="logd up, logicd up, scaled up, pird up",
              pid=812, restarts=0, load="loaded", since_us=100 * 1_000_000):
    """What `systemctl show -p ...` prints."""
    return ("LoadState=%s\nActiveState=%s\nSubState=%s\nMainPID=%d\nNRestarts=%d\n"
            "StatusText=%s\nStateChangeTimestampMonotonic=%d\n"
            % (load, active, sub, pid, restarts, status, since_us))


class FakeProc:
    """A fake /proc tree under a temp dir."""

    def __init__(self, root, uptime_s=1000.0):
        self.root = root
        os.makedirs(root, exist_ok=True)
        with open(os.path.join(root, "uptime"), "w") as f:
            f.write("%.2f 100.00\n" % uptime_s)

    def add(self, pid, comm, ppid, start_s, rss_kb=900, fds=5, cpu_ticks=12, state="S"):
        d = os.path.join(self.root, str(pid))
        os.makedirs(os.path.join(d, "fd"), exist_ok=True)
        start_ticks = int(start_s * 100)
        rest = [state, str(ppid)] + ["0"] * 9 + [str(cpu_ticks), "3"] + ["0"] * 6 + [str(start_ticks)]
        rest += ["0"] * 30
        with open(os.path.join(d, "stat"), "w") as f:
            f.write("%d (%s) %s\n" % (pid, comm, " ".join(rest)))
        with open(os.path.join(d, "status"), "w") as f:
            f.write("Name:\t%s\nState:\t%s\nPPid:\t%d\nVmRSS:\t  %d kB\nThreads:\t1\n"
                    % (comm, state, ppid, rss_kb))
        for i in range(fds):
            open(os.path.join(d, "fd", str(i)), "w").close()


class FakeMachine:
    """Stands in for bouquetui.system.Machine: canned systemctl, fake /proc, fixed clocks."""

    def __init__(self, proc_root, boot_id_path, show=None, show_error=None,
                 mono_ns=1000 * S, wall_s=1_700_001_000.0):
        self.proc_root = proc_root
        self.boot_id_path = boot_id_path
        self._show = show
        self._show_error = show_error
        self._mono = mono_ns
        self._wall = wall_s
        self.clk_tck = 100
        self.show_calls = 0

    def systemd_show(self, unit):
        from bouquetui.system import SourceError, parse_show
        self.show_calls += 1
        if self._show_error:
            raise SourceError(self._show_error)
        return parse_show(self._show)

    def mono_ns(self):
        return self._mono

    def wall_s(self):
        return self._wall


def write_boot_id(path, uuid=BOOT_UUID):
    with open(path, "w") as f:
        f.write(uuid + "\n")
