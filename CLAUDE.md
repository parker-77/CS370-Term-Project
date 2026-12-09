# The Krusty Krab: team rules
 
Guidance for Claude Code when working in this repository.
 
## Project Overview
 
This is a **bouquet box**: an unattended, honor-system flower stand built on a
Raspberry Pi. Bouquets are placed in the box; a customer opens it, takes a
bouquet, and deposits payment through a one-way slot (money cannot be
retrieved once inserted). The Pi uses a **motion sensor** and a **weight
sensor** to observe activity at the box (e.g., detecting when someone
approaches/opens it, and tracking bouquet inventory and/or payment via
weight changes).
 
The box is built and runs (M5, Dec 2026): `bouquetd` supervises `logd`,
`logicd`, `scaled` and `pird`, and `bouquetctl` plus the LAN page show the
results. README.md takes a clean Pi to a running box; DESIGN.md is the design
as built, with a changelog since M2.
 
## Team
 
This is a two-person CS370 term project by team **The Krusty Krab**,
built by **Jordan** and **Parker**. Both partners write code and make
design decisions together.
 
## Commands
 
- Build: `make`   Install on the Pi: `sudo make install && sudo make install-ui`
- Tests: `make test` (decision logic against fake sensor input, no
  hardware needed)
- Sanitizers: `make asan`   Valgrind: `make memcheck`
- Soak sanity: `make soakcheck` (1-hour miniature of the 48h run)
- A change is DONE only when build, test, and asan pass. Show output.
## Ownership
 
- Jordan: sensor reading, GPIO-facing code (src/sensors, src/drv)
- Parker: decision logic, logging (src/logic, src/log)
- Shared: main loop, Makefile, config/pins.h. The agent edits outside
  the current session owner's area only when told explicitly whose
  session this is.
## Workflow
 
- Multi-file or algorithmic change: plan first, wait for approval from
  Jordan or Parker.
- Hardware bugs: paste real evidence (dmesg, raw HX711 readings, timing
  capture, /proc/interrupts). No fixes proposed from a verbal description.
- Commit to GitHub only from a green state (see Commands); message
  format "area: summary" (e.g. "sensors: add HX711 tare").
## Tech Stack
 
- **Language: C17.** GPIO/sensor access goes through libgpiod
  (`/dev/gpiochip*`), not deprecated sysfs GPIO. Prefer a single Makefile-based build
  over introducing a heavier build system unless the project outgrows it.
- Keep sensor-reading, decision logic, and any logging/output cleanly
  separated (e.g. distinct source files/functions) so debouncing and
  threshold logic can be tested without real hardware attached.
## Hardware (known so far)
 
- Raspberry Pi 3B+, Raspberry Pi OS (Debian 13)
- 1x PIR inside the deposit box: detects deposits. Its ground is GPIO10,
  driven low at boot by `gpio=10=op,dl` in /boot/firmware/config.txt
- 1x load cell + HX711 under the shelf: detects takes
- Physical enclosure with a one-way cash/payment slot
- Pins: config/pins.h only
## Design Decisions
 
Decided (see DESIGN.md for the reasons):
 
- **Connectivity**: LAN only, no cloud. The LAN page (`bouquet_web`) is the
  product's only network code.
- **Weight sensor**: weight leaving the shelf = a take.
- **Motion sensor**: activity in the deposit box = a deposit.
- **Payment**: a simple drop slot with no per-transaction verification; a
  take is matched to a deposit inside a payment window (PAID / UNPAID /
  UNKNOWN / DONATION). A faulted sensor gives UNKNOWN, never UNPAID.
- **Alerting**: verdicts in the log, `bouquetctl` and the LAN page. A local
  alarm (`alarmd` + speaker) is designed but not built.
 
Still open: power (wall adapter vs. battery) for outdoor placement.

## Style
- Systems core: C17, -Wall -Wextra -Werror, no VLAs.
  goto-cleanup for multi-resource functions.
- Python permitted only under tools/ and ui/, never on the device's
  core path. No graded mechanism may live there.
- Smallest diff that passes. Do not refactor unrelated code.


## Working With This Project
 
- The language is C — don't introduce another language/runtime for the
  device software. Still surface trade-offs before adding a new library or
  major dependency rather than pulling one in unilaterally.
- Write portable, standards-conformant C17 and check return values
  from syscalls/library calls, especially around GPIO and file I/O —
  failures on real hardware (unplugged sensor, permission issues) should
  be handled, not ignored.
- Treat the "money cannot be retrieved once inserted" constraint as a real
  physical/mechanical property of the box, not just a software rule —
  keep it in mind for any logic that reasons about transactions.
- This is a real physical device handling other people's money on an honor
  system in an unattended location — favor simple, robust, low-maintenance
  designs over clever ones. Sensor code should fail safe (e.g., a sensor
  glitch shouldn't be interpreted as a theft/tamper event without
  debouncing).
- Keep hardware wiring/pin assignments in config/pins.h and nowhere else,
  so they're easy to update if the physical build changes.
## Status
 
M4/M5 (final submission). Built: bouquetd, logd, logicd, pird, scaled,
bouquetctl (incl. tare and calibrate scale|pir), bouquet_web, systemd
units, make test/asan/memcheck, make soakcheck, make soak48 (latency,
footprint, four kills, staged trials), make pollbench (+ pirbench), make
plots. Not built: alarmd, state.bin, bouquet.conf parsing. Feature
freeze: only fixes, evaluation and the 48-hour soak from here. Update this file when
that changes.
 
 
## Hard Constraints
 
- It can and will suggest the addition of code but will not make any
  changes to the files it has access to unless told to by **Jordan** and **Parker**
- The PRODUCT makes no network calls except serving its own LAN
  interface. No LLM APIs, no cloud inference, no pretrained models.
  The intelligence in src/logic/ is ours. This is a graded boundary.
- Every daemon must be supervisable: clean exit codes, no orphaned
  fds across restart, heartbeat within 60s of start. The device daemon
  is `bouquetd`, supervised by systemd.
- Every allocation checked; every syscall's error path handled and
  logged. The 48-hour soak is the test suite of last resort.
- NEVER weaken, skip, or delete a test to make the suite pass.
