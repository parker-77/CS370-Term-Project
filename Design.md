# Design Document

## Architecture

USER SPACE   (data rises from the kernel; decisions flow back down)
  ┌─────────────────────────────────────────────────────────────────────────────────────┐
  │ bouquetd (supervisor) — fork/execs and watches every process below                  │
  │ heartbeat pipe per child · SIGCHLD → waitpid → restart/backoff · sd_notify → systemd│
  └─────────────────────────────────────────────────────────────────────────────────────┘
                                                                    ┌───────────────────┐
                              ┌── ALARM (UNPAID) ──────────────────►│ alarmd            │
                              │                                     │ speaker on, N s   │
                              │                                     │ auto-off, cooldown│
                              │                                     └─────────┬─────────┘
                              │           ┌─────────────┐                     │
                              │     ┌────►│ logd        │                     │
                              │     │     │ binary+CRC32│                     │
                              │     │     └─────┬───────┘                     │
                              │     │           │ ┌─────────────┐             │
  ┌───────────────────────────┴─────┴─┐         │ │ ui (LAN)    │             │
  │ logicd: take ↔ deposit matching   ├──state─►┤ │ read-only   │             │
  │ PAID/UNPAID/UNKNOWN/DONATION      │         │ └───────┬─────┘             │
  └───────┬──────────────────┬────────┘         │         │                   │
          ▲ DEPOSIT          ▲ WEIGHT_Δ         │         │                   │
  ┌───────┴───────┐ ┌────────┴────────┐         │         │                   │
  │ pird          │ │ scaled          │         │         │                   │
  │ debounce      │ │ tare, filter    │         │         │                   │
  └───────┬───────┘ └───┬─────────┬───┘         │         │                   │
          │ read()      │ read()  │ ioctl       │ write   │ read()            │ ioctl
          │ edge evt    │ DOUT    │ PD_SCK      │ fsync   │ (ui)              │ line=1
━━━━━━━━━━▲━━━━━━━━━━━━━▲━━━━━━━━━▼━━━━━━━━━━━━━▼━━━━━━━━━▲━━━━━━━━━━━━━━━━━━━▼━━━━━━━━━━ syscall boundary
KERNEL    │             │         │             │         │                   │
  ┌───────┴─────────────┴─────────┴───┐   ┌─────┴─────────┴─────┐   ┌─────────┴─────────┐
  │ gpio-cdev  (/dev/gpiochip0)       │   │ VFS / ext4          │   │ gpio-cdev (out)   │
  │ timestamp + queue input edges     │   │ page cache, fsync   │   │ drive line high   │
  │ set PD_SCK line on ioctl          │   │ /var/lib/bouquet    │   │                   │
  └───────┬─────────────┬─────────┬───┘   └──────────┬──────────┘   └─────────┬─────────┘
          ▲             ▲         │  ┌─────────────┐ │  ┌───────────────────┐ │
  ┌───────┴─────────────┴──────┐  │  │proc mgmt+IPC│ │  │ HW watchdog       │ │
  │ IRQ handler (GPIO ctrl)    │  │  │fork, SIGCHLD│ │  │ bcm2835_wdt       │ │
  └───────┬─────────────┬──────┘  │  │pipes,AF_UNIX│ │  │ fed by systemd    │ │
          │             │         │  └─────────────┘ │  └───────────────────┘ │
          │ OUT edge    │ DOUT    │ PD_SCK           │ block I/O              │ GPIO out
━━━━━━━━━━▲━━━━━━━━━━━━━▲━━━━━━━━━▼━━━━━━━━━━━━━━━━━━↕━━━━━━━━━━━━━━━━━━━━━━━━▼━━━━━━━━━━ pin / bus boundary
HARDWARE  │             │         │                  │                        │
  ┌───────┴───────┐ ┌───┴─────────┴───┐      ┌───────┴───────┐      ┌─────────┴─────────┐
  │ PIR inside    │ │ load cell +     │      │ microSD card  │      │ transistor/amp    │
  │ deposit box   │ │ HX711, produce  │      │               │      │ → speaker         │
  └───────┬───────┘ └────────┬────────┘      └───────────────┘      └─────────┬─────────┘
          ▲ drops cash       ▲ takes bouquet                                  ▼ alarm
  ┌───────┴──────────────────┴────────────────────────────────────────────────┴─────────┐
  │                                      CUSTOMER                                       │
  └─────────────────────────────────────────────────────────────────────────────────────┘

## Mechanisms

