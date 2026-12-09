# Evaluation: The Krusty Krab bouquet box

Parker Ellmann, Jordan Gama. CS 370 term project, M5. Data collected Dec 3–9, 2026.

This report measures the box against the evaluation plan in [DESIGN.md](DESIGN.md#evaluation-plan) (#1–#9) and the handout's Section 9. Every number below comes from a file in [`evaluation/`](evaluation/), copied byte for byte from the Pi. Where a planned measurement was not taken, we say so instead of estimating it.

## 1. Setup and how to reproduce

| | |
|---|---|
| Hardware | Raspberry Pi 3 Model B+ (Rev 1.4), 4 cores; PIR inside the cash box; load cell + HX711 under the shelf |
| OS | Raspberry Pi OS, Linux 6.18.50+rpt-rpi-v8 (aarch64), `PREEMPT` kernel |
| Box | Installed under systemd (`bouquetd.service`): `bouquetd` supervising `logd`, `logicd`, `scaled`, `pird` |
| CPU load | Run B alternates 1 h idle and 1 h loaded phases (7 of each); loaded = one busy loop per core (measured 99.8–99.9% busy; idle 4.2–4.3%). Run A had no load phases. |
| Power | Run B ran on a suitable dedicated supply. Laptop USB power was not enough: see Limitations. |

| Run | Command | Length | Build | Evidence |
|---|---|---|---|---|
| A. 48 h soak | `make soak48` | 48.0 h (Dec 3 23:04 → Dec 5 23:04) | `6b369f1` (same tree as `9b2a1c7`); its uncommitted Makefile/unit edits were merged unchanged as `512762e` | [`evaluation/soak-48hr-orig/`](evaluation/soak-48hr-orig/) |
| B. Evaluation soak | `make soak48 SOAK48_SECS=50400` | 14.0 h (Dec 8 17:02 → Dec 9 07:02), 4 kills, 6 staged trials | final build: `main`; rebuilding it reproduces the binary hashes in `meta.txt` | [`evaluation/soak-14hr/`](evaluation/soak-14hr/) |
| C. Polling bench | `make pollbench` | 20 pulses per mode and CPU phase | `47d3f34` | [`evaluation/pollbench/`](evaluation/pollbench/) |

Plots are redrawn with `python3 tools/plot_soak.py <run dir>`. Run A predates CPU sampling, so its RSS plot ([figure](evaluation/figures/soak48-rss.svg)) was drawn from a copy of `samples.tsv` with an empty `cpu_ticks` column added; the evidence file itself is unchanged.

## 2. Timing

Run B records three latencies per event, split by CPU phase: **detect** (sensor event → `logicd`), **store** (event → `logd` `write()`), and **durable** (decision received by `logd` → `fdatasync` returned). Run B, in ms:

| Metric | CPU | n | min | p50 | p90 | max |
|---|---|---|---|---|---|---|
| detect, `pird` | idle | 2 | 50.39 | 50.39 | 50.41 | 50.41 |
| detect, `pird` | loaded | 2 | 50.36 | 50.36 | 50.37 | 50.37 |
| detect, `scaled` | idle | 6 | 0.14 | 0.18 | 0.19 | 0.19 |
| detect, `scaled` | loaded | 6 | 0.16 | 0.18 | 2.80 | 2.80 |
| durable (decisions) | idle | 3 | 30.1 | 31.0 | 138.5 | 138.5 |
| durable (decisions) | loaded | 3 | 28.8 | 41.0 | 86.6 | 86.6 |
| store (other events) | idle | 13 | 80.7 | 200.6 | 200.8 | 201.0 |
| store (other events) | loaded | 10 | 41.3 | 199.9 | 203.4 | 218.9 |

*Nearest-rank percentiles, so with n < 10 the p90 is the maximum. p99 needs 100+ samples and is not reported. Two store samples logged at shutdown, after the last CPU phase ended (44–46 ms), are left out.*

What the numbers say:

- **Detection is fast and unaffected by load.** `pird`'s ~50 ms is almost entirely its own 50 ms debounce hold (`PIR_DEBOUNCE_MS`); the kernel-to-`logicd` part is under 0.5 ms. `scaled` reports 0.1–2.8 ms after its 2 s steady-weight hold ends.
- **5 of 6 decisions were on disk in under 100 ms**, the plan's target for the part of the path we built. The exception is an UNPAID at 138.5 ms (`logd` seq 8) in an *idle* phase, so it is not caused by CPU load; the other five took 29–87 ms. We have not traced the slow `fdatasync`; the SD card's write latency is the likely source, and 6 samples cannot say how often it happens.
- **Store latency sits at 200 ms by design, not by accident.** Non-decision records are buffered and written at most `LOG_FLUSH_MS` = 200 ms after arrival, so the p50 is the flush timer. Records that arrive in the same batch as a decision appear to be written with its sync instead, which would explain the 41–95 ms minimums. The one loaded sample above 204 ms (a DEPOSIT at 218.9 ms) is most likely the flush timer firing late under load.
- **Not measured:** the plan's headline number, UNPAID → speaker, because `alarmd` and the speaker are not built. The disk-stall test was not run either.

## 3. Resource footprint

**Steady state** (Run B, CPU % of one core from `/proc/<pid>/stat`, sampled every 60 s from 600 s into each process's life, 7 idle and 7 loaded 1 h phases; `footprint.tsv` rounds each sample to 0.01%, so p95 has two decimals):

| Process | RSS (kB) | CPU idle: mean / p95 | CPU loaded: mean / p95 |
|---|---|---|---|
| `bouquetd` | 2200 | 0.028 / 0.03 | 0.029 / 0.05 |
| `logd` | 1376–1440 | 0.010 / 0.02 | 0.011 / 0.03 |
| `logicd` | 1352–1364 | 0.010 / 0.02 | 0.011 / 0.03 |
| `scaled` | 2264 | 0.264 / 0.28 | 0.296 / 0.32 |
| `pird` | 1408–1416 | 0.010 / 0.02 | 0.012 / 0.03 |

The whole core uses about **0.3% of one core** (0.32% idle, 0.36% loaded) and **8.6 MB RSS**. `scaled` dominates because it wakes on every HX711 data-ready edge and bit-bangs 25 clock pulses per sample ([CPU plot](evaluation/soak-14hr/plots/cpu.svg)).

**Over 14 h on the final build** (Run B, [RSS plot](evaluation/soak-14hr/plots/rss.svg)): every process lifetime of 6 h or more (`bouquetd` 14.0 h, `logd` 11.2 h, `scaled` 11.2 h, `pird` 8.4 h, `logicd` 8.4 h) fits **0.0 kB** of growth; the shorter lifetimes either side of the injected kills also fit 0.0 kB but are too short to judge. fd counts were the same at start and end, zombies stayed at 0, and `logd` wrote 4 KiB in 14 h: **0.01 MB/day**.

**Over 48 h on an earlier build** (Run A, [RSS plot](evaluation/figures/soak48-rss.svg)): RSS was flat. A least-squares fit over each process lifetime of 6 h or more gives `bouquetd` +5.3 kB over 48 h (a single step from 2120 to 2124 kB at hour 16) and **0.0 kB** for every other lifetime (`logd`, `logicd`, both `scaled` lives, both `pird` lives). All are below the 64 kB leak threshold. File-descriptor counts were flat (the same at start and end; `bouquetd` read 7 instead of 8 in 2 of its 2,881 samples), zombies stayed at 0, and `logd` wrote 32 KiB in 48 h: **0.02 MB/day against a 33 MB/day budget**.

## 4. Domain metric: verdict accuracy

The product lives or dies by one question: did someone take a bouquet without paying? We staged trials on the live sensors (a real 205 g weight lifted off the shelf, and a real drop into the cash box) and compared `logd`'s decisions with the script:

| Expected \ logged | PAID | UNPAID | UNKNOWN | missed |
|---|---|---|---|---|
| PAID (honest customer), n = 4 | **4** | 0 | 0 | 0 |
| UNPAID (theft), n = 2 | 0 | **2** | 0 | 0 |

Run B: 6 of 6 (PAID UNPAID PAID PAID UNPAID PAID, the order in `meta.txt`), three in the first idle phase and three in the first loaded phase, scored by `soak48.sh` (`trials.txt`), with 0 extra decisions. **0 honest customers flagged, 2 of 2 thefts caught.** Run A also logged one PAID (108 g) and one UNPAID (106 g) during the soak; they were not scripted ahead of time, so they are not scored here. With 6 trials this shows the matching works, not that it meets the plan's ≥ 90% detection with confidence; see Limitations. The PIR go/no-go test (evaluation #1: 50 bills, 50 coins, false triggers per day) was not run.

## 5. Fault injection (failure rows 9, 22, 23)

Each run killed processes with `kill -9` while the box was live. "Back up" is the supervisor's `killed` line → `up` line; "healthy" is when the rest of the system accepted it again.

| Injected | Runs | Back up | Healthy again | What the system did (log evidence) |
|---|---|---|---|---|
| `kill -9 scaled` (row 9) | A, B | 109–120 ms | 2.1 s | `logicd: sensor 1 faulted … takes in its window end UNKNOWN`; restart 1/5 in 100 ms; `scaled: INFO no change while scaled was down` (saved baseline); `SENSOR_FAULT` then `SENSOR_OK` in `logd` |
| `kill -9 pird` (row 9) | A, B | 111–114 ms | 0.12 s | same pattern for sensor 0; `pird: INFO sensor checked, sending SENSOR_OK` |
| `kill -9 logicd` (row 22) | B | 106 ms | 1.2–1.3 s | `logd` kept running; both sensors reconnected and were accepted healthy; `logd` recorded `SENSOR_OK` from both |
| `kill -9 logd` (row 23) | B | 108 ms | 0.1 s (recovery scan done) | `logd: recovery: 30 records, 0 skipped, 0 bytes truncated, last seq 30`; `RECOVERY` record written; `logicd` dropped 0 events and had 0 unacked decisions |

Across all 6 kills: every process came back within 120 ms (target < 5 s), no verdict became UNPAID because of a fault, no zombies, fd counts flat, and both runs ended with an orderly `SHUTDOWN` record and 0 damaged records. `scaled` takes 2 s to be healthy because it must hold a steady weight before it trusts the scale again (`SCALE_STEADY_MS`); a take during those 2 s ends UNKNOWN, never UNPAID.

**Not injected:** unplugging a sensor (rows 1 and 5), a hung process via `SIGSTOP` (row 10), a restart storm (row 11), and the plan's 100 kills per child.

**One check failed: `logicd`'s hourly heartbeat line.** Run B's `summary.txt` reports `FAIL logicd heartbeat: 13 lines, longest gap 5037 s (limit 3660 s)`. The gap is caused by the injected `logicd` kill, not by an outage. `logicd` logged a heartbeat at 01:02:46, was killed at 01:26:42, and was back up in 106 ms. Its replacement times its hourly line from its own start and logs no heartbeat line at startup (only its `up:` line), so its first line came at 02:26:43 ("up 3600 s"). Liveness was never in doubt: `bouquetd`'s 02:02:43 heartbeat shows the new `logicd` up with its last beat 0.2 s old, and both sensors were accepted within 1.3 s of the kill. Two consequences remain:
- `logicd`'s event counts were missing from the log for 84 minutes.
- They restart from zero with each new `logicd`, so the last heartbeat of the run reads `PAID 0, UNPAID 0` even though six decisions were logged.

The fix, a heartbeat line at `logicd` startup as `bouquetd` already logs, is not made under the feature freeze.

## 6. Mechanism comparisons

### B. Interrupt-driven input vs. polling (Run C)

**Method.** `pird` (blocks in `poll()` on the libgpiod edge fd) against its polling build `pird --poll=10` (reads the line every 10 ms). The PIR was unplugged and GPIO27 drove the input through a jumper, so every edge had a known time. Idle cost: 30 s with the line quiet, from `/proc`. Latency: 20 pulses per mode, CPU idle and with one busy loop per core.

| Mode | CPU % | wakeups/s | detect p50 idle | detect p50 loaded | max (loaded) | event-time error (max) |
|---|---|---|---|---|---|---|
| interrupt | **0.000** | **1.0** | 50.32 ms | 52.34 ms | 55.00 ms | 1 ms |
| poll, 10 ms | 0.300 | 100.2 | 55.14 ms | 56.89 ms | 61.92 ms | 9 ms |

([plots](evaluation/pollbench/plots/)). 0 missed and 0 double detections in all 80 pulses.

**Conclusion.** Interrupts win on every axis we measured. At idle, which is almost all of a farm stand's day, the interrupt build used no measurable CPU and woke once per second (its own heartbeat), while polling woke **100 times as often** (target ≥ 10×: met). Polling also detected about 5 ms later at the median, because an edge waits up to one 10 ms period to be seen, and its recorded event time was off by up to 9 ms versus 1 ms. Under load the interrupt path slowed by only 2 ms. We did not run the 1 ms and 50 ms polling periods from the plan; 1 ms would close the latency gap at about 10× the wakeups again.

### C. Real-time scheduling for `scaled`

`scaled` runs under `SCHED_FIFO` (priority 10) with `mlockall()`, and discards any sample whose PD_SCK pulse stayed high longer than 50 µs (the datasheet's 60 µs limit minus a margin). No `SCHED_FIFO` or `mlockall` warning appears in any run, so the switch succeeded. **We still discard samples:** 672 per hour across Run A, and in Run B 664/h in idle phases vs. 273/h in loaded phases (summed from `scaled`'s per-minute `clock overruns` lines in `journal.log`). Each discard costs one sample, never a wrong weight, and every scripted trial still produced the right decision.

**Not measured:** the comparison this item needs, `SCHED_FIFO` vs. the default scheduler. Method to run: start `scaled` once as root (FIFO) and once without permission (falls back to the default scheduler, as the code allows), 1 h each with idle and loaded phases, and compare the overrun rate. Until then we cannot claim how much FIFO helps. The higher idle rate is unexplained; our leading guess is CPU frequency scaling (a slower core at idle stretches the GPIO calls inside a pulse), which the same runs with the `performance` governor would test.

## 7. Limitations

- **The final build ran 14 h, not 48 h.** Run A ran 48 h with two kills and passed every check, but it predates the product heartbeats: its log has no hourly heartbeat line with liveness, RSS and event counts, which the handout requires. Run B, on the final binaries, logs them and ran 14 h with all four kills. It passed every check except the `logicd` heartbeat gap (Section 5).
- **Laptop USB power browns the Pi out under load.** Two earlier soak attempts (Dec 7 and Dec 8), powered from a laptop's USB port, reset after about 5 h 20 min, both in the third loaded hour. After each reboot, `vcgencmd get_throttled` reported under-voltage and throttling since boot: `0x50005` at 44 °C after the first, so the cause was power and not heat, and `0x50000` after the second. These readings were taken on the Pi at the time and are not stored in `evaluation/`. A Pi 3B+ needs a 5.1 V / 2.5 A supply; a laptop port supplies less, which holds at idle but sags when all four cores are busy. The software logged no errors or restarts before either reset, and the journal simply stops. Those partial runs are not used as evidence here. Run B was powered from a suitable dedicated supply and completed all 14 h, including seven loaded hours.
- **Small samples.** 6 staged trials, 20 pulses per bench mode and 1–2 kills per fault type are enough to show each mechanism working, not enough for p99s or confident accuracy rates. The plan called for 100 kills per child and 50 bills plus 50 coins; we did not reach those counts.
- **Staged, not real, thefts.** Accuracy comes from trials we scripted with a single test weight. Real customers take several bouquets, pay with bills that may not trigger the PIR, or swap produce (failure row 4).
- **The PIR can't tell cash from leaves** (row 6), and evaluation #1, which decides whether it is reliable enough, was not run.
- **No alarm yet.** `alarmd` and the speaker are not built, so the plan's end-to-end alarm latency and the disk-stall test could not be measured. UNPAID is logged and shown, not sounded.
- **HX711 timing is tighter than planned.** Section 6C: hundreds of samples per hour are discarded even under `SCHED_FIFO`, and we have not yet measured the default-scheduler baseline that would show FIFO's effect.
- **Power loss recovery is untested on hardware.** `logd`'s recovery scan works after `kill -9` (0 bytes truncated), but the planned 20 power pulls (evaluation #8) were not run. The brownout resets above were real power losses, but the journal on the Pi is kept in RAM, so they left no boot-time evidence to inspect.
- **Startup timed from service start.** Startup was measured from service start (0 s to READY in every run), not from power-on over 20 boots (evaluation #7).

### Sanitizer coverage on the Pi

`make asan` runs the test suite under UndefinedBehaviorSanitizer only (`SAN := -fsanitize=undefined`), not AddressSanitizer. ASan cannot start on our Pi 3B+. Raspberry Pi OS's 64-bit kernel is built with a 39-bit user virtual address space (4 KB pages, 512 GB per process). The 64-bit ASan runtime needs a fixed shadow-memory reservation at an address beyond that range, so `mmap` returns `ENOMEM` and the program aborts before `main()`. We saw the same failure with gcc 14, with clang, with an empty `main()`, and with HWASan. Every `*-asan` target aborted before running a test, so we removed `-fsanitize=address` (commit 540e939) instead of keeping a target that silently tested nothing.

**The failure is the Pi's address space, not our code.** With ASan put back (`SAN := -O1 -fsanitize=address,undefined -fno-omit-frame-pointer`), `make docker-asan` on a Mac runs the same unit tests inside Docker's Linux environment, which has a larger address space. All of them passed. On Linux, ASan also runs LeakSanitizer by default, so that run found no heap, stack or global buffer overflows, no use-after-free, and no leaks in any code path the tests exercise. The abort on the Pi happens before `main()`, even for an empty program, so the problem is the platform, not a bug in our code.

**What the Pi build still covers:**
- UBSan: signed overflow, invalid shifts, misaligned access and out-of-bounds indexing of arrays whose size is known.
- `make memcheck` (valgrind) over the same tests: heap errors, uninitialized reads and leaks.
- The soak's RSS trend per process lifetime, as a leak check on the real hardware.

**What it does not cover:** ASan's stack and global overflow checks on the Pi itself. The Docker run covers those only for the paths the unit tests reach, not the daemons running against real sensors. Real ASan on the Pi would need a 48-bit-VA kernel or a 32-bit userland. Neither is our deployment configuration.
