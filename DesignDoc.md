# Design Notes -- The Krusty Krab (Parker Ellmann, Jordan Gama)
 
Last updated: Oct 20, 2026
 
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
| 19 | All processes | Memory leak (RSS grows over hours) | RSS climbs in the hourly heartbeat | Restart a process above its RSS cap; find the leak with ASan/valgrind before the soak | `13:00:00 INFO heartbeat: scale_reader alive rss=2.1MB takes=31 deposits=30` | Medium |
| 20 | Power | Outage or unplugged cable | On boot, gap since the last heartbeat (exact only with an RTC battery or network time) | Autostart on boot; reload the saved baseline; log the downtime | `08:01:03 INFO startup: booted, last heartbeat 07:00:00` | High |
| 21 | Alert output (chime and LAN page) | Chime fails or LAN page unreachable | Self-test at startup; LAN page requests counted in the heartbeat | Every alert is also logged; the local chime needs no network | `08:01:04 ERROR alert: chime GPIO write failed` | Low |
 
Open question: the memo doesn't define the response yet. Rows 14, 15 and 21 assume a local chime, then an alarm, plus the LAN page. Texting the owner would break the handout's rule that the product's only network activity is its own LAN interface (Section 10.3).
 
## What to handle first
 
Build the 9 High-risk rows in this order. The first group is what graders test directly, during the soak and live at the demo.
 
1. **#1, #5, #9 Injected faults.** An unplugged sensor and a kill -9 are announced in the handout. Detection, degraded mode and recovery must all appear in the log.
2. **#10 Hung process.** A process that's alive but silent never sends SIGCHLD; only the heartbeat catches it.
3. **#14 and #15 Window calibration.** This is the memo's biggest stated risk. Time a few people paying with a stopwatch, and accept deposits before or after the take.
4. **#18 Power cut mid-write.** Brownouts corrupt SD cards (Section 17), and the soak runs on this exact hardware.
5. **#20 Power outage.** Outdoor power is unreliable; the booth must come back on its own.
6. **#6 Fake deposits.** An IR beam can't tell cash from leaves. Document it here and again in the evaluation report's limitations section.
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