### Interrupt-driven I/O

Sensor processes (`pird`, `scaled`) request edge events on their GPIO lines through libgpiod (`/dev/gpiochip0`) and block in `poll()` until an event arrives. The kernel's GPIO driver handles the hardware interrupt, timestamps the edge, and queues it on the line's file descriptor. The process is woken only when an edge occurs. No kernel code is written: the interrupt is a kernel mechanism that our user-space processes consume.

The kernel reports every edge, so debouncing and threshold logic (deciding what counts as a deposit or a take) run in user space. This removes polling loops, and the PIR process uses near-zero CPU between deposits. The HX711's data-ready line still interrupts on every sample (10–80 Hz). For the scale, interrupts replace busy-waiting between samples rather than eliminating work. After each data-ready edge, `scaled` clocks out the 24-bit reading on PD_SCK. Each clock pulse must stay high for less than 60 µs, or the HX711 powers down. This is the most timing-sensitive code in the system.

### Supervisor

`bouquetd` is a user-space supervisor and the parent of every core process: `pird`, `scaled`, `logicd`, `logd`, and `alarmd`. It detects two kinds of failure:

- exits and crashes, reported through `SIGCHLD` and reaped with `waitpid()`
- hangs, detected when a child misses heartbeats on its pipe

Failed children are restarted with exponential backoff. Sensor processes turn hardware problems into exits. For example, an unplugged sensor causes a read timeout, so the process reports `SENSOR_FAULT` and exits non-zero, and the supervisor restarts it. A sensor fault is never interpreted as theft.

Supervision is layered, so no single process has to be immune to failure:

- systemd supervises `bouquetd` (`Type=notify`, `WatchdogSec`, `Restart=always`). `bouquetd` sends its first heartbeat within 60 s of start.
- If `bouquetd` itself dies, systemd terminates its entire cgroup and restarts the service from a clean state. No orphaned processes or file descriptors survive.
- The hardware watchdog (`bcm2835_wdt`) reboots the board if the kernel or systemd hangs.

The LAN status page runs as a separate systemd service outside the supervisor, so it can still report when the core is down. `bouquetd` writes its own events to journald rather than through `logd`, so it never depends on a process it supervises.

### Storage Layer

`logd` records sensor events, timestamps, and decisions as fixed-size records. Each record is protected by a CRC32 checksum and a sequence number. Decisions are durable before they are acknowledged:

- `logd` flushes each decision record with `fdatasync()`, which blocks until the data reaches the storage device, and only then acknowledges it to `logicd`.
- Until a decision is acknowledged, `logicd` keeps it in its state snapshot and resends it after a `logd` restart. `logd` drops duplicates by sequence number.
- If a sync call returns an error, the record is treated as lost and `logd` exits non-zero rather than retrying.

A power cut does not produce an error. It stops the system, possibly leaving a partial record at the end of the log. On startup, `logd` scans the log:

- A damaged final record (an interrupted write) is truncated.
- Damaged records in the middle of the file (storage media corruption) are skipped and reported rather than truncated, so valid later records are kept.

The log is a set of fixed-size segment files. When the size limit is reached, the oldest segment is deleted, so existing records are never overwritten in place. Details are in Storage & Data.

## Components

| Component | Type | Role |
|---|---|---|
| `bouquetd` | Process (supervisor) | Starts, monitors, and restarts all core processes; reports health to systemd |
| `pird` | Process (sensor) | PIR edge events from the deposit box → `DEPOSIT` |
| `scaled` | Process (sensor) | HX711 readings → tare, filter, debounce → `WEIGHT_DELTA` |
| `logicd` | Process (logic) | Matches takes to deposits within the payment window → PAID / UNPAID / UNKNOWN / DONATION |
| `logd` | Process (storage) | Append-only CRC-protected event log, recovery scan at startup |
| `alarmd` | Process (actuator) | Drives the speaker on UNPAID; auto-off after N s, then cooldown |
| LAN status page | Separate service | Read-only view of logs and state; reports when the core is down |
| PIR sensor | Hardware | Mounted inside the deposit box; detects deposits |
| Load cell + HX711 | Hardware | Under the produce; measures bouquets removed |
| Transistor/amp + speaker | Hardware | Audible alarm |

Sensor processes send fixed-size event messages to `logicd` over a Unix domain socket (`SOCK_SEQPACKET`). Each child has its own heartbeat pipe to `bouquetd`.

## Storage & Data

The SD card is divided into three partitions:

