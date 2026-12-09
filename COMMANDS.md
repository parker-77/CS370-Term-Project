# Bouquet box: commands

Every command for building, testing, running and checking the bouquet box.
Run the `make` commands from the repository root. The bouquet box software
only runs on Linux: the Raspberry Pi, or WSL or a Linux PC for development.

## Quick start

| What you want | Command |
|---|---|
| Build everything | `make` |
| Build and run the whole box here, Ctrl-C to stop | `make run` |
| Check it is healthy | `./build/bouquetctl status --data-dir run/data` |
| See what happened, in plain English | `./build/bouquetctl events --data-dir run/data` |
| Install on the Pi | `sudo make install && sudo make install-ui` |
| Start, stop or restart on the Pi | `sudo bouquetctl start`, `sudo bouquetctl stop`, `sudo bouquetctl restart` |
| Re-zero the scale (shelf empty) | `sudo bouquetctl tare` |
| Calibrate the scale from scratch | `sudo bouquetctl calibrate scale 1000 450` (1000 g reference mass, 450 g bouquet) |
| Calibrate the PIR (motion sensor) | `sudo bouquetctl calibrate pir` |

## Build

| Command | What it does |
|---|---|
| `make` (same as `make all`) | Builds the daemons into `build/`: bouquetd, logd and logicd; pird and scaled (only if libgpiod-dev is installed); and the interface, bouquetctl and bouquet_web. bouquetd needs libsystemd-dev. |
| `make ui` | Builds only the interface: `build/bouquetctl` and `build/bouquet_web`. |
| `make sensors` | Builds only pird and scaled. Prints a note and skips them if libgpiod-dev is missing. |
| `make clean` | Deletes `build/`. |
| `make help` | Prints a short list of the targets. |

Missing libraries: `sudo apt install libsystemd-dev libgpiod-dev pkg-config`.

## Run

### `make run`: everything at once, in the foreground

Builds everything, then starts:

- **bouquetd**, the supervisor. It starts logd, logicd, and scaled and pird if they were built, and restarts any of them that crash.
- **bouquet_web**, the LAN status page, at <http://127.0.0.1:8370/>.

Press **Ctrl-C** to stop both. This needs no root and doesn't use systemd.

| Setting | Default | Meaning |
|---|---|---|
| `RUN_BIND` | `127.0.0.1` | Address the page listens on. Use `RUN_BIND=0.0.0.0` to reach it from other machines on the LAN. |
| `RUN_PORT` | `8370` | Port of the page. |
| `RUN_DATA` | `run/data` | Where logd writes the event log. |
| `RUN_SOCK` | `/tmp/bouquet-run-<uid>` | Where the daemons' sockets go. Under WSL this must be on the Linux filesystem, not `/mnt/c` or `/mnt/f`. |

Example: `make run RUN_BIND=0.0.0.0 RUN_PORT=9000`

Notes:

- **Without sensor hardware**, on a laptop or in WSL, the sensor daemons report faults. That's expected.
- **The page shows DEGRADED** under `make run`, with "bouquetd is running outside systemd". The page asks systemd about `bouquetd.service`, and systemd isn't running the box in this mode, so it finds `bouquetd` in `/proc` instead and infers each daemon's state from whether its process exists. If `bouquetd.service` isn't installed at all, it shows "CORE DOWN". The events table always shows the log.
- **Never run `make run` and the systemd units together.** Both start `pird` and `scaled`, and the second one fails with "Device or resource busy" on the GPIO line. Stop the units first: `sudo bouquetctl stop`. The units restart on every boot once enabled.

### On the Pi: through systemd

Install once:

```
sudo make install          # daemons and bouquetd.service
sudo make install-ui       # bouquetctl, bouquet_web and bouquet-ui.service
sudo systemctl enable bouquetd bouquet-ui   # start both at every boot
```

Then use `bouquetctl start`, `stop` and `restart`, described below.

## The interface: `bouquetctl`

Usage: `bouquetctl VERB [options]`. Add `--help` for the built-in help.

### Checking the box (read-only, no root)

These never change anything.

| Command | What it shows |
|---|---|
| `bouquetctl status` | One screen: is the core running, each daemon's state, each sensor (OK, FAULT, DOWN or UNKNOWN, with the reason), and the last verdict (PAID, UNPAID, …). |
| `bouquetctl events` | The newest 20 events from the binary log, in plain English, oldest first. For example: "weight removed 412 g", "deposit", "PAID: 412 g taken, matched to a deposit", "UNPAID: 410 g taken, no deposit in the window". A `!` marks an alert. |
| `bouquetctl health` | The numbers: pid, uptime, memory, open files and CPU for each process; how often systemd has restarted the core; log size, damage and gaps; disk use; event counts this boot. A child that `bouquetd` restarted shows a new pid and a short uptime; per-child restart counts are in `bouquetd`'s hourly heartbeat in the journal. |

