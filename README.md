# Bouquet box (CS370, The Krusty Krab)

An unattended, honor-system flower stand that notices when a bouquet leaves the shelf without a payment. A Raspberry Pi watches two sensors: a load cell under the shelf (what was taken) and a PIR motion sensor inside the deposit box (whether something was paid). Our own matching logic pairs each take with a deposit inside a payment window and records a verdict: PAID, UNPAID, UNKNOWN or DONATION.

The box runs with no network connection and no cloud services. The owner checks it from a command-line tool (`bouquetctl`) or a read-only status page served only on the local network. The problem is described in [PROBLEM.md](PROBLEM.md) and the design in [DESIGN.md](DESIGN.md). Every command is listed in [COMMANDS.md](COMMANDS.md).

This README takes a clean Raspberry Pi to a running box. Follow the steps in order.

## What you need

| Part | Notes |
|---|---|
| Raspberry Pi with the 40-pin header | Built and tested on a Pi 3B+. A Pi 4 or 5 also works (see Troubleshooting for the Pi 5). |
| microSD card, 8 GB or larger | |
| Power supply for the Pi | The official supply for your model. |
| PIR motion sensor (HC-SR501 or AM312 style, active high) | Mounted inside the deposit box. |
| Load cell with an HX711 amplifier board | Mounted under the produce shelf. |
| Female-to-female jumper wires | 7 in total. |
| A known reference mass | Anything whose weight you know, e.g. a 1 kg bag of sugar. Used once to calibrate the scale. |
| A second computer on the same network | To flash the card and connect over SSH. |

## 1. Wire the sensors (power off)

Wire everything with the Pi unplugged. The Pi's GPIO pins take 3.3 V only, so both sensors are powered from 3.3 V. The pin numbers below are also in [config/pins.h](config/pins.h), which is the only place the software reads them from.

| Sensor pin | Pi physical pin | Pi signal |
|---|---|---|
| HX711 VCC | 1 | 3.3 V |
| HX711 GND | 6 | Ground |
| HX711 DT (DOUT) | 29 | GPIO5 |
| HX711 SCK (PD_SCK) | 31 | GPIO6 |
| PIR S (signal) | 15 | GPIO22 |
| PIR V (power) | 17 | 3.3 V |
| PIR G (ground) | 19 | GPIO10, held low as a ground (set up in step 4) |

The PIR plugs in as one 3-pin connector across pins 15, 17 and 19. Its ground pin lands on GPIO10, so step 4 sets GPIO10 to a low output at boot. Without that line the PIR has no ground and stays silent.

## 2. Flash the operating system

1. On your computer, install **Raspberry Pi Imager** from raspberrypi.com.
2. Choose your Pi model, then **Raspberry Pi OS Lite (64-bit)**, then the microSD card.
3. Open the settings (Edit Settings / OS customisation) and set:
   - a hostname, for example `bouquetbox`
   - a username and password
   - your Wi-Fi network, if the Pi won't use Ethernet
   - **Enable SSH** (password authentication is fine)
4. Write the card, put it in the Pi, and power it on. The first boot takes a few minutes.

## 3. Log in and update

From your computer:

```
ssh <username>@bouquetbox.local
sudo apt update
sudo apt full-upgrade -y
sudo apt install -y git build-essential pkg-config libgpiod-dev libsystemd-dev gpiod valgrind
```

`libgpiod-dev` is needed for the sensor daemons and `libsystemd-dev` for the supervisor. `gpiod` adds the `gpiodetect` and `gpioinfo` tools, and `valgrind` is only needed for `make memcheck`.

## 4. Configure the boot settings

Open the boot configuration:

```
sudo nano /boot/firmware/config.txt
```

Add these two lines at the very end of the file, under the last `[all]` section:

```
gpio=10=op,dl
dtparam=watchdog=on
```

The first line drives GPIO10 low from the moment the Pi boots, which grounds the PIR. The second line enables the Pi's hardware watchdog, which reboots the board if the system ever hangs.

Then tell systemd to feed that watchdog:

```
sudo mkdir -p /etc/systemd/system.conf.d
printf '[Manager]\nRuntimeWatchdogSec=14\n' | sudo tee /etc/systemd/system.conf.d/watchdog.conf
sudo reboot
```

After the reboot, log back in and check that GPIO10 is a low output. This should print a line containing `op` and `lo`:

```
pinctrl get 10
```

## 5. Get the code and build it

```
git clone https://github.com/parker-77/CS370-Term-Project.git
cd CS370-Term-Project
make
make test
```

