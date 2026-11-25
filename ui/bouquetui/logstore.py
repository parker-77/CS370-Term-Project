"""Read-only reader for logd's segment store (src/log/logstore.c, src/log/logrec.h).

The log is a directory of segment files named seg-%08u.log, each a run of
32-byte records in host byte order (little-endian on the Pi):

    offset size field
         0    2 magic    0xB0C7
         2    1 version  1
         3    1 type     log_type (logrec.h)
         4    4 seq      assigned by logicd; 0 for logd's own markers
         8    8 mono_ns  CLOCK_MONOTONIC of the event
        16    4 boot_id  boot counter stamped by logd (logboot.c)
        20    4 value    int32, meaning depends on the type
        24    4 wall_s   wall clock; may be wrong without an RTC
        28    4 crc32    CRC-32/IEEE over bytes 0..27 (zlib.crc32 == log_crc32)

A record counts only if magic, version, type and CRC are all good and the type
is one logd stores, exactly the test logstore.c's recovery scan applies.

Files are opened read-only ("rb"), never locked, and at most max_records
records are read, newest first, so reading cannot slow logd or change its log.
`make ui-crosscheck` checks this layout against the real C code.
"""
import collections
import os
import re
import struct
import zlib

RECORD_SIZE = 32
_RECORD = struct.Struct("<HBBIQIiII")  # log_record, field for field
LOG_MAGIC = 0xB0C7
LOG_VERSION = 1

# log_type values (logrec.h) that may appear in a segment file (log_type_is_stored).
DEPOSIT = 2
WEIGHT_DELTA = 3
SENSOR_FAULT = 4
SENSOR_OK = 5
PAID = 16
UNPAID = 17
UNKNOWN = 18
DONATION = 19
GAP = 0x40       # written by logd: value = number of missing seqs
RECOVERY = 0x41  # written by logd: previous run ended abruptly; value = records skipped
SHUTDOWN = 0x42  # written by logd: clean shutdown

TYPE_NAMES = {
    DEPOSIT: "DEPOSIT", WEIGHT_DELTA: "WEIGHT_DELTA", SENSOR_FAULT: "SENSOR_FAULT",
    SENSOR_OK: "SENSOR_OK", PAID: "PAID", UNPAID: "UNPAID", UNKNOWN: "UNKNOWN",
    DONATION: "DONATION", GAP: "GAP", RECOVERY: "RECOVERY", SHUTDOWN: "SHUTDOWN",
}
TYPES_BY_NAME = {name: t for t, name in TYPE_NAMES.items()}
VERDICTS = (PAID, UNPAID, UNKNOWN, DONATION)

BOOT_STATE_MAGIC = 0xB007C0DE
_BOOT_STATE = struct.Struct("<II40sI")  # boot_state in logboot.c (52 bytes)

DEFAULT_MAX_RECORDS = 20000

_SEGMENT_NAME = re.compile(r"seg-([0-9]{8})\.log\Z")

Record = collections.namedtuple(
    "Record", "seq type mono_ns boot_id value wall_s segment index")
Record.type_name = property(lambda r: TYPE_NAMES.get(r.type, "type %d" % r.type))


class LogScan:
    """What one read pass found. records are oldest first."""

    def __init__(self):
        self.records = []
        self.segments = 0      # segment files present
        self.bytes = 0         # their total size
        self.damaged = 0       # bad records that had a good one after them
        self.tail_bytes = 0    # bytes after the last good record of the newest segment
        self.limited = False   # older records exist that were not read
        self.error = None      # why the log could not be read, or None


def describe_os_error(e):
    if isinstance(e, PermissionError):
        return ("permission denied: %s (run with sudo, or add the user to group bouquet)"
                % (e.filename or e))
    if isinstance(e, FileNotFoundError):
        return "%s does not exist" % (e.filename or e)
    return "%s: %s" % (e.filename or "", e.strerror or e)


def list_segments(data_dir):
    """Segment file names, oldest (lowest index) first. Raises OSError."""
    found = []
    for name in os.listdir(data_dir):
        m = _SEGMENT_NAME.match(name)
        if m:
            found.append((int(m.group(1)), name))
    return [name for _, name in sorted(found)]


def _decode(data, segment, first_index):
    """Good records from a run of whole slots, the damaged count, and the slot
    index just past the last good record."""
    good, damaged, pending, end = [], 0, 0, 0
    view = memoryview(data)
    for i, f in enumerate(_RECORD.iter_unpack(data)):
        magic, version, rtype, seq, mono_ns, boot_id, value, wall_s, crc = f
        off = i * RECORD_SIZE
        if (magic != LOG_MAGIC or version != LOG_VERSION or rtype not in TYPE_NAMES
                or crc != zlib.crc32(view[off:off + 28])):
            pending += 1
            continue
        damaged += pending
        pending = 0
        good.append(Record(seq, rtype, mono_ns, boot_id, value, wall_s, segment, first_index + i))
        end = i + 1
    return good, damaged, pending, end


def read_log(data_dir, max_records=DEFAULT_MAX_RECORDS):
    """Reads at most the newest max_records records (good or bad) of the log."""
    scan = LogScan()
    try:
        names = list_segments(data_dir)
        sizes = {}
        for name in names:
            try:
                sizes[name] = os.stat(os.path.join(data_dir, name)).st_size
            except FileNotFoundError:
                pass  # deleted by logd's size cap between listdir and stat
        names = [n for n in names if n in sizes]
        scan.segments = len(names)
        scan.bytes = sum(sizes.values())
        chunks = []
        remaining = max_records
        for pos, name in enumerate(reversed(names)):
            newest = pos == 0
            if remaining <= 0:
                scan.limited = True
                break
            slots = sizes[name] // RECORD_SIZE
            first = max(0, slots - remaining)
            if first > 0:
                scan.limited = True
            with open(os.path.join(data_dir, name), "rb") as f:
                f.seek(first * RECORD_SIZE)
                data = f.read((slots - first) * RECORD_SIZE)
            data = data[:len(data) - len(data) % RECORD_SIZE]  # file may have shrunk meanwhile
            good, damaged, trailing, end = _decode(data, name, first)
            scan.damaged += damaged
            if newest:
                # an interrupted write that logd truncates at its next start
                scan.tail_bytes = sizes[name] - (first + end) * RECORD_SIZE
            else:
                scan.damaged += trailing
            chunks.append(good)
            remaining -= slots - first
        for good in reversed(chunks):
            scan.records.extend(good)
    except OSError as e:
        scan.error = describe_os_error(e)
    return scan


def read_boot_state(path):
    """(counter, kernel boot uuid) from logd's boot.state, or None if missing or damaged."""
    try:
        with open(path, "rb") as f:
            data = f.read(_BOOT_STATE.size + 1)
    except OSError:
        return None
    if len(data) != _BOOT_STATE.size:
        return None
    magic, counter, uuid, crc = _BOOT_STATE.unpack(data)
    if magic != BOOT_STATE_MAGIC or crc != zlib.crc32(data[:48]) or b"\0" not in uuid:
        return None
    return counter, uuid.split(b"\0", 1)[0].decode("ascii", "replace")
