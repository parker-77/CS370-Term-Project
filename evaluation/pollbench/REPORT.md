# Interrupt-driven vs polling PIR input (Design.md evaluation #4)

## Method

- **Question.** Mechanism 1 is interrupt-driven I/O: `pird` blocks in `poll()` on the libgpiod edge
  fd and the kernel timestamps every edge. The alternative is reading the line on a timer
  (`pird --poll=MS`, the comparison build). What does each cost when nothing happens, and how
  fast does each see a deposit?
- **Setup.** 4 cores, Raspberry Pi 3 Model B Plus Rev 1.4; Linux 6.18.50+rpt-rpi-v8. The PIR is unplugged and GPIO27
  (pin 13) drives its input, GPIO22 (pin 15), through a jumper, so every edge has a known time.
  bouquetd is stopped; `pird --stdout` runs alone. Modes: irq poll=10.
- **Idle.** pird runs 30 s (after 10 s warmup) with the line inactive. From
  `/proc/<pid>/stat` and `/proc/<pid>/status`: CPU % (of one core), wakeups/s (voluntary
  context switches: each is one sleep ended by a wakeup), mean idle time (wall time / wakeups);
  system idle % from `/proc/stat`.
- **Latency.** `pirbench` sends 20 pulses (200 ms active, 800 ms inactive) per run,
  once with the CPU idle and once with one busy loop per core (as in the soak's loaded phases).
  *detect* = CLOCK_MONOTONIC just before driving the line -> pirbench reads pird's DEPOSIT line
  (includes pird's 50 ms debounce in every mode). *stamp* = that time -> the event time pird
  recorded (ms resolution): how far the logged event time is from the real edge.

## Data

### Idle cost

| mode | CPU % | wakeups/s | mean idle (ms) | involuntary switches | system idle % |
|---|---|---|---|---|---|
| irq | 0.0000 | 1.00 | 1001.0 | 0 | 98.5 |
| poll=10 | 0.3000 | 100.15 | 10.0 | 0 | 98.6 |

### Detection latency (ms)

| mode | CPU | n | missed | double | min | p50 | p90 | p99 | max | stamp p50 | stamp max |
|---|---|---|---|---|---|---|---|---|---|---|---|
| irq | idle | 20 | 0 | 0 | 50.20 | 50.32 | 50.36 | n/a | 50.42 | 0 | 1 |
| irq | loaded | 20 | 0 | 0 | 50.35 | 52.34 | 52.40 | n/a | 55.00 | 0 | 0 |
| poll=10 | idle | 20 | 0 | 0 | 50.59 | 55.14 | 58.93 | n/a | 59.04 | 4 | 9 |
| poll=10 | loaded | 20 | 0 | 0 | 51.23 | 56.89 | 60.26 | n/a | 61.92 | 5 | 9 |

p99 is shown only with 100 or more detections. Raw rows: `latency-<mode>-<cpu>.tsv`.

## Results against Design.md evaluation #4

- irq idle CPU 0.0000% (target: near 0%, taken as < 0.1%): **MET**
- poll=10 makes 100x the wakeups of irq (100.15 vs 1.00 /s; target >= 10x): **MET**
- poll=10 detects +4.82 ms later than irq at p50, CPU idle (55.14 vs 50.32 ms)

## Conclusion

_To be written from the data above._