If you received the project as a tar file, unpack it with `tar xf <file>.tar` and `cd` into the folder instead of cloning.

`make` builds everything into `build/`. It should finish without warnings, because the build uses `-Wall -Wextra -Werror`. `make test` runs the unit tests with fake sensors and should end with every test passing.

## 6. Create the data folder

The event log, the scale calibration and the saved shelf weight all live in `/var/lib/bouquet`:

```
sudo install -d -m 0750 /var/lib/bouquet
```

## 7. Check both sensors

Do this before installing anything, so wiring problems show up now.

**Scale:** print live HX711 readings, then press on the shelf and watch the numbers change. Press Ctrl-C to stop.

```
sudo ./build/scaled --raw
```

Each line shows the time, the raw count and the clock-pulse timing. Steady numbers with no errors mean the scale is wired correctly. If it prints `# no data-ready on DOUT` instead, check the DT and SCK wires.

**PIR:** run the PIR daemon on its own, then drop something into the deposit box. Press Ctrl-C to stop.

```
sudo ./build/pird --stdout
```

You should see one deposit message per drop. If nothing appears, check that `pinctrl get 10` shows `op` and `lo` (step 4).

## 8. Calibrate the scale

The scale daemon will not start without a calibration. Run this with the shelf in its final position. The first number is your reference mass in grams, and the second is the weight of one typical bouquet:

```
sudo ./build/scaled --calibrate 1000 450
```

The program walks you through two steps:

1. Empty the shelf and press Enter.
2. Put the reference mass on the shelf and press Enter.

It saves `/var/lib/bouquet/calibration.bin` and prints the tare and grams-per-count values. Run `sudo ./build/scaled --raw` again: the readings now include grams, and the reference mass should read close to its real weight.

Once the box is installed (step 9), use `bouquetctl` instead. It stops the box if it is running, runs the same tool, then starts the box again, even if the tool fails:

- `sudo bouquetctl tare` re-zeroes an empty shelf and keeps the calibration.
- `sudo bouquetctl calibrate scale 1000 450` redoes the full calibration.

## 9. Install and start the box

```
sudo make install
sudo make install-ui
sudo systemctl enable --now bouquetd bouquet-ui
```

`make install` copies the daemons to `/usr/local/bin` and installs `bouquetd.service`. That service is the supervisor; it starts and watches `logd`, `logicd`, `scaled` and `pird`. `make install-ui` installs `bouquetctl`, the status page and `bouquet-ui.service`, and creates the `bouquet` group that can read the event log. The `enable --now` command starts both services and starts them again on every boot.

To run `bouquetctl` without `sudo`, add yourself to that group, then log out and back in:

```
sudo usermod -aG bouquet $USER
```

## 10. Check that it works

```
sudo bouquetctl calibrate pir
bouquetctl status
```

The first command calibrates the PIR. It watches the empty deposit box for 30 seconds, so keep your hands away from it. Then drop a test bill through the slot at least 3 times and press Enter. It measures how long the PIR stays on after each drop and saves the limit for a stuck sensor in `/var/lib/bouquet/pir_calibration.bin`. If it refuses, adjust the PIR's sensitivity or time knob as described in [COMMANDS.md](COMMANDS.md) and run it again. This step is optional: without it, `pird` uses a 30-second limit.

Within a minute of starting, this should report the core as running, every daemon up and both sensors OK, and exit with code 0. Then try a purchase and a theft:

1. Drop something into the deposit box, then lift a bouquet off the shelf. A few seconds later, `bouquetctl events` shows a **PAID** verdict.
2. Lift a bouquet without paying and wait out the payment window (90 seconds by default). `bouquetctl events` shows an **UNPAID** verdict.

The status page shows the same information. Open `http://bouquetbox.local:8370/` from a computer on the same network.

## 11. Check that it survives faults

These are the faults graders inject, so try them before the demo.

| Test | What to do | What you should see |
|---|---|---|
| Reboot | `sudo reboot`, wait a minute, then `bouquetctl status` | Everything back up on its own. |
| Unplug the scale | Pull the HX711's DT wire, wait 10 s, then plug it back in | `bouquetctl status` shows the scale as FAULT while unplugged and OK afterwards. `bouquetctl events --alerts` lists the fault, and `bouquetctl events` shows the SENSOR_OK that follows it. No UNPAID is recorded while the scale is out. |
| Kill a sensor process | `sudo kill -9 $(pidof scaled)` | The supervisor restarts it within a few seconds. `bouquetctl health` shows `scaled` with a new pid and a short uptime. The per-process restart count is in `bouquetd`'s hourly heartbeat line in the journal (`journalctl -u bouquetd`). |

