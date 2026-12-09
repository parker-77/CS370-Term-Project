# Design -- The Krusty Krab (Parker Ellmann, Jordan Gama)

Last updated: Oct 22, 2026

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

## Failure modes
 
The booth has 21 failure modes across 12 components; 9 are High risk. Rows 1, 5 and 9 are the faults graders inject during the soak and at the demo: an unplugged sensor and a kill -9.
 
| # | Component | How it fails (cause) | How it's detected | What the system does | What the log will show | Risk |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | Scale | Unplugged or dead (wire pulled, water in the enclosure, HX711 fails) | No data-ready signal for 500 ms, 3 times in a row | Mark scale OFFLINE; pause theft alerts (takes can't be seen); keep logging deposits; retry every 5 s; on return, log the weight change during the outage | `03:12:44 WARN scale: no data 1.5 s -> OFFLINE, theft alerts paused`, then `03:22:51 INFO scale: online, -412 g changed while offline` | High |
| 2 | Scale | False "produce taken" (wind, rain, an animal, someone leaning on the shelf) | Weight drops, then returns to baseline within 3 s | Ignore drops that don't hold steady 2–3 s or are smaller than one item | `10:04:12 INFO scale: transient -180 g for 0.8 s, ignored` | Medium |
| 3 | Scale | Reading drifts over the day (temperature, load-cell creep) | Idle weight changes with no events | Re-zero during idle periods; save the baseline to a file | `06:00:00 INFO scale: idle drift +14 g over 2 h, re-zeroed` | Medium |
| 4 | Scale | Produce swapped for something of equal weight | Weight drops, then rises back, with no deposit | Flag remove-then-add as suspicious; document as a known limit | `14:20:03 WARN hub: remove-then-add (-450 g, +440 g), no deposit, flagged` | Medium |
| 5 | IR beam | Unplugged, or beam stays blocked (bill stuck, dirt, water on the lens) | Beam reads broken for over 2 s (depending on wiring, an unplugged receiver reads the same way) | Mark beam FAULT; stop counting it as payment; pause theft alerts so no customer is flagged; show the fault on the LAN page | `03:12:44 WARN beam: broken 2.0 s -> FAULT, deposits unverified`, then `03:22:47 INFO beam: clear, back to OK` | High |
| 6 | IR beam | Fake deposit (leaves, paper, a receipt) | The beam can't tell; owner's cash count doesn't match the deposit log | Daily deposit log the owner reconciles; narrow slot; documented limit | `14:02:11 INFO beam: deposit #37 (break 85 ms)` | High |
| 7 | GPIO interrupts | One deposit fires many interrupts (bounce, electrical noise) | Several edges within a few ms | Debounce: ignore edges within \~50 ms of the last one | `14:02:11 DEBUG beam: 4 edges in 12 ms -> 1 deposit` | Medium |
| 8 | GPIO interrupts | Event lost (handler busy when the next edge arrives) | Edge counter and processed-event counter disagree | Handler only timestamps and queues; processing happens elsewhere | `15:00:00 WARN beam: edges=120 processed=119, 1 lost` | Medium |
| 9 | Sensor process | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; waitpid() reports signal 9 or the exit code | Restart with backoff; hub marks that sensor stale until its first new reading | `03:12:44 WARN supervisor: scale_reader pid 812 killed by signal 9, restart 1/5`, then `03:12:45 INFO supervisor: scale_reader pid 845 up` | High |
| 10 | Sensor process | Hangs (alive but silent) | No heartbeat message for 10 s | Supervisor kills and restarts it | `09:40:10 WARN supervisor: beam_reader silent 10 s, SIGKILL + restart` | High |
| 11 | Sensor process | Restart storm (unplugged hardware crashes it on every start) | More than 5 restarts in 10 min | Stop restarting; mark the sensor OFFLINE; retry every 60 s | `03:14:02 ERROR supervisor: scale_reader 5 restarts in 10 min -> OFFLINE, retry 60 s` | Medium |
| 12 | Supervisor | Supervisor itself dies or hangs | systemd sees the exit or a missed watchdog ping | Run under systemd with Restart=always and WatchdogSec | journal: `supervisor.service: Main process exited, status=11/SEGV`, then `08:01:03 INFO startup: supervisor up` | Medium |
| 13 | IPC (readers to hub) | Messages lost or out of order (full queue, restart mid-message) | Sequence numbers skip or go backward | Drop stale messages; log the gap | `11:30:12 WARN hub: scale seq 4410 -> 4413, 2 lost` | Low |
| 14 | Matching logic | Honest customer flagged (window too short, paid before taking, two customers at once, bill missed by the beam) | A deposit arrives after the warning fired | Match deposits before or after a take; compare total grams to total deposits; staged response (chime, then alarm); cancel when the deposit arrives | `10:01:52 INFO hub: take at 10:01:05 matched after 47 s, warning cancelled` | High |
| 15 | Matching logic | Thief gets away (window too long) | Take still unmatched when the window closes; owner's stock count | Window tuned with timed test runs; alarm when it closes | `10:02:35 ALERT hub: take -450 g unmatched after 90 s -> alarm` | High |
| 16 | System clock | Wall time jumps (no battery-backed clock; network time sync after boot) | Jump of over 60 s between log lines | Time windows use CLOCK\_MONOTONIC; wall clock only stamps logs | `08:01:20 WARN clock: wall time jumped +3h12m, windows unaffected` | Medium |
| 17 | Logger (SD card) | Logs fill the card | Free space reported in the hourly heartbeat | Rotate and compress; cap sized so 48 h of logs fit | `12:00:00 WARN logger: disk 90% full, rotated hub.log` | Medium |
| 18 | Logger (SD card) | Power cut mid-write corrupts the last log line or the baseline file | On boot, no clean-shutdown line at the end; partial last line | Append-only log with fsync per batch; write the baseline to a temp file, then rename(); skip the partial line on boot | `08:01:03 WARN startup: no clean shutdown last run, skipped 1 partial line` | High |
| 19 | All processes | Memory leak (RSS grows over hours) | RSS climbs in the hourly heartbeat | Restart a process above its RSS cap; find the leak with ASan/valgrind before the soak | `13:00:00 INFO supervisor: heartbeat: scaled pid 845 up for 3600 s, last beat 0.4 s ago, rss 2104 kB, restarts 0` (one line per process, hourly), and `logicd: heartbeat: … deposits 30, weight removed 31 (-13950 g), …` | Medium |
| 20 | Power | Outage or unplugged cable | On boot, gap since the last heartbeat (exact only with an RTC battery or network time) | Autostart on boot; reload the saved baseline; log the downtime | `08:01:03 INFO startup: booted, last heartbeat 07:00:00` | High |
| 21 | Alert output (chime and LAN page) | Chime fails or LAN page unreachable | Self-test at startup; LAN page requests counted in the heartbeat | Every alert is also logged; the local chime needs no network | `08:01:04 ERROR alert: chime GPIO write failed` | Low |
| 22 | Decision process (`logicd`) | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; waitpid() reports signal 9 | Restart with backoff; `logd` keeps running; the sensors reconnect and send SENSOR_OK again before their readings count; a take still inside its window at the crash is lost (its decision never made); decisions already sent to `logd` are durable | `supervisor: logicd pid 92 killed by signal 9 (Killed)`, `supervisor: logicd: restart 1/5 in 100 ms`, `pird: INFO connected to logicd at …`, `logicd: sensor 0 healthy` | Medium |
| 23 | Logger process (`logd`) | Killed (kill -9) or crashes | Supervisor gets SIGCHLD; `logicd` sees the socket close | Restart with backoff; the recovery scan truncates any torn record and writes a RECOVERY marker; `logicd` keeps unacknowledged decisions and re-sends them after reconnecting; events sent while `logd` is down are counted as dropped (`logicd` heartbeat) | `supervisor: logd pid 91 killed by signal 9 (Killed)`, `logd: recovery: 812 records, 0 skipped, 0 bytes truncated, last seq 811`, RECOVERY record in the log | Medium |
 
