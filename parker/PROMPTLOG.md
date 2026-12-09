# PROMPTLOG

## Partner Review

### Prompt

I forgot to run make check before approving. It fails both docker-check on Mac and check on Pi with error:


<pasted_content id="4924">
ui/bouquetctl.c: In function ‘usage_error’:
ui/bouquetctl.c:95:5: error: null format string [-Werror=format-overflow=]
   95 |     fprintf(err, fmt, a, b);
      |     ^~~~~~~~~~~~~~~~~~~~~~~
ui/bouquetctl.c:95:5: error: null format string [-Werror=format-overflow=]
</pasted_content id="4924">

plan a fix

### Response

```markdown
# Fix `make check` failure: "null format string" in ui/bouquetctl.c usage_error()

## Context
`make check` (Pi) and `make docker-check` (Mac, Linux gcc) fail to compile with `-Wall -Wextra -Werror`:
ui/bouquetctl.c:95:5: error: null format string [-Werror=format-overflow=]   (reported twice)
   95 |     fprintf(err, fmt, a, b);
- `ui/bouquetctl.c` is **not touched by my commit** (`git diff 3f6e764 -- ui/bouquetctl.c` is empty). The failure is already in `origin/interface` (3f6e764). It was invisible to my earlier "green" run because that ran natively on macOS with Apple clang, which doesn't have this gcc check. My commit message claimed `make`, `make test`, `make asan` passed; that was true on the Mac but those are not `make check`.
- The cause is the helper's shape: `usage_error(FILE *err, const char *fmt, const char *a, const char *b)` forwards a non-literal `fmt` to `fprintf(err, fmt, a, b)`. About 20 call sites pass a literal format plus filler arguments (`"%s%s", arg, ""`, `"%s", "verb", ""`) so the one signature fits formats with 0, 1 or 2 `%s`. gcc inlines/clones `usage_error` into its callers and its sprintf-length pass reports a null `fmt` on a path it can't rule out. I can't see which clone from here (no gcc on this Mac), so the first step is to reproduce.

## Plan
1. **Reproduce** (read-only for the repo): `make docker-check` on the Mac, or `make docker-all` if that's quicker (the `all` target compiles `ui/bouquetctl.c`). Confirm the same error and note the gcc version printed by `docker run --rm <image> gcc --version`.
2. **Fix (smallest correct change)**: make `usage_error` a proper printf-style function instead of a fixed two-string forwarder.

   __attribute__((format(printf, 2, 3)))
   static int usage_error(FILE *err, const char *fmt, ...)
   {
       va_list ap;
       fputs(USAGE, err);
       fputs("bouquetctl: error: ", err);
       va_start(ap, fmt);
       vfprintf(err, fmt, ap);
       va_end(ap);
       fputc('\n', err);
       return BQCTL_EXIT_USAGE;
   }

   Add `#include <stdarg.h>`. `vfprintf` takes a `va_list`, so gcc's sprintf-length pass has no per-call fixed format to analyse, and the `format` attribute makes both gcc and clang check every call site's format against its arguments at compile time (a real improvement over the filler-argument trick).