Options for `status`, `events` and `health`:

| Option | Meaning |
|---|---|
| `--data-dir DIR` | logd's directory. Default `/var/lib/bouquet`. Use `run/data` after `make run`. |
| `--unit UNIT` | systemd unit of the core. Default `bouquetd.service`. |
| `--max-records N` | Read at most the newest N records. Default 20000. |
| `--json` | Print JSON instead of text, for scripts. |

Options for `events` only:

| Option | Meaning |
|---|---|
| `-n N`, `--count N` | Show the newest N matching events. Default 20. |
| `--type T1,T2` | Only these types: DEPOSIT, WEIGHT_DELTA, SENSOR_FAULT, SENSOR_OK, PAID, UNPAID, UNKNOWN, DONATION, GAP, RECOVERY, SHUTDOWN. |
| `--alerts` | Only alerts: UNPAID, UNKNOWN, SENSOR_FAULT, GAP, RECOVERY. |

Examples:

```
bouquetctl status
bouquetctl events -n 100
bouquetctl events --alerts
bouquetctl events --type PAID,UNPAID
bouquetctl health --json
```

### Starting and stopping the box (needs root)

These ask systemd to start or stop the installed units. They need `sudo`, and
fail with a message rather than asking for a password.

| Command | What it does |
|---|---|
| `sudo bouquetctl start` | Starts the core (`bouquetd.service`, which starts logd, logicd, scaled and pird), then the LAN page (`bouquet-ui.service`). |
| `sudo bouquetctl stop` | Stops the LAN page, then the core. |
| `sudo bouquetctl restart` | Restarts the core, then the LAN page. |

Each one takes one optional target:

| Target | Units |
|---|---|
| `all` (default) | The core and the LAN page. |
| `core` | Only `bouquetd.service`. |
| `ui` | Only `bouquet-ui.service`. |

Options: `--unit UNIT` (the core's unit) and `--ui-unit UNIT` (the page's unit).

Examples: `sudo bouquetctl restart core`, `sudo bouquetctl stop ui`

If one unit fails, the others are still tried, and the message names the unit
that failed.

### Taring and calibrating the sensors (needs root)

These change the box's calibration files in `/var/lib/bouquet`. They run in
the terminal at the box, because they ask you to empty the shelf or drop a
test bill and press Enter. They're not on the LAN page, which stays read-only,
so nobody on the network can re-zero the scale.

| Command | What it does |
|---|---|
| `sudo bouquetctl tare` | **Re-zero the scale.** Empty the shelf, press Enter, and the empty reading becomes the new zero. The calibrated gain and bouquet weight are kept. If the shelf reads half a bouquet or more from the old zero, it's refused, since that's a bouquet left on the shelf rather than drift. |
| `sudo bouquetctl tare --force` | The same, but accepts a big change, e.g. after moving the shelf or swapping its tray. |
| `sudo bouquetctl calibrate scale REFERENCE_G BOUQUET_G` | **Full scale calibration.** Weighs the empty shelf, then a known reference mass of REFERENCE_G grams. BOUQUET_G is one typical bouquet: half of it is the smallest change counted as a take or a restock. Example: `sudo bouquetctl calibrate scale 1000 450`. Do this once after building the box, or after changing the load cell. |
| `sudo bouquetctl calibrate pir` | **Calibrate the PIR (motion sensor) in the deposit box.** First it watches the slot for 30 s with nobody there: any trigger means the PIR is too sensitive or sees outside the box. Then you drop a test bill through the slot at least 3 times and press Enter. It times how long the PIR holds after each drop and sets the stuck-line limit from that. |
| `sudo bouquetctl calibrate pir --quiet 60` | The same with a longer watch of the empty slot (5 to 600 s). |

What happens each time:

1. If `bouquetd.service` is running, it's stopped first, because scaled and pird hold the sensors' GPIO lines.
2. If scaled or pird is still running outside systemd, e.g. under `make run`, it stops with exit 5. Ctrl-C the `make run` first.
3. The sensor tool runs in your terminal: `scaled --tare`, `scaled --calibrate` or `pird --calibrate`. Ctrl-C aborts it, and nothing is saved.
4. The core is started again if it was running before, **even if the tool failed**, so a calibration never leaves the box down. The daemons read the new files as they start.

| Option | Default | Meaning |
|---|---|---|
| `--state-dir DIR` | `/var/lib/bouquet` | Where `calibration.bin` and `pir_calibration.bin` live. |
| `--bin-dir DIR` | `/usr/local/bin` | Where scaled and pird are installed. Use `--bin-dir build` to run the ones from a dev build. |
| `--unit UNIT` | `bouquetd.service` | The core's unit, which is stopped and started again. |