| Partition | File system | Contents |
|---|---|---|
| `/boot/firmware` | FAT32 (required by the Pi firmware) | Firmware, kernel, device-tree overlays |
| `/` | ext4 | OS, libgpiod, systemd, program binaries (current + previous release) |
| `/var/lib/bouquet` (1 GB) | ext4, mounted `noatime,data=ordered,errors=remount-ro` | Event log, state, calibration, daily summaries, journald |

ext4's journal keeps the file system structure consistent after power loss. It does not checksum file contents, so per-record CRCs in `logd` cover data integrity. Runtime-only files (the IPC socket, the status file) live on tmpfs.

**Stored data:**

| File | Contents | Written |
|---|---|---|
| Event log segments | 32-byte records: magic, version, type, sequence number, timestamps, value, CRC32 | Per event; decisions synced immediately, other events in batches |
| `state.bin` (+ `.prev`) | Inventory count, open payment windows, last acknowledged sequence number | Per decision, via write-temp + sync + rename |
| `calibration.bin` | Tare offset, grams-per-count, unit bouquet weight | Only during calibration |
| `bouquet.conf` | Thresholds, payment window lengths, debounce, alarm duration | Owner edits; validated at startup |
| Daily summaries | Per-day totals for the status page | Once per day |

**Expected volume:** at 10–30 customers per day, including sensor false positives, about 350–550 records per day (12–18 KB). That is roughly 160–340 sync calls and 5–11 MB of physical writes per day including the OS, far below SD card endurance limits. A 64 MB log limit holds years of normal operation. Fault records are rate-limited so a failing sensor cannot fill the partition.

**Timestamps:** the Pi has no real-time clock, and the LAN-only constraint rules out internet NTP. Each record carries a boot counter and a monotonic timestamp, so event order is preserved even when the wall-clock time is wrong after a power outage.

## Evaluation Plan

| # | To Evaluate | Purpose | Method | Target |
|---|---|---|---|---|
|1| **Deposit detection (PIR go/no-go)** | Decides the payment sensor | 50 bills and 50 coins, dropped and slid in; false triggers logged in a closed box during day, night, and sun | ≥ 95% detected and < 1 false trigger/day, otherwise switch to IR break-beam |
|2| **Verdict accuracy (confusion matrix)** | Directly tests the main risk: making the system hard to game | Scripted honest, theft, pay-first, multi-item, and put-back scenarios | 0 false UNPAID in honest runs; ≥ 90% of thefts detected |
|3| **End-to-end latency (UNPAID → speaker)** | The alarm must sound while a thief is still at the box | Decision timestamp vs. oscilloscope on the speaker pin, idle and under CPU/I/O load, with an artificial disk stall | p99 < 100 ms; a disk stall adds no delay |
|4| **Interrupt-driven vs. polling (idle CPU, wakeups)** | Evidence for mechanism 1 (interrupt-driven I/O) | Idle CPU and wakeups/s for `pird` vs. a polling build | Near 0% idle CPU; ≥ 10× fewer wakeups than polling |
|5| **Child crash/hang recovery** | Evidence for mechanism 2 (the supervisor) | `kill -9` and `SIGSTOP` each child 100 times | Healthy again < 5 s; hang detected < 15 s; 0 decisions lost; fd count flat; 0 zombies |
|6| **Sensor faults** | Confirms faults are never treated as theft | Unplug the HX711, hold the PIR line high, toggle an input rapidly | `SENSOR_FAULT` within 2 s; never UNPAID or alarm; log growth stays bounded |
|7| **Startup time** | Hard constraint: heartbeat within 60 s | Boot → `READY=1` over 20 boots | < 60 s |
|8| **Power loss mid-write** | Durability | Pull power 20 times during activity; damage log files in tests (truncate, bit flips, injected sync errors) | 0 acknowledged decisions lost; damaged records detected and handled correctly |
|9| **48 h soak (memory/fd stability, write budget)** | Longevity | Sample memory and fd count per process; measure bytes written per day | Memory and fd count flat; ≤ 33 MB/day written; 0 sanitizer errors |

## Ownership

Jordan will primarily own all things hardware. He will be responsible for the Raspberry Pi itself with a focus on sensor pipelines, low level configuration (systemd, SSH, etc.), and real-world measurements. This will also include logic for the sensor and actuator processes (`pird`, `scaled`, `alarmd`).

Parker will be primarily focused on the project's software. He will write the logic for the supervisor (`bouquetd`), the decision logic (`logicd`), and logging (`logd`).