Open question: the memo doesn't define the response yet. Rows 14, 15 and 21 assume a local chime, then an alarm, plus the LAN page. Texting the owner would break the handout's rule that the product's only network activity is its own LAN interface (Section 10.3).
 
### What to handle first
 
Build the 9 High-risk rows in this order. The first group is what graders test directly, during the soak and live at the demo.
 
1. **#1, #5, #9 Injected faults.** An unplugged sensor and a kill -9 are announced in the handout. Detection, degraded mode and recovery must all appear in the log.
2. **#10 Hung process.** A process that's alive but silent never sends SIGCHLD; only the heartbeat catches it.
3. **#14 and #15 Window calibration.** This is the memo's biggest stated risk. Time a few people paying with a stopwatch, and accept deposits before or after the take.
4. **#18 Power cut mid-write.** Brownouts corrupt SD cards (Section 17), and the soak runs on this exact hardware.
5. **#20 Power outage.** Outdoor power is unreliable; the booth must come back on its own.
6. **#6 Fake deposits.** An IR beam can't tell cash from leaves. Document it here and again in the evaluation report's limitations section.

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
| Verify payment | Bill validator that authenticates cash and reads the amount, far outside a $50–80 budget (Section 17) | IR break-beam across the deposit slot | Can't tell cash from leaves (row 6) or read the amount; we only know something was deposited |
| Know what was taken | Per-item sensing: a camera with item recognition, or one scale per slot | One load cell with an HX711 under the shelf | We know grams, not items; an equal-weight swap goes unseen (row 4). A camera would also need an approved pretrained model (Section 3.3) |
| Accurate weight | Weatherproof, temperature-compensated platform scale | Hobby load cell with an HX711 amplifier (bit-banged serial) | Drift and wind noise (rows 2–3), handled by re-zeroing and a steady-hold filter; resolution will be measured, not assumed |
| Respond to theft | Camera recording plus a text to the owner | Local chime, then alarm, plus the LAN page | Nothing identifies the thief, and the owner sees events only on the LAN page or log. Texts are ruled out by the LAN-only network rule (Section 10.3) |
| Stay powered | Weatherproof outlet with a UPS | To decide: wall adapter or battery pack | Any outage stops monitoring (row 20) |
| Survive weather | Rated outdoor enclosure | Sealed plastic container with drip loops (planned) | Most testing happens sheltered, so weather claims stay limited |
| Test data | Weeks of real booth traffic with labeled thefts | Staged events we provoke and label (taking without paying, paying late, dropping leaves, swapping weights), plus a replay harness for recorded sensor logs | Accuracy numbers come from staged thefts, not real thieves. Replayed data is labeled as replayed everywhere; the soak and demo run on live sensors (Section 5) |
 
**Narrowed claim:** the booth detects when weight leaves the shelf with no deposit inside the payment window, sounds a chime and then an alarm, and logs every take and deposit for the owner. False-alarm and miss rates are measured on staged events. It does not verify cash or identify thieves.
 
## AI-use plan
 
We use Claude Code in three ways. **Brainstorming:** in plan mode, before any multi-file change, it lays out design options with tradeoffs (matching deposits before or after a take, supervisor restart backoff, debounce timing), and we choose. **Writing code faster:** it drafts small diffs inside the session owner's own subsystem, following our CLAUDE.md. It edits files only when that partner approves, and nothing merges until build, tests and ASan pass and the other partner has reviewed it. **Testing:** it writes unit tests and labeled fixtures for the matching logic (pay-first, late payment, two customers, remove-then-add), helps build the replay harness, and debugs from real evidence we paste in (dmesg, timing captures, /proc/interrupts).
 
**What it doesn't do:** the running product never calls a model, and every detection and matching rule is one we can explain line by line at the defense. It never weakens or deletes a test to make the suite pass. The only networking code lives in the LAN interface, a hard constraint in our CLAUDE.md, so a grader can confirm the boundary in a minute. Each of us copies out our raw .jsonl transcripts at every milestone.