PIR calibration rules (from `src/sensors/pir_logic.c`):

- Any trigger during the quiet watch, or a line stuck active, is refused. Turn the PIR's sensitivity pot down or shield it.
- Fewer than 3 timed drops is refused.
- A hold shorter than twice the debounce (100 ms) is refused: turn the time pot up.
- A hold longer than 20 s is refused, because close deposits would merge: turn the time pot down.
- The stuck limit is 2 × the longest hold + 10 s, and never lower than the 30 s default.
- Without `pir_calibration.bin`, or with a damaged one, pird uses the 30 s default, so deposits are still counted.

The tools can also be run directly, with the core stopped:

| Command | What it does |
|---|---|
| `scaled --tare [--force] [--state-dir DIR]` | Re-zero, as above. Needs an existing `calibration.bin`. |
| `scaled --calibrate REFERENCE_G BOUQUET_G [--state-dir DIR]` | Full scale calibration, as above. |
| `scaled --raw [--state-dir DIR]` | Raw HX711 readings (and grams, if calibrated) until Ctrl-C, as hardware evidence. |
| `pird --calibrate [--quiet SECONDS] [--state-dir DIR]` | PIR calibration, as above. |

### Exit codes

| Code | Meaning |
|---|---|
| 0 | OK. For `status`: the core is up, every daemon is up and both sensors are OK. |
| 1 | `status`: degraded or unknown, e.g. the core is starting or a daemon or sensor isn't OK. |
| 2 | `status`: the core is down (`bouquetd.service` isn't active). |
| 3 | Bad usage: an unknown verb or option, or a bad value. |
| 4 | The event log couldn't be read (`events`, `health`). |
| 5 | `start`, `stop`, `restart`, `tare`, `calibrate`: systemd refused or failed, or another process still holds the sensor. |
| 6 | `tare`, `calibrate`: the tool failed, refused the reading, or was aborted. Nothing was saved. |

## The LAN page: `bouquet_web`

A read-only web page with the same information as `status`, `events` and
`health`. It refreshes on its own. On the Pi it runs as `bouquet-ui.service`
at `http://<pi-address>:8370/`. It only serves machines on the local network.

| Option | Default | Meaning |
|---|---|---|
| `--bind IPV4` | `0.0.0.0` | Address to listen on. |
| `--port N` | `8370` | TCP port. |
| `--allow CIDR,...` | Local and private networks only | Which clients are served. |
| `--data-dir DIR` | `/var/lib/bouquet` | logd's directory. |
| `--unit UNIT` | `bouquetd.service` | systemd unit of the core. |

## Tests

| Command | What it runs |
|---|---|
| `make test` | All the unit tests, with fake sensors and no hardware. |
| `make asan` | The same tests with the undefined-behaviour sanitizer. |
| `make memcheck` | The same tests under valgrind, checking for leaks and memory errors. |
| `make check` | `all`, `test`, `asan`, `memcheck`, and the `ipc`, `logicd`, `child` and `supervisor` test and asan pairs below. Linux only. The sensor tests, plot test, soaks and benches are run separately. |
| `make ipc-test`, `make ipc-asan` | logd and its socket protocol. Run from the Linux filesystem under WSL. |
| `make logicd-test`, `make logicd-asan` | The real logd and logicd together, with fake sensors. |
| `make child-test`, `make child-asan` | How bouquetd starts its children. |
| `make supervisor-test`, `make supervisor-asan` | bouquetd supervising stand-in children. Needs libsystemd-dev. |
| `make sensor-test`, `make sensor-asan` | pird and scaled's side of the logicd protocol. |
| `sudo make soakcheck [SOAK_SECS=3600]` | On the Pi with live sensors: runs the whole box for an hour, kills scaled at 1/3 and pird at 2/3 of the run, and checks it recovered. Evidence goes to `build/soak/<time>/`. Stop `bouquetd.service` first. Needs root, because `/var/lib/bouquet` belongs to root. Not part of `make check`. |
| `make soak48 [SOAK48_SECS=172800] [SOAK48_OUT=soak48] [SOAK48_LOAD_SECS=3600]` | The 48 h soak on the installed box: `sudo make install install-ui` first. Runs in the background under systemd (it survives logging out; follow it with `journalctl -u bouquet-soak48 -f`), kills scaled, pird, logicd and logd at 1/5, 2/5, 3/5 and 4/5 of the run (9.6, 19.2, 28.8 and 38.4 h; the times are in `meta.txt` and the soak's journal at the start), then saves the evidence in `soak48/`: logd's raw log byte for byte (`raw/`, with `SHA256SUMS`), `events.txt` (readable), `events.json`, `journal.log` and `summary.txt` (PASS/FAIL). Moves the old log aside first (kept in `/var/lib/bouquet/pre-soak48-<time>/`) and puts the box back into service at the end. Also checks the timestamped `startup:` line and the heartbeat log (`heartbeats.txt`: every process's liveness and RSS from bouquetd, cumulative counts from logicd) at least once per interval. Dry run with a 1-minute heartbeat: `make clean && make HEARTBEAT_LOG_MS=60000 && sudo make install install-ui`, then `make soak48 SOAK48_SECS=900 SOAK48_OUT=build/soak48-dry HEARTBEAT_LOG_MS=60000`; rebuild without it and reinstall before the real run. |
| (soak48 latency) | The soak alternates CPU phases of `SOAK48_LOAD_SECS` each, starting idle: idle, loaded (one busy loop per core), idle, and so on. `phases.txt` records each phase's measured CPU busy %. logicd and logd log a `latency:` line per event and decision, and the summary has n/min/p50/p90/p99/max per metric and phase (`latency.tsv`). **Run staged trials (deposit and take) in both idle and loaded phases**, or the detect check fails. Short dry run, after the 1-minute heartbeat build above: `make soak48 SOAK48_SECS=300 SOAK48_LOAD_SECS=60 SOAK48_OUT=build/soak48-dry HEARTBEAT_LOG_MS=60000`, triggering the sensors by hand in each minute. |
| (soak48 footprint) | Every 60 s sample also records each process's CPU ticks. `footprint.tsv` and the summary give RSS and CPU % per process at steady state (10 min or more into a pid's life), split by idle and loaded phase. Each process lifetime of 6 h or more must show fitted RSS growth of no more than 64 kB, or the leak check fails. Plots are written to `plots/` (`rss.svg`, `cpu.svg`, `latency.svg`). |
| (soak48 faults and trials) | `faults-report.md` has one section per kill: what was injected (pid, time, CPU phase, DESIGN.md row 9, 22 or 23), what the system did (soak48's checks) and the journal and record excerpts that prove it. Accuracy: `SOAK48_TRIALS` (default `PAID UNPAID PAID`) is aligned with the logged decisions by order (edit distance). Each trial is logged correctly, misclassified (e.g. PAID logged as UNPAID) or missed, and decisions with no trial are extras. The summary has a confusion table, and `trials.txt` has each row. PASS only if every trial is logged correctly; extras don't fail it. At the box, a PAID trial is take a bouquet and pay; an UNPAID trial is take one, don't pay, and wait 90 s for the window to close. Stay 3 minutes clear of each kill (a logicd kill loses a take in progress). To cover both CPU phases, run the sequence twice: `SOAK48_TRIALS="PAID UNPAID PAID PAID UNPAID PAID"`, one set in an idle hour and one in a loaded hour. The logd-kill check compares logicd's heartbeats before and after, so a short dry run needs `HEARTBEAT_LOG_MS` (e.g. 60000). |
| `make plots [SOAK=soak48]` | Redraws a soak's SVG plots from its files (`tools/plot_soak.py`, Python standard library only), e.g. on the Mac after copying `soak48/` over. |
| `make plot-test` | Runs the plotter on the fixture in `tests/fixtures/soak-mini/` and parses each SVG back as XML. Not part of `make test`. |
| `make pirbench` | Builds `build/pirbench`, the evaluation #4 bench tool. It drives GPIO27 into the PIR input and times pird's detection. Linux with libgpiod. |
| `make pollbench [BENCH_MODES="irq poll=1 poll=10 poll=50"] [BENCH_PULSES=200] [BENCH_IDLE_SECS=300] [BENCH_OUT=pollbench]` | Evaluation #4, interrupt-driven vs polling pird. **First unplug the PIR's plug and jumper pin 13 (GPIO27) to pin 15 (GPIO22)**; undo both afterwards. It stops the box, then for each mode measures idle cost (CPU %, wakeups/s, mean idle time) and detection latency with the CPU idle and with every core busy, then restarts the box. Takes about 12 min per mode; runs in the background (`journalctl -u bouquet-pollbench -f`). Writes `REPORT.md` (method, data, results against the DESIGN.md targets, conclusion left for us), raw TSVs and `plots/`. Short trial: `make pollbench BENCH_MODES="irq poll=10" BENCH_PULSES=20 BENCH_IDLE_SECS=30 BENCH_OUT=build/pollbench-dry`. |
| `make docker-image`, then `make docker-check` | All of `make check` inside a container, for macOS or a machine without the libraries. |
| `make docker-<target>` | Any one target that `make check` runs (e.g. `docker-asan`, `docker-supervisor-test`), inside the container. |

A change is only done when `make`, `make test` and `make asan` all pass.
