# CLAUDE.md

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

This is a two-person CS370 term project, built by **Jordan** and **Parker**.
Both partners write code and make design decisions together
Both partners will agree on how the code commits on the github will take place
Both partners will plan on a timeline related to code commits and testing
with real life situations.


## Tech Stack

- **Language: C.** GPIO/sensor access should go through a standard Linux
  interface (e.g. the kernel `gpiod`/libgpiod, or sysfs/`/dev/gpiochip*`),
  not deprecated sysfs GPIO hacks. Prefer a single Makefile-based build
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

- **Connectivity**: fully offline/local-only vs. connected (remote alerts,
  dashboard, cloud logging) — undecided.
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

## Working With This Project

- The language is C — don't introduce another language/runtime for the
  device software. Still surface trade-offs before adding a new library or
  major dependency rather than pulling one in unilaterally.
- Write portable, standards-conformant C (C11+) and check return values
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
- Keep hardware wiring/pin assignments documented in code or a config file
  once they're decided, so they're easy to update if the physical build
  changes.

## Status

No code, dependencies, or build/test commands exist yet (language is
decided: C). Update this file as decisions are made (connectivity, sensor
roles, etc.) so it stays accurate.
