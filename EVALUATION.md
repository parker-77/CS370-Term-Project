# Evaluation: The Krusty Krab bouquet box

Parker Ellmann, Jordan Gama. CS 370 term project, M5. Data collected Dec 3–8, 2026.

This report measures the box against the evaluation plan in [DESIGN.md](DESIGN.md#evaluation-plan) (#1–#9) and the handout's Section 9. Every number below comes from a file in [`evaluation/`](evaluation/), copied byte for byte from the Pi. Where a planned measurement was not taken, we say so instead of estimating it.

## 1. Setup and how to reproduce

| | |
|---|---|
| Hardware | Raspberry Pi 3 Model B+ (Rev 1.4), 4 cores; PIR inside the cash box; load cell + HX711 under the shelf |
| OS | Raspberry Pi OS, Linux 6.18.50+rpt-rpi-v8 (aarch64), `PREEMPT` kernel |
| Box | Installed under systemd (`bouquetd.service`): `bouquetd` supervising `logd`, `logicd`, `scaled`, `pird` |
| CPU load | Runs B and C alternate idle and loaded phases (1 h each in B, 1 min in C); loaded = one busy loop per core (measured 99.3–99.9% busy; idle 4.2–4.8%). Run A had no load phases. |

| Run | Command | Length | Build | Evidence |
|---|---|---|---|---|
| A. 48 h soak | `make soak48` | 48.0 h (Dec 3 23:04 → Dec 5 23:04) | commit `6b369f1` + local Makefile/unit edits | [`evaluation/soak-48hr-orig/`](evaluation/soak-48hr-orig/) |
| B. Evaluation soak | `make soak48 SOAK48_SECS=21600` | planned 6 h; **died at 5.4 h** (power) | `1d0b971` + uncommitted edits; binary hashes in `meta.txt` | [`evaluation/soak-6hr-fail/`](evaluation/soak-6hr-fail/) |
| C. Short soak | `make soak48 SOAK48_SECS=480` | 8 min, 4 kills, 3 staged trials | same tools as B | [`evaluation/soak-8m-pass/`](evaluation/soak-8m-pass/) |
| D. Polling bench | `make pollbench` | 20 pulses per mode and CPU phase | `47d3f34` | [`evaluation/pollbench/`](evaluation/pollbench/) |

Plots are redrawn with `python3 tools/plot_soak.py <run dir>`. Run A predates CPU sampling, so its RSS plot ([figure](evaluation/figures/soak48-rss.svg)) was drawn from a copy of `samples.tsv` with an empty `cpu_ticks` column added; the evidence file itself is unchanged.

## 2. Timing (evaluation #3)

Runs B and C record three latencies per event, split by CPU phase: **detect** (sensor event → `logicd`), **store** (event → `logd` `write()`), and **durable** (decision received by `logd` → `fdatasync` returned). Runs B and C combined, in ms:

| Metric | CPU | n | min | p50 | p90 | max |
|---|---|---|---|---|---|---|
| detect, `pird` | idle | 3 | 50.35 | 50.37 | 50.40 | 50.40 |
| detect, `pird` | loaded | 3 | 50.35 | 50.37 | 52.28 | 52.28 |
| detect, `scaled` | idle | 9 | 0.11 | 0.17 | 0.19 | 0.19 |
| detect, `scaled` | loaded | 8 | 0.15 | 0.18 | 1.09 | 1.09 |
| durable (decisions) | idle | 5 | 32.0 | 77.9 | 87.3 | 87.3 |
| durable (decisions) | loaded | 4 | 38.1 | 75.0 | 88.4 | 88.4 |
| store (other events) | idle | 18 | 82.5 | 200.5 | 200.8 | 200.8 |
| store (other events) | loaded | 19 | 86.4 | 200.6 | 201.0 | 201.6 |

*Nearest-rank percentiles, so with n < 10 the p90 is the maximum. p99 needs 100+ samples and is not reported. Two store samples Run C logged at shutdown, after its last CPU phase ended (110–111 ms), are left out.*

What the numbers say:

- **Detection is fast and unaffected by load.** `pird`'s ~50 ms is almost entirely its own 50 ms debounce hold (`PIR_DEBOUNCE_MS`); the kernel-to-`logicd` part is under 0.4 ms. `scaled` reports 0.1–1.1 ms after its 2 s steady-weight hold ends.
- **Every decision was on disk in under 89 ms** (9 of 9), idle or loaded, which is inside the plan's 100 ms target for the part of the path we built.
- **Store latency sits at 200 ms by design, not by accident.** Non-decision records are buffered and written at most `LOG_FLUSH_MS` = 200 ms after arrival, so the p50 is the flush timer. Records that arrive in the same batch as a decision appear to be written with its sync instead, which would explain the 82–88 ms minimums.
- **Not measured:** the plan's headline number, UNPAID → speaker, because `alarmd` and the speaker are not built. The disk-stall test was not run either.

## 3. Resource footprint (evaluation #9)

**Steady state** (Run B, CPU % of one core from `/proc/<pid>/stat`, sampled every 60 s, 1 h phases):

| Process | RSS (kB) | CPU idle: mean / p95 | CPU loaded: mean / p95 |
|---|---|---|---|
| `bouquetd` | 2200 | 0.026 / 0.033 | 0.029 / 0.049 |
| `logd` | 1376–1440 | 0.008 / 0.017 | 0.009 / 0.017 |
| `logicd` | 1360–1364 | 0.009 / 0.017 | 0.010 / 0.033 |
| `scaled` | 2264 | 0.266 / 0.283 | 0.301 / 0.317 |
| `pird` | 1412–1416 | 0.009 / 0.017 | 0.011 / 0.033 |

The whole core uses about **0.3% of one core** (0.32% idle, 0.36% loaded) and **8.6 MB RSS**. `scaled` dominates because it wakes on every HX711 data-ready edge and bit-bangs 25 clock pulses per sample ([CPU plot](evaluation/soak-6hr-fail/plots/cpu.svg)).

**Over 48 h** (Run A, [RSS plot](evaluation/figures/soak48-rss.svg)): RSS was flat. A least-squares fit over each process lifetime of 6 h or more gives `bouquetd` +5.3 kB over 48 h (a single step from 2120 to 2124 kB at hour 16) and **0.0 kB** for every other lifetime (`logd`, `logicd`, both `scaled` lives, both `pird` lives). All are below the 64 kB leak threshold. File-descriptor counts were flat (the same at start and end; `bouquetd` read 7 instead of 8 in 2 of its 2,881 samples), zombies stayed at 0, and `logd` wrote 32 KiB in 48 h: **0.02 MB/day against a 33 MB/day budget**.

## 4. Domain metric: verdict accuracy (evaluation #2)

The product lives or dies by one question: did someone take a bouquet without paying? We staged trials on the live sensors (a real weight lifted off the shelf, 205 g in Run C, and a real drop into the cash box) and compared `logd`'s decisions with the script:

| Expected \ logged | PAID | UNPAID | UNKNOWN | missed |
|---|---|---|---|---|
| PAID (honest customer), n = 6 | **6** | 0 | 0 | 0 |
| UNPAID (theft), n = 3 | 0 | **3** | 0 | 0 |

Run C: 3 of 3, scored by `soak48.sh` (`trials.txt`). Run B: 6 of 6 (PAID UNPAID PAID PAID UNPAID PAID, matching `meta.txt` in order). Run B died before its scorer ran, so we matched the decisions by hand from the `durable` lines in `journal.log`. **0 honest customers flagged, 3 of 3 thefts caught.** Run A also logged one PAID (108 g) and one UNPAID (106 g) during the soak; they were not scripted ahead of time, so they are not scored here. With 9 trials this shows the matching works, not that it meets the plan's ≥ 90% detection with confidence; see Limitations. The PIR go/no-go test (evaluation #1: 50 bills, 50 coins, false triggers per day) was not run.

## 5. Fault injection (evaluation #5, failure rows 9, 22, 23)

Each run killed processes with `kill -9` while the box was live. "Back up" is the supervisor's `killed` line → `up` line; "healthy" is when the rest of the system accepted it again.

| Injected | Runs | Back up | Healthy again | What the system did (log evidence) |
|---|---|---|---|---|
| `kill -9 scaled` (row 9) | A, B, C | 113–120 ms | 2.1–2.2 s | `logicd: sensor 1 faulted … takes in its window end UNKNOWN`; restart 1/5 in 100 ms; `scaled: INFO no change while scaled was down` (saved baseline); `SENSOR_FAULT` then `SENSOR_OK` in `logd` |
| `kill -9 pird` (row 9) | A, B, C | 107–112 ms | 0.11 s | same pattern for sensor 0; `pird: INFO sensor checked, sending SENSOR_OK` |
| `kill -9 logicd` (row 22) | B, C | 103–114 ms | 1.3–1.7 s | `logd` kept running; both sensors reconnected and were accepted healthy; 0 events dropped (Run C) |
| `kill -9 logd` (row 23) | B, C | 102–105 ms | 0.1 s (recovery scan done) | `logd: recovery: 30 records, 0 skipped, 0 bytes truncated, last seq 30`; `RECOVERY` record written; `logicd` dropped 0 events and had 0 unacked decisions |

Across all 10 kills: every process came back within 120 ms (target < 5 s), no verdict became UNPAID because of a fault, no zombies, fd counts flat, and every run ended with an orderly `SHUTDOWN` record and 0 damaged records, except Run B, which never reached its end. `scaled` takes 2 s to be healthy because it must hold a steady weight before it trusts the scale again (`SCALE_STEADY_MS`); a take during those 2 s ends UNKNOWN, never UNPAID.

**Not injected:** unplugging a sensor (rows 1 and 5), a hung process via `SIGSTOP` (row 10), a restart storm (row 11), and the plan's 100 kills per child. One **unplanned** fault happened: Run B lost power at 5.4 h (row 20). The journal stops mid-run at 16:23:26 with no shutdown, but the board was not brought back up during the soak, so we have no recovery evidence from it (see Limitations).

## 6. Mechanism comparisons

### B. Interrupt-driven input vs. polling (evaluation #4, Run D)

**Method.** `pird` (blocks in `poll()` on the libgpiod edge fd) against its polling build `pird --poll=10` (reads the line every 10 ms). The PIR was unplugged and GPIO27 drove the input through a jumper, so every edge had a known time. Idle cost: 30 s with the line quiet, from `/proc`. Latency: 20 pulses per mode, CPU idle and with one busy loop per core.

| Mode | CPU % | wakeups/s | detect p50 idle | detect p50 loaded | max (loaded) | event-time error (max) |
|---|---|---|---|---|---|---|
| interrupt | **0.000** | **1.0** | 50.32 ms | 52.34 ms | 55.00 ms | 1 ms |
| poll, 10 ms | 0.300 | 100.2 | 55.14 ms | 56.89 ms | 61.92 ms | 9 ms |

([plots](evaluation/pollbench/plots/)). 0 missed and 0 double detections in all 80 pulses.

**Conclusion.** Interrupts win on every axis we measured. At idle, which is almost all of a farm stand's day, the interrupt build used no measurable CPU and woke once per second (its own heartbeat), while polling woke **100 times as often** (target ≥ 10×: met). Polling also detected about 5 ms later at the median, because an edge waits up to one 10 ms period to be seen, and its recorded event time was off by up to 9 ms versus 1 ms. Under load the interrupt path slowed by only 2 ms. We did not run the 1 ms and 50 ms polling periods from the plan; 1 ms would close the latency gap at about 10× the wakeups again.

### C. Real-time scheduling for `scaled`

`scaled` runs under `SCHED_FIFO` (priority 10) with `mlockall()`, and discards any sample whose PD_SCK pulse stayed high longer than 50 µs (the datasheet's 60 µs limit minus a margin). No `SCHED_FIFO` or `mlockall` warning appears in any run, so the switch succeeded. **We still discard samples:** 672 per hour across Run A, and in Run B 645/h in idle phases vs. 280/h in loaded phases. Each discard costs one sample, never a wrong weight, and every scripted trial still produced the right decision.

**Not measured:** the comparison this item needs, `SCHED_FIFO` vs. the default scheduler. Method to run: start `scaled` once as root (FIFO) and once without permission (falls back to the default scheduler, as the code allows), 1 h each with idle and loaded phases, and compare the overrun rate. Until then we cannot claim how much FIFO helps. The higher idle rate is unexplained; our leading guess is CPU frequency scaling (a slower core at idle stretches the GPIO calls inside a pulse), which the same runs with the `performance` governor would test.

## 7. Limitations

- **The full-length soak on the final build is still owed.** Run A ran 48 h with two kills and passed every check, but it predates the product heartbeats: its log has no hourly heartbeat line with liveness, RSS and event counts, which the handout requires. Run B, the build that logs them, died at 5.4 h. The cause: the Pi was powered from a teammate's laptop, the laptop restarted for an update, and the board lost power. The rerun needs a dedicated 5 V / 2.5 A supply.
- **Small samples.** 9 staged trials, 20 pulses per bench mode and 3–10 kills per fault type are enough to show each mechanism working, not enough for p99s or confident accuracy rates. The plan called for 100 kills per child and 50 bills plus 50 coins; we did not reach those counts.
- **Staged, not real, thefts.** Accuracy comes from trials we scripted with a single test weight. Real customers take several bouquets, pay with bills that may not trigger the PIR, or swap produce (failure row 4).
- **The PIR can't tell cash from leaves** (row 6), and evaluation #1, which decides whether it is reliable enough, was not run.
- **No alarm yet.** `alarmd` and the speaker are not built, so the plan's end-to-end alarm latency and the disk-stall test could not be measured. UNPAID is logged and shown, not sounded.
- **HX711 timing is tighter than planned.** Section 6C: hundreds of samples per hour are discarded even under `SCHED_FIFO`, and we have not yet measured the default-scheduler baseline that would show FIFO's effect.
- **Power loss recovery is untested on hardware.** `logd`'s recovery scan works after `kill -9` (0 bytes truncated), but the planned 20 power pulls (evaluation #8) were not run, and Run B's real outage left no restart to inspect.
- **Reproducibility gaps.** Runs A and B were built from worktrees with uncommitted edits. Their `meta.txt` files record the exact binary hashes, but no single commit reproduces them. Startup was measured from service start (0 s to READY in every run), not from power-on over 20 boots (evaluation #7).
