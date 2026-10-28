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
 
The project is in the **idea/design stage** — no code has been written yet.
This file exists to capture project context and open decisions so future
work stays consistent; it is not documentation of an existing codebase.
 
## Team
 
This is a two-person CS370 term project by team **The Krusty Krab**,
built by **Jordan** and **Parker**. Both partners write code and make
design decisions together.
 
## Commands
 
- Build: `make`   Cross/deploy: `make deploy PI=pi@<hostname>`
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
 
- Raspberry Pi (model TBD)
- 1x PIR/motion sensor (open/approach detection)
- 1x weight sensor (likely a load cell + HX711 or similar ADC breakout)
- Physical enclosure with a one-way cash/payment slot (mechanism TBD)
## Open Design Questions
 
These have not been decided yet. Don't assume an answer — ask, or clearly
flag the assumption being made when a task requires picking one.
 
- **Connectivity**: decided by Hard Constraints: LAN only, no cloud.
  Any dashboard or alerts must be served over the box's own LAN interface.
- **What the weight sensor measures**: inventory (bouquets remaining),
  payment (cash weighed in a collection box), or both — undecided.
- **What the motion sensor triggers**: logging a visit, waking the system
  from idle, security/tamper detection, or some combination — undecided.
- **Payment mechanism**: bill/coin acceptor, simple drop slot with no
  per-transaction verification, etc. — undecided.
- **Alerting/restocking workflow**: how the owner finds out the box is low
  on bouquets or needs cash collected — undecided.
- **Power**: mains-powered vs. battery/solar for outdoor placement —
  undecided.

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
 
No code or dependencies exist yet. Language (C17) and connectivity (LAN
only) are decided. Update this file as decisions are made (sensor roles,
payment mechanism, etc.) so it stays accurate.
 
 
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