3. **Drop the filler arguments at the call sites** (about 10 of the 20): `usage_error(err, "unrecognized arguments: %s%s", arg, "")` becomes `usage_error(err, "unrecognized arguments: %s", arg)`, and likewise lines 185, 220, 236, 271, 312. Sites that pass a real second string (`"%s: '%s'"`, `"... choose from %s"`) stay as they are. Error text printed to the user must stay byte-for-byte the same, because `tests/test_ui_cli.c` asserts on it (I'll grep it and re-run it to confirm).
4. **Fallback if step 1 shows a different culprit**: if the repro points elsewhere (for example a different line), stop and report before changing anything else. No `#pragma` suppression, no weakening of `-Werror` or the flags (CLAUDE.md: smallest diff that passes, never skip a check to go green).

## Process
- `ui/` is not in the ownership list; this is a build fix with no behaviour change. It goes in a **separate commit** on `interface-fixes` (not an amend of b2beb3e): `ui: make usage_error printf-style so gcc -Werror builds`. Message ends with the Co-Authored-By line.
- Add no test; the existing `test_ui_cli.c` usage-error cases already cover the printed text.

## Verification (must show output, per CLAUDE.md "DONE" rule)
1. `make docker-check` passes end to end (this is the gate that failed). If Docker is slow, `make docker-all` then `make docker-test` / `make docker-asan` first.
2. On the Mac: `make`, `make test`, `make asan` still pass.
3. `grep -n "usage_error" ui/bouquetctl.c` shows no remaining `""` filler arguments, and `./build/bouquetctl bogus` prints the same message as before.
4. User reruns `make check` on the Pi.
```

### Annotation

I had run `make test` before this, but had not run `check`. I thought that the failing check was caused by changes I'd just made earlier in the session, but it turned out to be from the original PR. It passed unnoticed by both Jordan and I until this point in the session when I ran full checks. The following plan and changes resolved it with a `nonnull` attribute.

## Rejected Diff 1

### Prompt

don't commit w/o my say so. squash the last two commits since the first was broken.

### Response

I squashed the last two commits into `ee0bd5a, sup: add bouquetd supervisor loop with systemd notify and process tests`. The tree is clean and nothing has been pushed. The fix's content is in the squashed commit, so it carries the corrected test.

I'll hold off on committing from now on until you say so. That includes the step 5 work.

### Annotation

I had previously told the model to "go ahead with step 4." It made some changes and committed them without explicit permission.  These changes caused two checks to fail, so I gave it the error output. It fixed it, then I instructed it to squash the changes, making the fix. I requested that it wait for permission before committing to avoid making the same mistake in the future.

## Rejected Diff 2

### Prompt

I really hate using `goto`. Remove it if possible.

### Response

```markdown
Let me find every `goto` first.
`logstore.c` is goto-free. Now `logclient.c`.
Now `logd.c`, the biggest one. I'll re-read the two functions before changing them.
No `goto` remains in the code. I'll record that preference so it carries over to later sessions.
All 25 `goto`s are gone, and `grep -rn goto src tests` now returns nothing. The suites still pass on the Mac (`make`, `make test`, `make asan`). In the Linux container, `make linux-test` passes the unit suites, the socket tests against a live `logd` and the same under ASan/UBSan. I haven't committed anything.

## How each one was removed
Every function that used `goto cleanup` was split into an inner function that returns early and a thin wrapper that owns and releases the resources. The logic is unchanged.

| File | Function | Now |
|---|---|---|
| `logstore.c` | `list_segments` | `read_names` (does the work) plus a wrapper that closes the directory |
| `logstore.c` | `scan_segment` | `scan_fd` plus a wrapper that opens, closes, and frees the buffer |
| `logstore.c` | `prune` | `prune_list` plus a wrapper that frees the list |
| `logstore.c` | `logstore_open` | `startup`, `scan_all` and `activate`, plus a wrapper that closes on failure |
| `logclient.c` | `logclient_tick` | `dial` and `schedule_retry` helpers |
| `logd.c` | `make_listener` | `bind_listener` does bind and listen, and the caller closes the fd on failure |
| `logd.c` | `run` (the main loop) | `serve` (the loop, which just returns an exit code) plus a small `run` that releases everything |

## One thing to check
`CLAUDE.md` says the style is "goto-cleanup for multi-resource functions", and it's checked in and shared with Jordan. My code now contradicts that line. I left `CLAUDE.md` alone because it's a team document. If you and Jordan agree, I can change that line to something like "no `goto`; split into worker plus cleanup wrapper".

I saved your preference to memory, so future sessions won't reintroduce `goto`.

Ready to commit whenever you are. Do you want one commit per plan step (`log: …`) or a single commit?
```

### Annotation

I have always found `goto` statements to be hard to follow. The last diff made use of them and I requested that they be removed. I was happy to see that they were easily removed without breaking anything.

## Debug w/ Hardware 1

### Prompt

1-TIME                AGE      BOOT  SEQ    TYPE          DETAIL
2:2026-12-03 22:00:00 15m00s   16    0      GAP           1 log events lost (sequence gap)  !
3-2026-12-03 22:00:00 15m00s   16    2      SENSOR_OK     scale OK
4-2026-12-03 22:04:57 10m02s   16    3      SENSOR_FAULT  a sensor disconnected from logicd (logicd does not record which)  !
5-2026-12-03 22:04:59 10m00s   16    4      SENSOR_OK     scale OK
TIME                AGE      BOOT  SEQ    TYPE          DETAIL
2026-12-03 22:00:00 15m00s   16    0      GAP           1 log events lost (sequence gap)  !
2026-12-03 22:00:00 15m00s   16    2      SENSOR_OK     scale OK
2026-12-03 22:04:57 10m02s   16    3      SENSOR_FAULT  a sensor disconnected from logicd (logicd does not record which)  !
2026-12-03 22:04:59 10m00s   16    4      SENSOR_OK     scale OK
2026-12-03 22:09:57 5m02s    16    5      SENSOR_FAULT  a sensor disconnected from logicd (logicd does not record which)  !
2026-12-03 22:09:57 5m02s    16    6      SENSOR_OK     pir OK
2026-12-03 22:14:58 2s       16    0      SHUTDOWN      logd shut down cleanly
4:2026-12-03T21:59:57.766108-07:00 raspberrypi bouquetd[59927]: logicd: up: listening on /run/bouquet/logicd.sock, logd at /run/bouquet/logd.sock, window 90000 ms
16:2026-12-03T21:59:57.778852-07:00 raspberrypi bouquetd[59927]: logicd: sensor 0 healthy
21:2026-12-03T21:59:57.802912-07:00 raspberrypi bouquetd[59926]: logd: recovery: 0 records, 0 skipped, 0 bytes truncated, last seq 0
22:2026-12-03T21:59:57.804914-07:00 raspberrypi bouquetd[59926]: logd: up: boot 16, listening on /run/bouquet/logd.sock
26:2026-12-03T22:00:00.367380-07:00 raspberrypi bouquetd[59927]: logicd: sensor 1 healthy
31:2026-12-03T22:04:57.768924-07:00 raspberrypi bouquetd[59927]: logicd: sensor 1 faulted (reason 1): takes in its window end UNKNOWN
42:2026-12-03T22:04:59.939348-07:00 raspberrypi bouquetd[59927]: logicd: sensor 1 healthy
48:2026-12-03T22:09:57.699830-07:00 raspberrypi bouquetd[59927]: logicd: sensor 0 faulted (reason 1): takes in its window end UNKNOWN
56:2026-12-03T22:09:57.805914-07:00 raspberrypi bouquetd[59927]: logicd: sensor 0 healthy
65:2026-12-03T22:14:58.111954-07:00 raspberrypi bouquetd[59927]: logicd: signal 15: shutting down
72:2026-12-03T22:14:58.115403-07:00 raspberrypi bouquetd[59926]: logd: signal 15: shutting down
2026-12-03T22:09:57.805649-07:00 raspberrypi bouquetd[61600]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-03T22:09:57.805914-07:00 raspberrypi bouquetd[59927]: logicd: sensor 0 healthy
2026-12-03T22:10:24.726331-07:00 raspberrypi bouquetd[60768]: scaled: WARN discarded samples: 53 clock overruns, 0 saturated
2026-12-03T22:11:24.816388-07:00 raspberrypi bouquetd[60768]: scaled: WARN discarded samples: 62 clock overruns, 0 saturated
2026-12-03T22:12:24.856144-07:00 raspberrypi bouquetd[60768]: scaled: WARN discarded samples: 76 clock overruns, 0 saturated
2026-12-03T22:13:24.958912-07:00 raspberrypi bouquetd[60768]: scaled: WARN discarded samples: 84 clock overruns, 0 saturated
2026-12-03T22:14:25.061308-07:00 raspberrypi bouquetd[60768]: scaled: WARN discarded samples: 93 clock overruns, 0 saturated
2026-12-03T22:14:58.108465-07:00 raspberrypi bouquetd[59925]: INFO supervisor: signal 15, stopping
2026-12-03T22:14:58.110282-07:00 raspberrypi bouquetd[59925]: INFO supervisor: stopping pird pid 61600
2026-12-03T22:14:58.110683-07:00 raspberrypi bouquetd[61600]: pird: INFO Terminated, exiting
2026-12-03T22:14:58.111954-07:00 raspberrypi bouquetd[59927]: logicd: signal 15: shutting down
2026-12-03T22:14:58.112778-07:00 raspberrypi bouquetd[60768]: scaled: INFO Terminated, exiting
2026-12-03T22:14:58.114116-07:00 raspberrypi bouquetd[59925]: INFO supervisor: pird pid 61600 stopped (exited with code 0)
2026-12-03T22:14:58.114116-07:00 raspberrypi bouquetd[59925]: INFO supervisor: stopping scaled pid 60768
2026-12-03T22:14:58.114116-07:00 raspberrypi bouquetd[59925]: INFO supervisor: logicd pid 59927 stopped (exited with code 0)
2026-12-03T22:14:58.114116-07:00 raspberrypi bouquetd[59925]: INFO supervisor: scaled pid 60768 stopped (exited with code 0)
2026-12-03T22:14:58.114116-07:00 raspberrypi bouquetd[59925]: INFO supervisor: stopping logd pid 59926
2026-12-03T22:14:58.115403-07:00 raspberrypi bouquetd[59926]: logd: signal 15: shutting down
2026-12-03T22:14:58.114915-07:00 raspberrypi systemd[1]: Stopping bouquetd.service - Bouquet box supervisor (bouquetd)...
2026-12-03T22:14:58.183364-07:00 raspberrypi bouquetd[59925]: INFO supervisor: logd pid 59926 stopped (exited with code 0)
2026-12-03T22:14:58.188457-07:00 raspberrypi systemd[1]: bouquetd.service: Deactivated successfully.
2026-12-03T22:14:58.189798-07:00 raspberrypi systemd[1]: Stopped bouquetd.service - Bouquet box supervisor (bouquetd).
2026-12-03T22:14:58.192206-07:00 raspberrypi systemd[1]: bouquetd.service: Consumed 3.005s CPU time.

### Response

```markdown
The gap is **pird's SENSOR_OK at startup**, lost to the startup race I suspected. Both kills went through without losing anything. The stop-order failure turned out to be a real bug in how systemd stops the box, not a problem with the check.

## The gap

From your journal, at service start:

| time | what happened |
|---|---|
| 21:59:57.766 | logicd up. It tries logd, but logd isn't listening yet. |
| 21:59:57.778 | pird connects; logicd logs `sensor 0 healthy` and sends SENSOR_OK. That record gets **seq 1**, and logicd drops it because logd isn't connected. |
| 21:59:57.804 | logd up (`recovery: 0 records … last seq 0`, `listening`). |
| 22:00:00.367 | scaled's first steady reading leads to `sensor 1 healthy`, SENSOR_OK **seq 2**. logd expected 1, so it writes `GAP 1` and then seq 2. |

logd was started first, but its recovery scan of the log takes a little time before it starts listening. Meanwhile logicd and pird were already running. Any event logicd sends in that window is dropped, and its number is still spent. That's by design in `logclient_send_event`: events aren't kept or resent, only decisions are.

After that the log is continuous (seq 2 to 6, no more gaps), and both kills are recorded as SENSOR_FAULT then SENSOR_OK. So the soak's fault handling is clean; this gap happens at **every service start**, and it would also happen whenever logd restarts.

## The stop order (more serious than it looks)

Look at who received `signal 15` and when:

.110282 supervisor: stopping pird        ← bouquetd only signalled pird
.111954 logicd: signal 15: shutting down ← but logicd got SIGTERM too
.112778 scaled: INFO Terminated          ← and scaled

systemd's default for stopping a service is to send SIGTERM to **every process in the unit at once**, not just to bouquetd. So bouquetd's careful reverse-order shutdown never actually happens under systemd. Sensors first, then logicd flushing its unacknowledged decisions to logd, then logd last: that order exists only when bouquetd runs by hand. This time logicd had nothing unacknowledged, so it exited 0. But a verdict made in the last moment before a stop could be lost if logd dies first.

## Proposed fixes (I haven't changed anything)

1. **Stop order, one line in `deploy/bouquetd.service`:** add `KillMode=mixed`. systemd then sends SIGTERM only to bouquetd, which stops its children in order. Anything still alive at `TimeoutStopSec` still gets SIGKILL, so nothing can be left running. This is the standard setting for a supervisor.
2. **The check, as you asked:** sensors may stop in either order. Still required: every child exits 0, logicd stops after both sensors, and logd stops last.
3. **The gap, the bigger change:** while logicd isn't connected to logd, it keeps a small bounded queue of events and sends them after logd accepts the connection, the same way pird and scaled already queue readings for logicd. If the queue ever overflows, the overflow still shows up honestly as a gap. This touches `src/log/logclient.c` and its tests, which counts as a multi-file change, so I'll write a plan for your approval first.

Fixes 1 and 2 are small; I can do them now and you can re-run the dry run. Should I, and should I start the plan for 3?

Unrelated, from the same journal: scaled's `discarded samples: N clock overruns` climbs every minute (53 → 93). That's the HX711 timing guard throwing away samples where a clock pulse ran too long. That's Jordan's area, but worth a look before the 48 h run.
```

### Annotation

I was addressing the occurrence of a log gap that appeared when first starting the bouquetd process. The failures appeared in the summary of a soak dry run which was run directly on the Pi with all sensors active. To diagnose the problem the model asked me to extract info from the events and journal logs that accompanied it. This prompt is the full content it requested. The problem was that logd was not quite active before logicd and the sensors started talking to each other, so the event data sent by logicd during that short period was lost.

## Debug w/ Hardware 2

### Prompt

```markdown
Your first command under evidence gathering didn't show recent SENSOR_FAULTS, but only an INFO up when starting the process. chrt command gave:
pid 3817's current scheduling policy: SCHED_FIFO
pid 3817's current scheduling priority: 10

/proc/interrupts shows:
186:      18188      17723      17849      18213 pinctrl-bcm2835   5 Edge      scaled
60s later
186:      18780      18333      18455      18862 pinctrl-bcm2835   5 Edge      scaled

scaled --raw sample:


<pasted_content id="7e6e">
scaled: WARN SCHED_FIFO: Operation not permitted; slow clock pulses will be discarded
scaled: INFO up: /dev/gpiochip0 DOUT 5, PD_SCK 6
# time_s raw_counts grams max_pulse_us status (Ctrl-C to stop)
2869.029   -102339    -8974    20 OK
2869.140   -102350    -8975    19 OK
2869.251   -102369    -8976    20 OK
2869.361   -102390    -8977    15 OK
2869.472   -102312    -8972    19 OK
2869.582   -102294    -8971    19 OK
2869.693   -102381    -8977    14 OK
2869.804   -102435    -8980    19 OK
2869.914   -102370    -8976    19 OK
2870.025   -102295    -8971    20 OK
2870.135   -102310        -    59 OVERRUN
2870.246   -102295    -8971    18 OK
2870.356   -102326    -8973    19 OK
2870.467   -102360    -8975    18 OK
2870.578   -102295    -8971    18 OK
2870.688   -102273    -8970    14 OK
2870.799   -102287    -8971    18 OK
2870.909   -102316    -8972    18 OK
2871.020   -102328    -8973    15 OK
2871.131   -102330    -8973    20 OK
2871.241   -102367    -8976    19 OK
2871.352   -102351    -8975    21 OK
2871.462   -102336    -8974    18 OK
2871.573   -102255    -8968    19 OK
2871.684   -102292    -8971    14 OK
2871.794   -102333    -8974    14 OK
2871.905   -102375    -8976    18 OK
2872.015   -102326        -    51 OVERRUN
2872.126   -102322    -8973    18 OK
2872.237   -102364    -8976    18 OK
2872.347   -102346    -8974    18 OK
2872.458   -102285    -8970    19 OK
2872.568   -102292    -8971    18 OK
2872.679   -102325    -8973    18 OK
2872.789   -102298    -8971    18 OK
2872.900   -102308    -8972    13 OK
2873.011   -102273    -8970    19 OK
2873.121   -102317    -8973    18 OK
2873.232   -102268    -8969    19 OK
2873.342   -102259    -8969    13 OK
2873.453   -102255    -8968    19 OK
2873.564   -102239    -8967    19 OK
2873.674   -102319    -8973    19 OK
2873.785   -102362    -8975    18 OK
2873.895   -102350    -8975    48 OK
2874.006   -102337    -8974    14 OK
2874.117   -102270    -8969    12 OK
2874.227   -102258    -8969    18 OK
2874.338   -102314    -8972    13 OK
2874.448   -102344    -8974    14 OK
2874.559   -102302    -8972    18 OK
2874.669   -102297    -8971    18 OK
2874.780   -102316    -8972    19 OK
2874.891   -102338    -8974    19 OK
2875.001   -102326    -8973    18 OK
2875.112   -102245    -8968    19 OK
2875.222   -102240    -8967    13 OK
2875.333   -102328    -8973    19 OK
2875.444   -102330    -8973    19 OK
2875.554   -102315    -8972    18 OK
2875.665   -102308    -8972    14 OK
2875.775   -102301        -    55 OVERRUN
2875.886   -102332    -8973    19 OK
2875.997   -102367    -8976    14 OK
2876.107   -102395    -8978    21 OK
2876.218   -102388    -8977    19 OK
2876.328   -102316    -8972    19 OK
2876.439   -102315    -8972    17 OK
</pasted_content id="7e6e">


I did not check calibration
```

### Response

```markdown
Your evidence rules out some causes and points clearly at one.

## Discarded samples

**Ruled out:**
- **Real-time priority not in effect.** The daemon does run with real-time priority (`SCHED_FIFO` 10). Your `--raw` run didn't get it (the "Operation not permitted" warning, probably because it wasn't run as root), yet it discarded about the same share: 3 of ~68 samples (~4%), close to the daemon's ~3%. So priority isn't what decides this. Whatever stretches the pulses is something real-time priority can't block, which means interrupts.
- **A noisy or bouncing DOUT line.** The interrupt counts went up by 592 + 610 + 606 + 649 = 2,457 in 60 s, about 41 per second. Samples arrive every ~110.5 ms, about 9 per second. That's ~4.5 falling edges per sample. A typical reading here (-102330 = `0xFE7046`) has about 4 high-to-low changes in its 24 data bits, plus 1 data-ready edge, so that's about 5. That's exactly what clocking out the data should produce. No noise, no missed edges.