For a one-hour rehearsal of the 48-hour soak test, stop the service and run the soak check as root (the data folder belongs to root). It kills `scaled` and then `pird` partway through and writes a pass/fail summary to `build/soak/`:

```
sudo bouquetctl stop
sudo make soakcheck
sudo bouquetctl start
```

The real 48-hour soak runs on the installed box. Install the current build first, then start it:

```
sudo make install install-ui
make soak48
```

It runs in the background under systemd, so you can log out. To follow it, run `journalctl -u bouquet-soak48 -f`. Along the way it:

- kills `scaled`, `pird`, `logicd` and `logd` with `kill -9` at 1/5, 2/5, 3/5 and 4/5 of the run (9.6, 19.2, 28.8 and 38.4 hours). The exact times are printed in the soak's journal at the start and saved in `meta.txt`.
- alternates one-hour CPU phases, idle then loaded (one busy loop per core), and records event latency in each.
- samples every process's RSS, CPU and open files every 60 s, and checks the hourly heartbeats.

**You have to stage trials at the box during the run.** The soak expects the decisions `PAID UNPAID PAID` (set with `SOAK48_TRIALS`), in that order. A PAID trial is: take a bouquet and pay. An UNPAID trial is: take one, don't pay, and wait 90 s for the window to close. Stay 3 minutes clear of each kill. To cover both CPU phases, run the sequence twice, once in an idle hour and once in a loaded hour, with `make soak48 SOAK48_TRIALS="PAID UNPAID PAID PAID UNPAID PAID"`. Without the trials, the accuracy check fails. The latency check fails unless at least one deposit or weight change happens in both an idle and a loaded phase; staged trials in both make sure of that.

When it finishes, the evidence is in `soak48/`: the raw log with checksums, readable copies, the journal, the latency, footprint and trial tables, plots, `faults-report.md` (one section per kill) and `summary.txt` with PASS or FAIL for each check.

For a short dry run, build with a 1-minute heartbeat so the heartbeat checks have lines to find, and stage the trials by hand:

```
make clean && make HEARTBEAT_LOG_MS=60000 && sudo make install install-ui
make soak48 SOAK48_SECS=900 SOAK48_LOAD_SECS=60 SOAK48_OUT=build/soak48-dry HEARTBEAT_LOG_MS=60000
```

Rebuild without `HEARTBEAT_LOG_MS` and reinstall before the real run.

## Troubleshooting

| Problem | Fix |
|---|---|
| `scaled` keeps restarting and the log says `calibration.bin not found` | Run the calibration (step 8). |
| `Device or resource busy` on a GPIO line | Two copies of the box are running, usually `make run` alongside the installed services. Stop one: `sudo bouquetctl stop`. |
| The PIR never triggers | GPIO10 isn't low. Check the `gpio=10=op,dl` line in `/boot/firmware/config.txt` and reboot. |
| Pi 5: the sensors can't open `/dev/gpiochip0` | Run `gpiodetect`. If the 40-pin header is `gpiochip4`, change `PINS_GPIOCHIP` in `config/pins.h`, then `make` and `sudo make install` again. |
| The status page doesn't load from another computer | Both machines must be on the same local network. The page refuses anything outside private address ranges. |
| `bouquetctl` says it can't read the event log | Use `sudo`, or add yourself to the `bouquet` group (step 9). |

## Developing without a Pi

The daemons build and run on any Linux machine or in WSL. `make run` starts the whole box in the foreground without systemd (the sensor daemons report faults because there's no hardware). On macOS, or on a machine without the libraries, `make docker-image` followed by `make docker-check` runs every test in a container. All the commands are in [COMMANDS.md](COMMANDS.md).

## Repository layout

| Path | Contents |
|---|---|
| `src/sup/` | `bouquetd`, the supervisor |
| `src/sensors/`, `src/drv/` | `pird` and `scaled`, and the GPIO and HX711 drivers |
| `src/logic/` | `logicd`, the take/deposit matching logic |
| `src/log/` | `logd`, the crash-safe event log |
| `src/ipc/`, `src/common/` | Message format and shared daemon code |
| `ui/` | `bouquetctl` and the LAN status page |
| `config/` | Pins and tunable settings |
| `deploy/` | systemd unit files |
| `tests/` | Unit tests and the soak and bench fixtures |
| `tools/` | The soak check, the 48-hour soak, the polling bench (`pollbench.sh`, `pirbench.c`) and the plotter (`plot_soak.py`) |
