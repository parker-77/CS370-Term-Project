# Design -- The Krusty Krab (Parker Ellmann, Jordan Gama)

Last updated: Dec 8, 2026 (first version Oct 22, 2026, M2). What changed since M2 is listed in the [Changelog](#changelog-since-m2) at the end.

The bouquet box is a set of small C processes on a Raspberry Pi. Two sensor processes turn GPIO activity into events: `scaled` reports weight leaving the shelf, and `pird` reports something dropping into the cash box. `logicd` pairs each take with a deposit inside a payment window and decides a verdict. `logd` writes every event and verdict to a crash-safe log on the SD card. A supervisor, `bouquetd`, starts all of them and restarts any that crash or hang, and systemd in turn supervises `bouquetd`. The owner reads the results through `bouquetctl` or a read-only page on the local network.

## Architecture

`alarmd` and the speaker in the diagram are designed but not built yet (see the Changelog). Everything else runs today.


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

We implement four items from the handout's menu (Section 3.2). Each one comes from a requirement of the stand:

| Menu item | Where it lives | Why the stand needs it |
|---|---|---|
| B. Interrupt-driven input | `pird`, `scaled` (`src/drv/gpio_line_v*.c`) | The stand is idle almost all day. Sleeping until an edge arrives keeps CPU near zero and still timestamps a deposit within milliseconds. |
| E. Multi-process architecture with a supervisor | `bouquetd` (`src/sup/`), IPC in `src/ipc/` | The graders unplug a sensor and `kill -9` processes. One failing sensor must degrade the stand, not stop it. |
| D. Custom storage layer with a crash-consistency story | `logd` (`src/log/`) | A verdict the owner relies on must survive a power cut at the stand. |
| C. Real-time scheduling | `scaled` runs under `SCHED_FIFO` with its memory locked | The HX711 powers down if a clock pulse stays high longer than 60 µs, so the read loop can't be preempted mid-pulse. |

### Interrupt-driven I/O (B)

Sensor processes (`pird`, `scaled`) request edge events on their GPIO lines through libgpiod (`/dev/gpiochip0`) and block in `poll()` until an event arrives. The kernel's GPIO driver handles the hardware interrupt, timestamps the edge, and queues it on the line's file descriptor. The process sleeps until an edge occurs or its once-a-second heartbeat to `bouquetd` is due (which also checks that `logicd` is still connected); `scaled` additionally checks DOUT every 200 ms so a missed edge can't stall the scale. No kernel code is written: the interrupt is a kernel mechanism that our user-space processes consume.

The kernel reports every edge, so debouncing and threshold logic (deciding what counts as a deposit or a take) run in user space. This removes polling loops, and the PIR process uses near-zero CPU between deposits. The HX711's data-ready line still interrupts on every sample (10–80 Hz). For the scale, interrupts replace busy-waiting between samples rather than eliminating work. After each data-ready edge, `scaled` clocks out the 24-bit reading on PD_SCK. Each clock pulse must stay high for less than 60 µs, or the HX711 powers down. This is the most timing-sensitive code in the system.

`pird --poll` is a polling build kept only for the comparison experiment (evaluation #4). It is never deployed.

### Real-time scheduling (C)

`scaled` switches itself to `SCHED_FIFO` (priority 10) and locks its memory with `mlockall()` at startup. This keeps the scheduler and page faults from stretching an HX711 clock pulse past 60 µs. `scaled` measures every pulse. A reading with a pulse that ran long is thrown away, not used, so a timing slip costs one sample, never a wrong weight. If the real-time switch fails (for example, when run without root), `scaled` logs a warning and keeps running with this safety net.

### Supervisor (E)

`bouquetd` is a user-space supervisor and the parent of every core process: `pird`, `scaled`, `logicd` and `logd` (and `alarmd`, once it is built). It detects two kinds of failure:

- exits and crashes, reported through `SIGCHLD` and reaped with `waitpid()`
- hangs, detected when a child misses heartbeats on its pipe

Failed children are restarted with exponential backoff. Sensor processes turn hardware problems into exits. For example, an unplugged sensor causes a read timeout, so the process reports `SENSOR_FAULT` and exits non-zero, and the supervisor restarts it. A sensor fault is never interpreted as theft.

Supervision is layered, so no single process has to be immune to failure:

- systemd supervises `bouquetd` (`Type=notify`, `WatchdogSec`, `Restart=always`). `bouquetd` sends its first heartbeat within 60 s of start.
- If `bouquetd` itself dies, systemd terminates its entire cgroup and restarts the service from a clean state. No orphaned processes or file descriptors survive.
- The hardware watchdog (`bcm2835_wdt`) reboots the board if the kernel or systemd hangs.

The LAN status page runs as a separate systemd service outside the supervisor, so it can still report when the core is down. `bouquetd` writes its own events to journald rather than through `logd`, so it never depends on a process it supervises.

### Storage Layer (D)

`logd` records sensor events, timestamps, and decisions as fixed-size records. Each record is protected by a CRC32 checksum and a sequence number. Decisions are durable before they are acknowledged:

- `logd` flushes each decision record with `fdatasync()`, which blocks until the data reaches the storage device, and only then acknowledges it to `logicd`.
- Until a decision is acknowledged, `logicd` keeps it in memory and resends it after a `logd` restart. `logd` drops duplicates by sequence number. Because the queue is in memory (`state.bin` is not built), a decision `logicd` had not yet sent is lost if `logicd` itself is killed (row 22).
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
| `alarmd` | Process (actuator), **not built yet** | Drives the speaker on UNPAID; auto-off after N s, then cooldown |
| `bouquetctl` | Command-line tool | Read-only `status`, `events` and `health`; `start`/`stop`/`restart` ask systemd; `tare` and `calibrate` run the sensors' own calibration modes at the box (never from the LAN page) |
| `bouquet_web` (LAN status page) | Separate service, `bouquet-ui.service` | Read-only view of logs and state; reports when the core is down; the product's only network code |
| PIR sensor | Hardware | Mounted inside the deposit box; detects deposits |
| Load cell + HX711 | Hardware | Under the produce; measures bouquets removed |
| Transistor/amp + speaker | Hardware, **not wired yet** | Audible alarm |

Sensor processes send fixed-size event messages to `logicd` over a Unix domain socket (`SOCK_SEQPACKET`). Each child has its own heartbeat pipe to `bouquetd`.

## Failure modes
 
The booth has 23 failure modes across 14 components; 9 are High risk. Rows 1, 5 and 9 are the faults graders inject during the soak and at the demo: an unplugged sensor and a kill -9. The log lines are representative examples of what each daemon writes, not exact text.
 
| # | Component | How it fails (cause) | How it's detected | What the system does | What the log will show | Risk |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | Scale | Unplugged or dead (wire pulled, water in the enclosure, HX711 fails) | No valid HX711 sample for 1.5 s | `scaled` sends `SENSOR_FAULT` and exits; `bouquetd` restarts it with backoff (row 11 if it keeps failing); a take whose window overlaps the fault ends UNKNOWN, never UNPAID; deposits are still logged; on return, `scaled` logs the change since its saved baseline | `03:12:44 WARN scaled: no data 1500 ms -> SENSOR_FAULT, exiting`, then `03:22:51 WARN scaled: -412 g changed while scaled was down` | High |
| 2 | Scale | False "produce taken" (wind, rain, an animal, someone leaning on the shelf) | Weight changes, then returns before it holds steady | Ignore changes that don't hold within 20 g for 2 s, or are smaller than half a bouquet | `10:04:12 INFO scaled: transient -180 g for 800 ms, ignored` | Medium |
| 3 | Scale | Reading drifts over the day (temperature, load-cell creep) | Idle weight moves 5 g or more after 30 min with no events | Re-zero to the new idle weight; save the baseline to a file | `06:00:00 INFO scaled: idle drift +14 g over 120 min, re-zeroed` | Medium |
| 4 | Scale | Produce swapped for something of equal weight | A swap faster than 2 s nets under half a bouquet and is not seen; a slower one shows as a take and then weight added | Known limit. A slow swap's take ends UNPAID if no deposit comes; a fast one goes unseen. Flagging remove-then-add is planned, not built | `14:20:03 INFO scaled: weight -450 g`, then `14:20:09 INFO scaled: weight +440 g` | Medium |
| 5 | PIR | Unplugged, or output stuck active (wiring fault, GPIO10 ground not set, water in the box) | Line active longer than the stuck limit: 30 s by default, or 2 × the longest calibrated hold + 10 s (never less than 30 s) after `bouquetctl calibrate pir`. `pird` pulls the line toward active, so an unplugged PIR reads as stuck | `pird` reports `SENSOR_FAULT` and exits; deposits stop counting; takes in that window end UNKNOWN, never UNPAID; the fault shows in `bouquetctl status` and on the LAN page | `03:12:44 WARN pird: PIR active 30 s -> SENSOR_FAULT`, then `03:22:47 INFO pird: line idle, SENSOR_OK` | High |
| 6 | PIR | Fake deposit (leaves, paper, a receipt) | The PIR can't tell; owner's cash count doesn't match the deposit log | Deposit log the owner reconciles; narrow slot; documented limit | `14:02:11 INFO pird: deposit #37` | High |
| 7 | GPIO interrupts | One deposit fires many interrupts (bounce, electrical noise) | Several edges within a few ms | Debounce: ignore edges within 50 ms of the last one | `14:02:11 DEBUG pird: 4 edges in 12 ms -> 1 deposit` | Medium |
| 8 | GPIO interrupts | Event lost (the kernel's edge queue overflows) | The kernel's per-line event sequence numbers jump | Handler only timestamps and queues; processing happens elsewhere; the drop is logged | `15:00:00 WARN pird: kernel dropped PIR edges (1 so far)` | Medium |
| 9 | Sensor process | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; waitpid() reports signal 9 or the exit code | Restart with backoff; `logicd` treats that sensor as faulted until it sends `SENSOR_OK` again | `03:12:44 WARN bouquetd: scaled pid 812 killed by signal 9, restart 1/5`, then `03:12:45 INFO bouquetd: scaled pid 845 up` | High |
| 10 | Sensor process | Hangs (alive but silent) | No heartbeat on its pipe for 10 s | Supervisor kills and restarts it | `09:40:10 WARN bouquetd: pird silent 10 s, SIGKILL + restart` | High |
| 11 | Sensor process | Restart storm (unplugged hardware crashes it on every start) | More than 5 restarts in 10 min | Stop restarting; mark the sensor OFFLINE; retry every 60 s | `03:14:02 ERROR bouquetd: scaled 5 restarts in 10 min -> OFFLINE, retry 60 s` | Medium |
| 12 | Supervisor | Supervisor itself dies or hangs | systemd sees the exit or a missed watchdog ping | Run under systemd with Restart=always and WatchdogSec | journal: `bouquetd.service: Main process exited, status=11/SEGV`, then `08:01:03 INFO bouquetd: up` | Medium |
| 13 | IPC (sensors to `logicd`) | Messages lost or out of order (full queue, restart mid-message) | Sequence numbers skip or go backward | Drop stale messages; log the gap | `11:30:12 WARN logicd: scale seq 4410 -> 4413, 2 lost` | Low |
| 14 | Matching logic | Honest customer flagged (window too short, paid before taking, two customers at once, deposit missed by the PIR) | A deposit arrives after the take | Match deposits up to 30 s before or 90 s after a take; one deposit settles one take; a faulted sensor makes the verdict UNKNOWN | `10:01:52 INFO logicd: PAID, take at 10:01:05 matched after 47 s` | High |
| 15 | Matching logic | Thief gets away (window too long) | Take still unmatched when the window closes; owner's stock count | Window tuned with timed test runs; UNPAID recorded when it closes (the alarm comes with `alarmd`) | `10:02:35 ALERT logicd: UNPAID, take -450 g unmatched after 90 s` | High |
| 16 | System clock | Wall time jumps (no battery-backed clock; network time sync after boot) | Not detected (jump detection is planned) | Payment windows and record order use CLOCK\_MONOTONIC and the boot counter; the wall clock only stamps records, so a jump can't change a verdict | none yet | Medium |
| 17 | Logger (SD card) | Logs fill the card | `bouquetctl health` shows disk use; no automatic warning yet (free space in the heartbeat is planned) | 1 MB segment files; above the 64 MB cap the oldest segment is deleted, never the active one. Fault records are written only on a sensor state change, and the supervisor's restart limits bound those; there is no separate rate limiter | none | Medium |
| 18 | Logger (SD card) | Power cut mid-write corrupts the last record or the baseline file | `logd`'s recovery scan at startup: no SHUTDOWN record at the end, or records that fail their CRC | Decisions are `fdatasync`ed before they are acknowledged, other events in 200 ms batches; a torn final record is truncated, damaged middle records are skipped, and a RECOVERY record is written; the baseline and calibration files are written to a temp file, synced, then renamed | `logd: recovery: 812 records, 0 skipped, 32 bytes truncated, last seq 811`, RECOVERY record in the log | High |
| 19 | All processes | Memory leak (RSS grows over hours) | RSS climbs in the hourly heartbeat | Find leaks with ASan/valgrind before the soak; the 48 h soak fits RSS growth per process lifetime (≤ 64 kB). Restarting a process above an RSS cap is planned, not built | `13:00:00 INFO supervisor: heartbeat: scaled pid 845 up for 3600 s, last beat 0.4 s ago, rss 2104 kB, restarts 0` (one line per process, hourly), and `logicd: heartbeat: … deposits 30, weight removed 31 (-13950 g), …` | Medium |
| 20 | Power | Outage or unplugged cable | On boot, the boot counter in `boot.state` goes up and `logd`'s recovery scan finds no SHUTDOWN record (the length of the outage is unknown without an RTC) | Autostart on boot under systemd; `scaled` reloads its saved baseline and logs any change while it was down; `logd` writes a RECOVERY record | `logd: recovery: …`, then `scaled: -450 g changed while scaled was down` | High |
| 21 | Alert output (chime and LAN page) | Chime fails or LAN page unreachable | The LAN page runs a self-test at startup and counts requests in its hourly heartbeat; the chime self-test comes with `alarmd` (planned) | Every alert is also logged; the local chime will need no network | `bouquet-ui: INFO self-test: systemd ok (bouquetd.service active); log ok (812 records); boot.state ok` | Low |
| 22 | Decision process (`logicd`) | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; waitpid() reports signal 9 | Restart with backoff; `logd` keeps running; the sensors reconnect and send SENSOR_OK again before their readings count; a take still inside its window at the crash is lost (its decision never made); decisions already sent to `logd` are durable | `supervisor: logicd pid 92 killed by signal 9 (Killed)`, `supervisor: logicd: restart 1/5 in 100 ms`, `pird: INFO connected to logicd at …`, `logicd: sensor 0 healthy` | Medium |
| 23 | Logger process (`logd`) | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; `logicd` sees the socket close | Restart with backoff; the recovery scan truncates any torn record and writes a RECOVERY marker; `logicd` keeps unacknowledged decisions and re-sends them after reconnecting; events sent while `logd` is down are counted as dropped (`logicd` heartbeat) | `supervisor: logd pid 91 killed by signal 9 (Killed)`, `logd: recovery: 812 records, 0 skipped, 0 bytes truncated, last seq 811`, RECOVERY record in the log | Medium |
 
**Response to a theft:** today an UNPAID verdict is written to the log and shown by `bouquetctl` and the LAN page. The local alarm (`alarmd` and a speaker, rows 15 and 21) is the next piece to build. Texting the owner stays ruled out, because the product's only network activity is its own LAN interface (Section 10.3).
 
### What to handle first
 
Build the 9 High-risk rows in this order. The first group is what graders test directly, during the soak and live at the demo.
 
1. **#1, #5, #9 Injected faults.** An unplugged sensor and a kill -9 are announced in the handout. Detection, degraded mode and recovery must all appear in the log.
2. **#10 Hung process.** A process that's alive but silent never sends SIGCHLD; only the heartbeat catches it.
3. **#14 and #15 Window calibration.** This is the memo's biggest stated risk. Time a few people paying with a stopwatch, and accept deposits before or after the take.
4. **#18 Power cut mid-write.** Brownouts corrupt SD cards (Section 17), and the soak runs on this exact hardware.
5. **#20 Power outage.** Outdoor power is unreliable; the booth must come back on its own.
6. **#6 Fake deposits.** The PIR can't tell cash from leaves. Document it here and again in the evaluation report's limitations section.

## Storage & Data

All of the box's data lives in `/var/lib/bouquet`. The README's setup makes it a plain folder on the root file system, which is what we run today. The layout below adds a separate data partition as hardening, so a full or damaged data area can't take the OS down with it:

| Partition | File system | Contents |
|---|---|---|
| `/boot/firmware` | FAT32 (required by the Pi firmware) | Firmware, kernel, device-tree overlays |
| `/` | ext4 | OS, libgpiod, systemd, program binaries (current + previous release) |
| `/var/lib/bouquet` (1 GB) | ext4, mounted `noatime,data=ordered,errors=remount-ro` | Event log, state, calibration, daily summaries, journald |

ext4's journal keeps the file system structure consistent after power loss. It does not checksum file contents, so per-record CRCs in `logd` cover data integrity. Runtime-only files (the IPC sockets in `/run/bouquet`) live on tmpfs. There is no status file: `bouquetd` reports each daemon's state to systemd with `sd_notify`, and `bouquetctl` and the LAN page read it back from systemd.

**Stored data:**

| File | Contents | Written |
|---|---|---|
| Event log segments | 32-byte records: magic, version, type, sequence number, timestamps, value, CRC32 | Per event; decisions synced immediately, other events in batches |
| `boot.state` | Boot counter and the kernel's boot ID | Once per boot |
| `calibration.bin` | Tare offset, grams-per-count, unit bouquet weight, CRC | Only during calibration (`bouquetctl calibrate scale`) or a re-zero (`bouquetctl tare`) |
| `pir_calibration.bin` | Measured PIR hold times and the stuck-line limit derived from them, CRC | Only during `bouquetctl calibrate pir`; without it `pird` uses the 30 s default |
| `scale_baseline.bin` | Last steady shelf weight, tied to the calibration it was measured with | When the shelf settles, via write-temp + sync + rename |
| `state.bin` (+ `.prev`), **planned** | Inventory count, open payment windows, last acknowledged sequence number | Per decision, via write-temp + sync + rename |
| `bouquet.conf`, **planned** | Thresholds, payment window lengths, debounce, alarm duration | Owner edits; validated at startup. Until then these are compile-time settings in `config/` |
| Daily summaries, **planned** | Per-day totals for the status page | Once per day |

**Expected volume:** at 10–30 customers per day, including sensor false positives, about 350–550 records per day (12–18 KB). That is roughly 160–340 sync calls and 5–11 MB of physical writes per day including the OS, far below SD card endurance limits. A 64 MB log limit holds years of normal operation. A failing sensor cannot fill the partition: `logicd` writes a fault record only when a sensor changes state, a faulted sensor exits, and the supervisor's backoff and restart-storm limit (row 11) bound how often it can come back and fail again. There is no separate rate limiter.

**Timestamps:** the Pi has no real-time clock, and the LAN-only constraint rules out internet NTP. Each record carries a boot counter and a monotonic timestamp, so event order is preserved even when the wall-clock time is wrong after a power outage.

## Evaluation Plan

| # | To Evaluate | Purpose | Method | Target |
|---|---|---|---|---|
|1| **Deposit detection (PIR go/no-go)** | Decides the payment sensor | 50 bills and 50 coins, dropped and slid in; false triggers logged in a closed box during day, night, and sun | ≥ 95% detected and < 1 false trigger/day, otherwise switch to IR break-beam |
|2| **Verdict accuracy (confusion matrix)** | Directly tests the main risk: making the system hard to game | Scripted honest, theft, pay-first, multi-item, and put-back scenarios | 0 false UNPAID in honest runs; ≥ 90% of thefts detected |
|3| **End-to-end latency (UNPAID → speaker)** | The alarm must sound while a thief is still at the box | Decision timestamp vs. oscilloscope on the speaker pin, idle and under CPU/I/O load, with an artificial disk stall. Also in the 48 h soak, per event in idle and loaded CPU phases: sensor event → logicd (detect), event → logd write (store), and logd receipt → fdatasync (durable), reported as distributions | p99 < 100 ms; a disk stall adds no delay |
|4| **Interrupt-driven vs. polling (idle CPU, wakeups)** | Evidence for mechanism 1 (interrupt-driven I/O) | Idle CPU, wakeups/s and mean idle time for `pird` vs. the polling build (`pird --poll=MS`, at 1, 10 and 50 ms); detection latency against a GPIO-driven edge, idle and under CPU load (`make pollbench`) | Near 0% idle CPU; ≥ 10× fewer wakeups than polling |
|5| **Child crash/hang recovery** | Evidence for mechanism 2 (the supervisor) | `kill -9` and `SIGSTOP` each child 100 times | Healthy again < 5 s; hang detected < 15 s; 0 decisions lost; fd count flat; 0 zombies |
|6| **Sensor faults** | Confirms faults are never treated as theft | Unplug the HX711, hold the PIR line high, toggle an input rapidly | `SENSOR_FAULT` within 2 s; never UNPAID or alarm; log growth stays bounded |
|7| **Startup time** | Hard constraint: heartbeat within 60 s | Boot → `READY=1` over 20 boots | < 60 s |
|8| **Power loss mid-write** | Durability | Pull power 20 times during activity; damage log files in tests (truncate, bit flips, injected sync errors) | 0 acknowledged decisions lost; damaged records detected and handled correctly |
|9| **48 h soak (memory/fd stability, write budget)** | Longevity | Sample RSS, CPU and fd count per process every 60 s, under alternating idle and loaded CPU phases; plot RSS and CPU per process; measure bytes written per day | Every lifetime of 6 h or more has fitted RSS growth ≤ 64 kB; fd count flat; ≤ 33 MB/day written; 0 sanitizer errors |

## Ownership

Jordan will primarily own all things hardware. He will be responsible for the Raspberry Pi itself with a focus on sensor pipelines, low level configuration (systemd, SSH, etc.), and real-world measurements. This will also include logic for the sensor and actuator processes (`pird`, `scaled`, `alarmd`).

Parker will be primarily focused on the project's software. He will write the logic for the supervisor (`bouquetd`), the decision logic (`logicd`), and logging (`logd`).

## Constraints and substitutions
 
Every substitution trades accuracy for budget, and each one narrows what we can claim.
 
| Need | Ideal build | What we're using | What the gap costs |
| --- | --- | --- | --- |
| Verify payment | Bill validator that authenticates cash and reads the amount, far outside a $50–80 budget (Section 17) | PIR motion sensor inside the deposit box | Can't tell cash from leaves (row 6) or read the amount; we only know something was deposited. Evaluation #1 decides whether the PIR is reliable enough or we switch to an IR break-beam |
| Know what was taken | Per-item sensing: a camera with item recognition, or one scale per slot | One load cell with an HX711 under the shelf | We know grams, not items; an equal-weight swap goes unseen (row 4). A camera would also need an approved pretrained model (Section 3.3) |
| Accurate weight | Weatherproof, temperature-compensated platform scale | Hobby load cell with an HX711 amplifier (bit-banged serial) | Drift and wind noise (rows 2–3), handled by re-zeroing and a steady-hold filter; resolution will be measured, not assumed |
| Respond to theft | Camera recording plus a text to the owner | UNPAID verdict in the log, `bouquetctl` and the LAN page; a local alarm is planned | Nothing identifies the thief, and the owner sees events only on the LAN page or log. Texts are ruled out by the LAN-only network rule (Section 10.3) |
| Stay powered | Weatherproof outlet with a UPS | To decide: wall adapter or battery pack | Any outage stops monitoring (row 20) |
| Survive weather | Rated outdoor enclosure | Sealed plastic container with drip loops (planned) | Most testing happens sheltered, so weather claims stay limited |
| Test data | Weeks of real booth traffic with labeled thefts | Staged events we provoke and label (taking without paying, paying late, dropping leaves, swapping weights), scored by the soak's staged trials (each one the decision it should produce: PAID, UNPAID, UNKNOWN or DONATION), plus unit tests that drive the logic with scripted sensor input. A replay harness for recorded sensor logs was planned but not built | Accuracy numbers come from staged thefts, not real thieves. The soak and demo run on live sensors (Section 5) |
 
**Narrowed claim:** the booth detects when weight leaves the shelf with no deposit inside the payment window, records it as UNPAID, and logs every take and deposit for the owner. A faulted sensor turns a verdict into UNKNOWN, never UNPAID. False-alarm and miss rates are measured on staged events. It does not verify cash or identify thieves.
 
## AI-use plan
 
We use Claude Code in three ways. **Brainstorming:** in plan mode, before any multi-file change, it lays out design options with tradeoffs (matching deposits before or after a take, supervisor restart backoff, debounce timing), and we choose. **Writing code faster:** it drafts small diffs inside the session owner's own subsystem, following our CLAUDE.md. It edits files only when that partner approves, and nothing merges until build, tests and ASan pass and the other partner has reviewed it. **Testing:** it writes unit tests and labeled fixtures for the matching logic (pay-first, late payment, two customers, remove-then-add), and debugs from real evidence we paste in (dmesg, timing captures, /proc/interrupts).
 
**What it doesn't do:** the running product never calls a model, and every detection and matching rule is one we can explain line by line at the defense. It never weakens or deletes a test to make the suite pass. The only networking code lives in the LAN interface, a hard constraint in our CLAUDE.md, so a grader can confirm the boundary in a minute. Each of us copies out our raw .jsonl transcripts at every milestone.

## Changelog since M2

What the Oct 22 version got wrong, or what changed once we met the hardware:

- **Payment sensor:** the M2 failure table and substitutions still described an IR break-beam. We built the deposit sensor as a PIR inside the cash box. Rows 5–8 and the substitutions now describe the PIR; evaluation #1 still decides whether to switch.
- **PIR fault rule:** "beam broken over 2 s" became "PIR active over 30 s". A PIR holds its output for seconds after any motion, so a 2 s limit would have flagged normal deposits as faults.
- **PIR ground:** the PIR's ground pin sits on GPIO10, which must be driven low at boot (`gpio=10=op,dl` in `config.txt`). M2 didn't know about this. The README covers it.
- **A third and fourth mechanism:** `scaled` now runs under `SCHED_FIFO` with locked memory (C), because the HX711's 60 µs pulse limit proved tight. The crash-safe log (D) was already designed and is now built.
- **Names:** the M2 table used placeholder names (`hub`, `scale_reader`, `beam_reader`, `supervisor`). They are now the real daemons: `logicd`, `scaled`, `pird`, `bouquetd`.
- **Log rotation:** "rotate and compress" became fixed-size segments where the oldest is deleted at the cap, which never rewrites a record in place.
- **Interface:** the status page and `bouquetctl` are written in C (an earlier draft was Python) and run outside the supervisor as `bouquet-ui.service`.
- **Calibration from the interface:** `bouquetctl tare` and `bouquetctl calibrate scale|pir` were added, so the owner can re-zero the scale and measure the PIR's real hold time instead of trusting a fixed limit. If the core is running, they stop it, run the sensor tool in the terminal, and start the core again afterwards, even when the tool fails. The LAN page stays read-only.
- **48-hour soak:** `make soak48` runs the installed box under systemd for 48 h and kills `scaled`, `pird`, `logicd` and `logd` at 1/5, 2/5, 3/5 and 4/5 of the run (rows 9, 22 and 23). It alternates idle and loaded CPU phases, records per-event latency and per-process RSS and CPU, scores staged trials against the logged decisions, and saves the raw log byte for byte with checksums, readable copies, the journal, plots, a per-kill `faults-report.md` and a PASS/FAIL summary. `bouquetd` now stops its children in order so `logd` writes its shutdown record last, and `bouquetd` and `logicd` log a timestamped startup line and an hourly heartbeat.
- **Polling bench:** `make pollbench` measures `pird` against its polling build for evaluation #4, with `pirbench` driving GPIO27 into the PIR input.
- **Failure rows 22 and 23:** killing `logicd` or `logd` was added to the table, since the soak now injects both.
- **Not built yet:** `alarmd` and the speaker, `state.bin` (open payment windows are lost if `logicd` restarts), `bouquet.conf` (settings are compile-time in `config/`), daily summaries, remove-then-add flagging (row 4), clock-jump detection (row 16), free-space reporting (row 17; fault records are bounded by the restart limits instead of a rate limiter), and an RSS cap (row 19).
- **Failure table:** rows 1–4 and 16–20 now describe what the code does. The M2 text described an OFFLINE mode with paused alerts, "fsync per batch" and several checks that were planned rather than built.
