# Fault injection report

soak48 run of 2026-12-07 15:21:21 -0700, 480 s. Every fault is a `kill -9` of one
child of bouquetd, which runs as the installed `bouquetd.service`.

## kill -9 scaled (Design.md failure row 9)

**Injected:** `kill -9 714134` (scaled) at 2026-12-07 15:23:01, 97 s into the soak, CPU phase: loaded.

**What the system did** (soak48's checks on the evidence below):

```
PASS  scaled pid 714134 killed -> restarted as pid 714472 and up
        51: 2026-12-07T15:23:01.231092-07:00 raspberrypi bouquetd[714131]: WARN supervisor: scaled pid 714134 killed by signal 9 (Killed)
        53: 2026-12-07T15:23:01.237137-07:00 raspberrypi bouquetd[714131]: WARN supervisor: scaled: restart 1/5 in 100 ms
        54: 2026-12-07T15:23:01.335220-07:00 raspberrypi bouquetd[714131]: INFO supervisor: scaled pid 714472 started
        58: 2026-12-07T15:23:01.346889-07:00 raspberrypi bouquetd[714131]: INFO supervisor: scaled pid 714472 up
PASS  logicd marked scaled (sensor 1) faulted while down, healthy after
        52: 2026-12-07T15:23:01.235803-07:00 raspberrypi bouquetd[714133]: logicd: sensor 1 faulted (reason 1): takes in its window end UNKNOWN
        64: 2026-12-07T15:23:03.392683-07:00 raspberrypi bouquetd[714133]: logicd: sensor 1 healthy
PASS  scaled picked up from its saved baseline after the restart
        56: 2026-12-07T15:23:01.344714-07:00 raspberrypi bouquetd[714472]: scaled: INFO saved baseline 205 g
        62: 2026-12-07T15:23:03.391641-07:00 raspberrypi bouquetd[714472]: scaled: INFO no change while scaled was down
        63: 2026-12-07T15:23:03.391641-07:00 raspberrypi bouquetd[714472]: scaled: INFO sensor checked, sending SENSOR_OK
PASS  logd records: SENSOR_FAULT after the scaled kill, then SENSOR_OK from sensor 1
        1796682181	SENSOR_FAULT	1
        1796682183	SENSOR_OK	1
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-07T15:23:01.231092-07:00 raspberrypi bouquetd[714131]: WARN supervisor: scaled pid 714134 killed by signal 9 (Killed)
2026-12-07T15:23:01.235803-07:00 raspberrypi bouquetd[714133]: logicd: sensor 1 faulted (reason 1): takes in its window end UNKNOWN
2026-12-07T15:23:01.237137-07:00 raspberrypi bouquetd[714131]: WARN supervisor: scaled: restart 1/5 in 100 ms
2026-12-07T15:23:01.335220-07:00 raspberrypi bouquetd[714131]: INFO supervisor: scaled pid 714472 started
2026-12-07T15:23:01.344714-07:00 raspberrypi bouquetd[714472]: scaled: INFO up: /dev/gpiochip0 DOUT 5, PD_SCK 6
2026-12-07T15:23:01.344714-07:00 raspberrypi bouquetd[714472]: scaled: INFO saved baseline 205 g
2026-12-07T15:23:01.344714-07:00 raspberrypi bouquetd[714472]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-07T15:23:01.346889-07:00 raspberrypi bouquetd[714131]: INFO supervisor: scaled pid 714472 up
2026-12-07T15:23:02.401406-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 1 clock overruns, 0 saturated
2026-12-07T15:23:03.391641-07:00 raspberrypi bouquetd[714472]: scaled: INFO steady at 205 g
2026-12-07T15:23:03.391641-07:00 raspberrypi bouquetd[714472]: scaled: INFO no change while scaled was down
2026-12-07T15:23:03.391641-07:00 raspberrypi bouquetd[714472]: scaled: INFO sensor checked, sending SENSOR_OK
2026-12-07T15:23:03.392683-07:00 raspberrypi bouquetd[714133]: logicd: sensor 1 healthy
2026-12-07T15:24:02.482160-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 9 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-07 15:23:01  SENSOR_FAULT  1
2026-12-07 15:23:03  SENSOR_OK     1
2026-12-07 15:24:37  SENSOR_FAULT  1
2026-12-07 15:24:37  SENSOR_OK     0
```

## kill -9 pird (Design.md failure row 9)

**Injected:** `kill -9 714135` (pird) at 2026-12-07 15:24:37, 193 s into the soak, CPU phase: loaded.

**What the system did** (soak48's checks on the evidence below):

```
PASS  pird pid 714135 killed -> restarted as pid 714803 and up
        80: 2026-12-07T15:24:37.210395-07:00 raspberrypi bouquetd[714131]: WARN supervisor: pird pid 714135 killed by signal 9 (Killed)
        81: 2026-12-07T15:24:37.210395-07:00 raspberrypi bouquetd[714131]: WARN supervisor: pird: restart 1/5 in 100 ms
        82: 2026-12-07T15:24:37.311223-07:00 raspberrypi bouquetd[714131]: INFO supervisor: pird pid 714803 started
        86: 2026-12-07T15:24:37.322673-07:00 raspberrypi bouquetd[714131]: INFO supervisor: pird pid 714803 up
PASS  logicd marked pird (sensor 0) faulted while down, healthy after
        79: 2026-12-07T15:24:37.208472-07:00 raspberrypi bouquetd[714133]: logicd: sensor 0 faulted (reason 1): takes in its window end UNKNOWN
        88: 2026-12-07T15:24:37.323142-07:00 raspberrypi bouquetd[714133]: logicd: sensor 0 healthy
PASS  pird sent SENSOR_OK again after the restart
        85: 2026-12-07T15:24:37.322046-07:00 raspberrypi bouquetd[714803]: pird: INFO sensor checked, sending SENSOR_OK
PASS  logd records: SENSOR_FAULT after the pird kill, then SENSOR_OK from sensor 0
        1796682277	SENSOR_FAULT	1
        1796682277	SENSOR_OK	0
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-07T15:24:37.208472-07:00 raspberrypi bouquetd[714133]: logicd: sensor 0 faulted (reason 1): takes in its window end UNKNOWN
2026-12-07T15:24:37.210395-07:00 raspberrypi bouquetd[714131]: WARN supervisor: pird pid 714135 killed by signal 9 (Killed)
2026-12-07T15:24:37.210395-07:00 raspberrypi bouquetd[714131]: WARN supervisor: pird: restart 1/5 in 100 ms
2026-12-07T15:24:37.311223-07:00 raspberrypi bouquetd[714131]: INFO supervisor: pird pid 714803 started
2026-12-07T15:24:37.313956-07:00 raspberrypi bouquetd[714803]: pird: INFO calibrated: PIR holds 2498-3440 ms, stuck after 30000 ms
2026-12-07T15:24:37.322046-07:00 raspberrypi bouquetd[714803]: pird: INFO up: /dev/gpiochip0 line 22, PIR idle
2026-12-07T15:24:37.322046-07:00 raspberrypi bouquetd[714803]: pird: INFO sensor checked, sending SENSOR_OK
2026-12-07T15:24:37.322673-07:00 raspberrypi bouquetd[714131]: INFO supervisor: pird pid 714803 up
2026-12-07T15:24:37.322920-07:00 raspberrypi bouquetd[714803]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-07T15:24:37.323142-07:00 raspberrypi bouquetd[714133]: logicd: sensor 0 healthy
2026-12-07T15:25:02.508188-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 19 clock overruns, 0 saturated
2026-12-07T15:26:02.544475-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 22 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-07 15:24:37  SENSOR_FAULT  1
2026-12-07 15:24:37  SENSOR_OK     0
2026-12-07 15:26:14  SENSOR_OK     1
2026-12-07 15:26:14  SENSOR_OK     0
2026-12-07 15:26:34  WEIGHT_DELTA  -205
```

## kill -9 logicd (Design.md failure row 22)

**Injected:** `kill -9 714133` (logicd) at 2026-12-07 15:26:13, 289 s into the soak, CPU phase: idle.

**What the system did** (soak48's checks on the evidence below):

```
PASS  logicd pid 714133 killed -> restarted as pid 715055 and up
        99: 2026-12-07T15:26:13.106035-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logicd pid 714133 killed by signal 9 (Killed)
        100: 2026-12-07T15:26:13.106035-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logicd: restart 1/5 in 100 ms
        101: 2026-12-07T15:26:13.205172-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logicd pid 715055 started
        103: 2026-12-07T15:26:13.209231-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logicd pid 715055 up
PASS  logd kept running while logicd was down
PASS  pird reconnected to the new logicd
        108: 2026-12-07T15:26:14.427475-07:00 raspberrypi bouquetd[714803]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
PASS  scaled reconnected to the new logicd
        106: 2026-12-07T15:26:14.406196-07:00 raspberrypi bouquetd[714472]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
PASS  the new logicd accepted sensor 0 as healthy
        109: 2026-12-07T15:26:14.428758-07:00 raspberrypi bouquetd[715055]: logicd: sensor 0 healthy
PASS  the new logicd accepted sensor 1 as healthy
        107: 2026-12-07T15:26:14.407672-07:00 raspberrypi bouquetd[715055]: logicd: sensor 1 healthy
PASS  logd recorded SENSOR_OK from sensor 0 within 120 s (nothing dropped before logd's HELLO_ACK)
        1796682374	SENSOR_OK	0
PASS  logd recorded SENSOR_OK from sensor 1 within 120 s (nothing dropped before logd's HELLO_ACK)
        1796682374	SENSOR_OK	1
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-07T15:26:13.106035-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logicd pid 714133 killed by signal 9 (Killed)
2026-12-07T15:26:13.106035-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logicd: restart 1/5 in 100 ms
2026-12-07T15:26:13.205172-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logicd pid 715055 started
2026-12-07T15:26:13.207361-07:00 raspberrypi bouquetd[715055]: logicd: up: listening on /run/bouquet/logicd.sock, logd at /run/bouquet/logd.sock, window 90000 ms
2026-12-07T15:26:13.209231-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logicd pid 715055 up
2026-12-07T15:26:13.406032-07:00 raspberrypi bouquetd[714472]: scaled: WARN logicd closed the connection; reconnecting
2026-12-07T15:26:13.426159-07:00 raspberrypi bouquetd[714803]: pird: WARN logicd closed the connection; reconnecting
2026-12-07T15:26:14.406196-07:00 raspberrypi bouquetd[714472]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-07T15:26:14.407672-07:00 raspberrypi bouquetd[715055]: logicd: sensor 1 healthy
2026-12-07T15:26:14.427475-07:00 raspberrypi bouquetd[714803]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-07T15:26:14.428758-07:00 raspberrypi bouquetd[715055]: logicd: sensor 0 healthy
2026-12-07T15:26:34.880873-07:00 raspberrypi bouquetd[714472]: scaled: INFO weight -205 g
2026-12-07T15:27:02.580773-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 26 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-07 15:26:14  SENSOR_OK     1
2026-12-07 15:26:14  SENSOR_OK     0
2026-12-07 15:26:34  WEIGHT_DELTA  -205
2026-12-07 15:27:49  RECOVERY      0
2026-12-07 15:28:04  UNPAID        205
2026-12-07 15:28:10  WEIGHT_DELTA  205
```

## kill -9 logd (Design.md failure row 23)

**Injected:** `kill -9 714132` (logd) at 2026-12-07 15:27:49, 385 s into the soak, CPU phase: idle.

**What the system did** (soak48's checks on the evidence below):

```
PASS  logd pid 714132 killed -> restarted as pid 715381 and up
        127: 2026-12-07T15:27:49.095609-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logd pid 714132 killed by signal 9 (Killed)
        128: 2026-12-07T15:27:49.095609-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logd: restart 1/5 in 100 ms
        129: 2026-12-07T15:27:49.195590-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logd pid 715381 started
        130: 2026-12-07T15:27:49.197744-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logd pid 715381 up
PASS  the new logd scanned the log: nothing skipped or truncated
        131: 2026-12-07T15:27:49.198210-07:00 raspberrypi bouquetd[715381]: logd: recovery: 13 records, 0 skipped, 0 bytes truncated, last seq 13
PASS  logicd kept running while logd was down
PASS  logd wrote a RECOVERY record (0 skipped) after its restart
        1796682469	RECOVERY	0
PASS  no events lost while logd was down (logicd events dropped 0 before and after)
        2026-12-07T15:27:13.277006-07:00 raspberrypi bouquetd[715055]: logicd: heartbeat: up 60 s; logd connected, 0 unacked; pird OK, scaled OK; deposits 0, weight removed 1 (-205 g), weight added 0 (+0 g), PAID 0, UNPAID 0, UNKNOWN 0, DONATION 0, sensor faults 0, sensor OK 2; events dropped 0, sensor msgs lost 0, bad 0
        2026-12-07T15:28:13.338706-07:00 raspberrypi bouquetd[715055]: logicd: heartbeat: up 120 s; logd connected, 0 unacked; pird OK, scaled OK; deposits 0, weight removed 1 (-205 g), weight added 1 (+205 g), PAID 0, UNPAID 1, UNKNOWN 0, DONATION 0, sensor faults 0, sensor OK 2; events dropped 0, sensor msgs lost 0, bad 0
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-07T15:27:49.095609-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logd pid 714132 killed by signal 9 (Killed)
2026-12-07T15:27:49.095609-07:00 raspberrypi bouquetd[714131]: WARN supervisor: logd: restart 1/5 in 100 ms
2026-12-07T15:27:49.195590-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logd pid 715381 started
2026-12-07T15:27:49.197744-07:00 raspberrypi bouquetd[714131]: INFO supervisor: logd pid 715381 up
2026-12-07T15:27:49.198210-07:00 raspberrypi bouquetd[715381]: logd: recovery: 13 records, 0 skipped, 0 bytes truncated, last seq 13
2026-12-07T15:27:49.234047-07:00 raspberrypi bouquetd[715381]: logd: up: boot 16, listening on /run/bouquet/logd.sock
2026-12-07T15:28:02.616318-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 36 clock overruns, 0 saturated
2026-12-07T15:28:10.230907-07:00 raspberrypi bouquetd[714472]: scaled: INFO weight +205 g
2026-12-07T15:28:26.012818-07:00 raspberrypi bouquetd[714472]: scaled: INFO weight -205 g
2026-12-07T15:28:26.116777-07:00 raspberrypi bouquetd[714803]: pird: INFO deposit #1 (1 edge)
2026-12-07T15:29:02.642998-07:00 raspberrypi bouquetd[714472]: scaled: WARN discarded samples: 44 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-07 15:27:49  RECOVERY      0
2026-12-07 15:28:04  UNPAID        205
2026-12-07 15:28:10  WEIGHT_DELTA  205
2026-12-07 15:28:26  WEIGHT_DELTA  -205
2026-12-07 15:28:26  DEPOSIT       0
2026-12-07 15:28:26  PAID          205
2026-12-07 15:29:25  SENSOR_FAULT  1
2026-12-07 15:29:25  SENSOR_FAULT  1
2026-12-07 15:29:26  SHUTDOWN      0
```