**Most probable cause now: `scaled` interrupts itself.** DOUT changes right after each rising clock edge, which is while the clock line is high, in the timing-critical window. Every 1→0 data bit fires a falling-edge interrupt on GPIO 5. The kernel handles each one with its interrupt handler, then a kernel interrupt thread that runs at real-time priority 50 (above `scaled`'s 10) to queue the event. When that lands on `scaled`'s CPU, the pulse stretches. The numbers fit:
- Normal pulses are 12–21 µs.
- The tail goes 48 (still accepted), 51, 55, 59 µs. That's roughly 30–40 µs extra, which is about one interrupt plus a context switch on a Pi.
- The 41 interrupts per second are spread evenly over all 4 CPUs, so some always land on `scaled`'s CPU.

`hx711_drain()` then throws those edge events away, so this is pure overhead.

**The discarded samples were actually good.** All three were under 60 µs, so the chip never powered down. Their values (-102310, -102326, -102301) sit inside the normal noise band of -102239 to -102435. A correction to my earlier suggestion: the HX711 datasheet's maximum clock-high time is 50 µs, and power-down happens past 60 µs. So the 50–60 µs range is outside spec. These samples happened to be fine, but I wouldn't raise the threshold to 60 µs. Removing the interrupts is the better fix.

**Fix options (Jordan's code, `src/drv`):**
1. **Turn off edge detection while reading.** Switch it off before the 25 pulses and back on afterwards with `gpiod_line_request_reconfigure_lines`. That's 2 extra calls per sample, trivial at 9 samples/s. It removes ~4 of the ~5 interrupts per sample, all inside the high windows, and the drain after each read would mostly go away. You can test this with `--raw` by checking how many pulses go over 50 µs.
2. **A config-only experiment:** pin `scaled` to one CPU (`taskset`, or `CPUAffinity=` for a test) and steer interrupt 186 to another via `/proc/irq/186/smp_affinity`. Raspberry Pi GPIO interrupts often can't be moved, so treat this as a quick test, not the plan.

## Calibration

You haven't checked it yet, but `--raw` already tells us some things:
- **Noise isn't the cause.** At rest the readings vary by about 12 g peak-to-peak, well inside the 20 g steady band, so steady detection works when the shelf is still.
- **The weight calculation itself is consistent.** Raw counts and grams line up at about 0.0625 g per count, with weight going up as counts go up.
- **The zero point is far off.** That implies an empty-shelf reference of about +41,000 counts. With bouquets on, the reading is about 143,000 counts below it. Either the load cell's polarity was reversed after calibration, or the mounting changed and moved the zero point. This data can't tell which, and they matter differently:
  - **Reversed:** every take looks like a restock and the reverse. That would explain the transients and the +1572/-1552 pair.
  - **Zero shifted only:** weight changes are still measured correctly, and the -8953 g is cosmetic. The ignored changes would then come from the threshold and drift-correction issues in my first answer.

**A quick check** (run while `scaled --raw` is printing):
1. Put a known mass, say 1 kg, on the shelf. Grams should go up by about 1000. If they go down, the polarity is reversed. If they change by much more or less than 1000, the scale factor is wrong.
2. Take one bouquet off and note the change in grams.
3. Compare that with the calibrated values:
   od -A d -t d4 -j 8 -N 8 /var/lib/bouquet/calibration.bin   # empty-shelf counts, bouquet_g
   od -A d -t f8 -j 16 -N 8 /var/lib/bouquet/calibration.bin  # grams per count
   The change threshold is half of `bouquet_g`. If a real bouquet changes the reading by little more than that threshold, that explains the -745 g "transient".
```

### Annotation

This session was dedicated to debugging the scale process. I was concerned about load cell samples being discarded and asked for instructions to find the cause. I ran these commands and gave the output back. It took a couple rounds of feeding back output for me to be satisfied that there was no bug, but simply poor calibration and noise.

## Revised Plan

### Prompt

ActiveState is inactive when run with `make run` and active when run with `systemctl enable`. Sensor lines in UI read "the core is down: nothing reads this sensor".

### Response

```markdown
The `ActiveState` you saw confirms the diagnosis. I didn't change any code.

**Cause:** the page takes core status only from systemd. It never looks at the log or at `/proc` for the real processes.

1. **Core state.** `core_state()` (`ui/uimodel.c:155`) runs `systemctl show bouquetd.service` and nothing else.
   - `make run` starts `bouquetd` by hand, not as a unit, so the unit is `inactive`.
   - The `else` branch at `uimodel.c:196` then sets the core to `DOWN`.
   - Under `systemctl enable --now`, the unit is `active`, so the core is `UP`. That matches what you saw.
2. **Daemons.** `daemon_rows()` (`uimodel.c:249`) marks every daemon `down` whenever the core is `DOWN`.
   - It skips the `/proc` scan, so logd and logicd show as down even though they are running.
3. **Sensors.** `sensor_rows()` (`uimodel.c:464`) checks the core first.
   - If it is `DOWN`, every sensor gets `UNKNOWN` with "the core is down: nothing reads this sensor". That is the line you see.
   - It does this before it looks at any sensor records in the log.
4. **Events.** The events table reads the log in `--data-dir` directly, so it is accurate in both setups.

The Makefile comment above the `run` target (around L384) already admits this: "The page reports the core as down since systemd is not running it". So the behavior is as written. It is only a bug if `make run` is meant to give a working dashboard.

**Not the cause:** the LAN bind. The page loads from another machine and the events render, so the network and HTTP side work.

**Separate issues:**
- Off the Pi, `scaled` and `pird` have no hardware. Once the core status is fixed, the sensors may still show `FAULT` or `UNKNOWN`.
- `sudo` makes `RUN_SOCK` `/tmp/bouquet-run-0` and leaves `run/data` owned by root. `make run` doesn't need root, so I'd drop `sudo`.

**Fix options.** Either one is a multi-file change under `ui/`, so CLAUDE.md says a plan and approval from Jordan or Parker come first.
- **Fallback in `core_state()`:** when systemd reports the unit as not loaded or inactive, look in `/proc` for a `bouquetd` process.
  - If one exists, treat the core as `UP`.
  - Then show its children as the daemons and derive the sensor rows from the log.
  - This is the useful fix for `make run`.
- **Documentation only:** say that the status panels need the systemd units. Use `make run` only for the event log.

Which one do you want me to plan?
```

### Annotation

The original plan suggested a couple possible fixes for why the UI was not showing correct status codes. I did not have enough data to make an informed decision, so I went to diagnose it myself. I found that the UI worked when started with systemctl, but not with make run, confirming the model's suspicions. It revised its plan to more definitively state that reading systemd was the issue and it provided possible ways to resolve it. I accepted its fallback plan to use logs if systemd could not be read.
