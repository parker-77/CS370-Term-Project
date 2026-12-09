# Fault injection report

soak48 run of 2026-12-08 17:02:39 -0700, 50400 s. Every fault is a `kill -9` of one
child of bouquetd, which runs as the installed `bouquetd.service`.

## kill -9 scaled (Design.md failure row 9)

**Injected:** `kill -9 2303` (scaled) at 2026-12-08 19:50:42, 10080 s into the soak, CPU phase: idle.

**What the system did** (soak48's checks on the evidence below):

```
PASS  scaled pid 2303 killed -> restarted as pid 32228 and up
        268: 2026-12-08T19:50:42.876922-07:00 raspberrypi bouquetd[2300]: WARN supervisor: scaled pid 2303 killed by signal 9 (Killed)
        269: 2026-12-08T19:50:42.876922-07:00 raspberrypi bouquetd[2300]: WARN supervisor: scaled: restart 1/5 in 100 ms
        270: 2026-12-08T19:50:42.977619-07:00 raspberrypi bouquetd[2300]: INFO supervisor: scaled pid 32228 started
        274: 2026-12-08T19:50:42.985721-07:00 raspberrypi bouquetd[2300]: INFO supervisor: scaled pid 32228 up
PASS  logicd marked scaled (sensor 1) faulted while down, healthy after
        267: 2026-12-08T19:50:42.875558-07:00 raspberrypi bouquetd[2302]: logicd: sensor 1 faulted (reason 1): takes in its window end UNKNOWN
        279: 2026-12-08T19:50:45.001980-07:00 raspberrypi bouquetd[2302]: logicd: sensor 1 healthy
PASS  scaled picked up from its saved baseline after the restart
        272: 2026-12-08T19:50:42.983241-07:00 raspberrypi bouquetd[32228]: scaled: INFO saved baseline 204 g
        277: 2026-12-08T19:50:44.999916-07:00 raspberrypi bouquetd[32228]: scaled: INFO no change while scaled was down
        278: 2026-12-08T19:50:44.999916-07:00 raspberrypi bouquetd[32228]: scaled: INFO sensor checked, sending SENSOR_OK
PASS  logd records: SENSOR_FAULT after the scaled kill, then SENSOR_OK from sensor 1
        1796784642	SENSOR_FAULT	1
        1796784644	SENSOR_OK	1
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-08T19:50:42.875558-07:00 raspberrypi bouquetd[2302]: logicd: sensor 1 faulted (reason 1): takes in its window end UNKNOWN
2026-12-08T19:50:42.876922-07:00 raspberrypi bouquetd[2300]: WARN supervisor: scaled pid 2303 killed by signal 9 (Killed)
2026-12-08T19:50:42.876922-07:00 raspberrypi bouquetd[2300]: WARN supervisor: scaled: restart 1/5 in 100 ms
2026-12-08T19:50:42.977619-07:00 raspberrypi bouquetd[2300]: INFO supervisor: scaled pid 32228 started
2026-12-08T19:50:42.983241-07:00 raspberrypi bouquetd[32228]: scaled: INFO up: /dev/gpiochip0 DOUT 5, PD_SCK 6
2026-12-08T19:50:42.983241-07:00 raspberrypi bouquetd[32228]: scaled: INFO saved baseline 204 g
2026-12-08T19:50:42.985432-07:00 raspberrypi bouquetd[32228]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-08T19:50:42.985721-07:00 raspberrypi bouquetd[2300]: INFO supervisor: scaled pid 32228 up
2026-12-08T19:50:44.999916-07:00 raspberrypi bouquetd[32228]: scaled: INFO steady at 204 g
2026-12-08T19:50:44.999916-07:00 raspberrypi bouquetd[32228]: scaled: INFO no change while scaled was down
2026-12-08T19:50:44.999916-07:00 raspberrypi bouquetd[32228]: scaled: INFO sensor checked, sending SENSOR_OK
2026-12-08T19:50:45.001980-07:00 raspberrypi bouquetd[2302]: logicd: sensor 1 healthy
2026-12-08T19:50:51.960067-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1 clock overruns, 0 saturated
2026-12-08T19:51:51.994717-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 14 clock overruns, 0 saturated
2026-12-08T19:52:52.024907-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 24 clock overruns, 0 saturated
2026-12-08T19:53:52.048258-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 31 clock overruns, 0 saturated
2026-12-08T19:54:52.056728-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 48 clock overruns, 0 saturated
2026-12-08T19:55:52.087412-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 61 clock overruns, 0 saturated
2026-12-08T19:56:52.107938-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 77 clock overruns, 0 saturated
2026-12-08T19:57:52.129946-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 88 clock overruns, 0 saturated
2026-12-08T19:58:52.155687-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 97 clock overruns, 0 saturated
2026-12-08T19:59:52.164283-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 107 clock overruns, 0 saturated
2026-12-08T20:00:52.207183-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 117 clock overruns, 0 saturated
2026-12-08T20:01:52.234486-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 127 clock overruns, 0 saturated
2026-12-08T20:02:52.242824-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 137 clock overruns, 0 saturated
2026-12-08T20:03:52.289273-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 145 clock overruns, 0 saturated
2026-12-08T20:04:52.319259-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 153 clock overruns, 0 saturated
2026-12-08T20:05:52.320531-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 161 clock overruns, 0 saturated
2026-12-08T20:06:52.383691-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 167 clock overruns, 0 saturated
2026-12-08T20:07:52.416522-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 170 clock overruns, 0 saturated
2026-12-08T20:08:52.449384-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 175 clock overruns, 0 saturated
2026-12-08T20:09:52.461241-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 179 clock overruns, 0 saturated
2026-12-08T20:10:52.469003-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 182 clock overruns, 0 saturated
2026-12-08T20:11:52.479103-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 187 clock overruns, 0 saturated
2026-12-08T20:12:52.536532-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 191 clock overruns, 0 saturated
2026-12-08T20:13:52.545310-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 193 clock overruns, 0 saturated
2026-12-08T20:14:52.662296-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 199 clock overruns, 0 saturated
2026-12-08T20:15:52.699101-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 203 clock overruns, 0 saturated
2026-12-08T20:16:52.738139-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 207 clock overruns, 0 saturated
2026-12-08T20:17:52.777673-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 212 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-08 19:50:42  SENSOR_FAULT  1
2026-12-08 19:50:44  SENSOR_OK     1
```

## kill -9 pird (Design.md failure row 9)

**Injected:** `kill -9 2304` (pird) at 2026-12-08 22:38:42, 20160 s into the soak, CPU phase: loaded.

**What the system did** (soak48's checks on the evidence below):

```
PASS  pird pid 2304 killed -> restarted as pid 61676 and up
        468: 2026-12-08T22:38:42.611223-07:00 raspberrypi bouquetd[2300]: WARN supervisor: pird pid 2304 killed by signal 9 (Killed)
        469: 2026-12-08T22:38:42.611223-07:00 raspberrypi bouquetd[2300]: WARN supervisor: pird: restart 1/5 in 100 ms
        470: 2026-12-08T22:38:42.713825-07:00 raspberrypi bouquetd[2300]: INFO supervisor: pird pid 61676 started
        475: 2026-12-08T22:38:42.725142-07:00 raspberrypi bouquetd[2300]: INFO supervisor: pird pid 61676 up
PASS  logicd marked pird (sensor 0) faulted while down, healthy after
        467: 2026-12-08T22:38:42.609509-07:00 raspberrypi bouquetd[2302]: logicd: sensor 0 faulted (reason 1): takes in its window end UNKNOWN
        476: 2026-12-08T22:38:42.725396-07:00 raspberrypi bouquetd[2302]: logicd: sensor 0 healthy
PASS  pird sent SENSOR_OK again after the restart
        473: 2026-12-08T22:38:42.724103-07:00 raspberrypi bouquetd[61676]: pird: INFO sensor checked, sending SENSOR_OK
PASS  logd records: SENSOR_FAULT after the pird kill, then SENSOR_OK from sensor 0
        1796794722	SENSOR_FAULT	1
        1796794722	SENSOR_OK	0
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-08T22:38:42.609509-07:00 raspberrypi bouquetd[2302]: logicd: sensor 0 faulted (reason 1): takes in its window end UNKNOWN
2026-12-08T22:38:42.611223-07:00 raspberrypi bouquetd[2300]: WARN supervisor: pird pid 2304 killed by signal 9 (Killed)
2026-12-08T22:38:42.611223-07:00 raspberrypi bouquetd[2300]: WARN supervisor: pird: restart 1/5 in 100 ms
2026-12-08T22:38:42.713825-07:00 raspberrypi bouquetd[2300]: INFO supervisor: pird pid 61676 started
2026-12-08T22:38:42.716360-07:00 raspberrypi bouquetd[61676]: pird: INFO calibrated: PIR holds 3109-3141 ms, stuck after 30000 ms
2026-12-08T22:38:42.724103-07:00 raspberrypi bouquetd[61676]: pird: INFO up: /dev/gpiochip0 line 22, PIR idle
2026-12-08T22:38:42.724103-07:00 raspberrypi bouquetd[61676]: pird: INFO sensor checked, sending SENSOR_OK
2026-12-08T22:38:42.724878-07:00 raspberrypi bouquetd[61676]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-08T22:38:42.725142-07:00 raspberrypi bouquetd[2300]: INFO supervisor: pird pid 61676 up
2026-12-08T22:38:42.725396-07:00 raspberrypi bouquetd[2302]: logicd: sensor 0 healthy
2026-12-08T22:38:56.905434-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1277 clock overruns, 0 saturated
2026-12-08T22:39:56.921584-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1279 clock overruns, 0 saturated
2026-12-08T22:40:56.987986-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1284 clock overruns, 0 saturated
2026-12-08T22:41:57.002441-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1285 clock overruns, 0 saturated
2026-12-08T22:42:57.068571-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1289 clock overruns, 0 saturated
2026-12-08T22:43:57.086223-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1295 clock overruns, 0 saturated
2026-12-08T22:44:57.153509-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1301 clock overruns, 0 saturated
2026-12-08T22:45:57.172348-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1305 clock overruns, 0 saturated
2026-12-08T22:46:57.190600-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1310 clock overruns, 0 saturated
2026-12-08T22:47:57.209506-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1313 clock overruns, 0 saturated
2026-12-08T22:48:57.280076-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1318 clock overruns, 0 saturated
2026-12-08T22:49:57.299419-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1325 clock overruns, 0 saturated
2026-12-08T22:50:57.366025-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1327 clock overruns, 0 saturated
2026-12-08T22:51:57.381277-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1334 clock overruns, 0 saturated
2026-12-08T22:52:57.441158-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1337 clock overruns, 0 saturated
2026-12-08T22:53:57.495674-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1343 clock overruns, 0 saturated
2026-12-08T22:54:57.501639-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1348 clock overruns, 0 saturated
2026-12-08T22:55:57.559850-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1352 clock overruns, 0 saturated
2026-12-08T22:56:57.565951-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1355 clock overruns, 0 saturated
2026-12-08T22:57:57.626956-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1359 clock overruns, 0 saturated
2026-12-08T22:58:57.638340-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1363 clock overruns, 0 saturated
2026-12-08T22:59:57.654297-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1366 clock overruns, 0 saturated
2026-12-08T23:00:57.722767-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1370 clock overruns, 0 saturated
2026-12-08T23:01:57.743687-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1373 clock overruns, 0 saturated
2026-12-08T23:02:57.764570-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1383 clock overruns, 0 saturated
2026-12-08T23:03:57.783687-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1390 clock overruns, 0 saturated
2026-12-08T23:04:57.802058-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1401 clock overruns, 0 saturated
2026-12-08T23:05:57.872209-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1408 clock overruns, 0 saturated
2026-12-08T23:06:57.943375-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1419 clock overruns, 0 saturated
2026-12-08T23:07:58.015566-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 1428 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-08 22:38:42  SENSOR_FAULT  1
2026-12-08 22:38:42  SENSOR_OK     0
```

## kill -9 logicd (Design.md failure row 22)

**Injected:** `kill -9 2302` (logicd) at 2026-12-09 01:26:42, 30240 s into the soak, CPU phase: idle.

**What the system did** (soak48's checks on the evidence below):

```
PASS  logicd pid 2302 killed -> restarted as pid 91199 and up
        665: 2026-12-09T01:26:42.517466-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logicd pid 2302 killed by signal 9 (Killed)
        666: 2026-12-09T01:26:42.517466-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logicd: restart 1/5 in 100 ms
        667: 2026-12-09T01:26:42.619284-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logicd pid 91199 started
        669: 2026-12-09T01:26:42.623474-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logicd pid 91199 up
PASS  logd kept running while logicd was down
PASS  pird reconnected to the new logicd
        674: 2026-12-09T01:26:43.784617-07:00 raspberrypi bouquetd[61676]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
PASS  scaled reconnected to the new logicd
        672: 2026-12-09T01:26:43.678973-07:00 raspberrypi bouquetd[32228]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
PASS  the new logicd accepted sensor 0 as healthy
        675: 2026-12-09T01:26:43.785984-07:00 raspberrypi bouquetd[91199]: logicd: sensor 0 healthy
PASS  the new logicd accepted sensor 1 as healthy
        673: 2026-12-09T01:26:43.680565-07:00 raspberrypi bouquetd[91199]: logicd: sensor 1 healthy
PASS  logd recorded SENSOR_OK from sensor 0 within 120 s (nothing dropped before logd's HELLO_ACK)
        1796804803	SENSOR_OK	0
PASS  logd recorded SENSOR_OK from sensor 1 within 120 s (nothing dropped before logd's HELLO_ACK)
        1796804803	SENSOR_OK	1
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-09T01:26:42.517466-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logicd pid 2302 killed by signal 9 (Killed)
2026-12-09T01:26:42.517466-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logicd: restart 1/5 in 100 ms
2026-12-09T01:26:42.619284-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logicd pid 91199 started
2026-12-09T01:26:42.621245-07:00 raspberrypi bouquetd[91199]: logicd: up: listening on /run/bouquet/logicd.sock, logd at /run/bouquet/logd.sock, window 90000 ms
2026-12-09T01:26:42.623474-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logicd pid 91199 up
2026-12-09T01:26:42.678649-07:00 raspberrypi bouquetd[32228]: scaled: WARN logicd closed the connection; reconnecting
2026-12-09T01:26:42.783487-07:00 raspberrypi bouquetd[61676]: pird: WARN logicd closed the connection; reconnecting
2026-12-09T01:26:43.678973-07:00 raspberrypi bouquetd[32228]: scaled: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-09T01:26:43.680565-07:00 raspberrypi bouquetd[91199]: logicd: sensor 1 healthy
2026-12-09T01:26:43.784617-07:00 raspberrypi bouquetd[61676]: pird: INFO connected to logicd at /run/bouquet/logicd.sock
2026-12-09T01:26:43.785984-07:00 raspberrypi bouquetd[91199]: logicd: sensor 0 healthy
2026-12-09T01:27:02.685780-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2661 clock overruns, 0 saturated
2026-12-09T01:28:02.698346-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2671 clock overruns, 0 saturated
2026-12-09T01:29:02.734479-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2680 clock overruns, 0 saturated
2026-12-09T01:30:02.757486-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2684 clock overruns, 0 saturated
2026-12-09T01:31:02.765305-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2695 clock overruns, 0 saturated
2026-12-09T01:32:02.811574-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2702 clock overruns, 0 saturated
2026-12-09T01:33:02.835550-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2710 clock overruns, 0 saturated
2026-12-09T01:34:02.861150-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2721 clock overruns, 0 saturated
2026-12-09T01:35:02.889740-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2731 clock overruns, 0 saturated
2026-12-09T01:36:02.905578-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2744 clock overruns, 0 saturated
2026-12-09T01:37:02.915874-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2754 clock overruns, 0 saturated
2026-12-09T01:38:02.976709-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2769 clock overruns, 0 saturated
2026-12-09T01:39:03.008381-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2779 clock overruns, 0 saturated
2026-12-09T01:40:03.037333-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2786 clock overruns, 0 saturated
2026-12-09T01:41:03.058179-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2799 clock overruns, 0 saturated
2026-12-09T01:42:03.063961-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2808 clock overruns, 0 saturated
2026-12-09T01:43:03.111012-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2824 clock overruns, 0 saturated
2026-12-09T01:44:03.133160-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2831 clock overruns, 0 saturated
2026-12-09T01:45:03.156170-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2837 clock overruns, 0 saturated
2026-12-09T01:46:03.175574-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2844 clock overruns, 0 saturated
2026-12-09T01:47:03.196220-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2853 clock overruns, 0 saturated
2026-12-09T01:48:03.217325-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2863 clock overruns, 0 saturated
2026-12-09T01:49:03.237465-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2870 clock overruns, 0 saturated
2026-12-09T01:50:03.258213-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2878 clock overruns, 0 saturated
2026-12-09T01:51:03.280227-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2888 clock overruns, 0 saturated
2026-12-09T01:52:03.303136-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2894 clock overruns, 0 saturated
2026-12-09T01:53:03.325883-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2908 clock overruns, 0 saturated
2026-12-09T01:54:03.353138-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2921 clock overruns, 0 saturated
2026-12-09T01:55:03.381142-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 2932 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-09 01:26:43  SENSOR_OK     1
2026-12-09 01:26:43  SENSOR_OK     0
```

## kill -9 logd (Design.md failure row 23)

**Injected:** `kill -9 2301` (logd) at 2026-12-09 04:14:42, 40320 s into the soak, CPU phase: loaded.

**What the system did** (soak48's checks on the evidence below):

```
PASS  logd pid 2301 killed -> restarted as pid 120843 and up
        864: 2026-12-09T04:14:42.997693-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logd pid 2301 killed by signal 9 (Killed)
        865: 2026-12-09T04:14:42.997693-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logd: restart 1/5 in 100 ms
        866: 2026-12-09T04:14:43.104088-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logd pid 120843 started
        867: 2026-12-09T04:14:43.105557-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logd pid 120843 up
PASS  the new logd scanned the log: nothing skipped or truncated
        868: 2026-12-09T04:14:43.106017-07:00 raspberrypi bouquetd[120843]: logd: recovery: 30 records, 0 skipped, 0 bytes truncated, last seq 30
PASS  logicd kept running while logd was down
PASS  logd wrote a RECOVERY record (0 skipped) after its restart
        1796814883	RECOVERY	0
PASS  no events lost while logd was down (logicd events dropped 0 before and after)
        2026-12-09T03:26:44.433163-07:00 raspberrypi bouquetd[91199]: logicd: heartbeat: up 7201 s; logd connected, 0 unacked; pird OK, scaled OK; deposits 0, weight removed 0 (0 g), weight added 0 (+0 g), PAID 0, UNPAID 0, UNKNOWN 0, DONATION 0, sensor faults 0, sensor OK 2; events dropped 0, sensor msgs lost 0, bad 0
        2026-12-09T04:26:45.360103-07:00 raspberrypi bouquetd[91199]: logicd: heartbeat: up 10802 s; logd connected, 0 unacked; pird OK, scaled OK; deposits 0, weight removed 0 (0 g), weight added 0 (+0 g), PAID 0, UNPAID 0, UNKNOWN 0, DONATION 0, sensor faults 0, sensor OK 2; events dropped 0, sensor msgs lost 0, bad 0
```

**Journal** (`journal.log` from the kill, latency and heartbeat lines left out, first 40):

```
2026-12-09T04:14:42.997693-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logd pid 2301 killed by signal 9 (Killed)
2026-12-09T04:14:42.997693-07:00 raspberrypi bouquetd[2300]: WARN supervisor: logd: restart 1/5 in 100 ms
2026-12-09T04:14:43.104088-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logd pid 120843 started
2026-12-09T04:14:43.105557-07:00 raspberrypi bouquetd[2300]: INFO supervisor: logd pid 120843 up
2026-12-09T04:14:43.106017-07:00 raspberrypi bouquetd[120843]: logd: recovery: 30 records, 0 skipped, 0 bytes truncated, last seq 30
2026-12-09T04:14:43.180872-07:00 raspberrypi bouquetd[120843]: logd: up: boot 19, listening on /run/bouquet/logd.sock
2026-12-09T04:15:07.332226-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3892 clock overruns, 0 saturated
2026-12-09T04:16:07.351299-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3896 clock overruns, 0 saturated
2026-12-09T04:17:07.357239-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3899 clock overruns, 0 saturated
2026-12-09T04:18:07.393143-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3905 clock overruns, 0 saturated
2026-12-09T04:19:07.407254-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3908 clock overruns, 0 saturated
2026-12-09T04:20:07.410045-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3912 clock overruns, 0 saturated
2026-12-09T04:21:07.419866-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3918 clock overruns, 0 saturated
2026-12-09T04:22:07.419094-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3921 clock overruns, 0 saturated
2026-12-09T04:23:07.426659-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3924 clock overruns, 0 saturated
2026-12-09T04:24:07.435467-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3926 clock overruns, 0 saturated
2026-12-09T04:25:07.446047-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3931 clock overruns, 0 saturated
2026-12-09T04:26:07.507453-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3937 clock overruns, 0 saturated
2026-12-09T04:27:07.521984-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3938 clock overruns, 0 saturated
2026-12-09T04:28:07.539252-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3940 clock overruns, 0 saturated
2026-12-09T04:29:07.557250-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3946 clock overruns, 0 saturated
2026-12-09T04:30:07.573358-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3951 clock overruns, 0 saturated
2026-12-09T04:31:07.576264-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3962 clock overruns, 0 saturated
2026-12-09T04:32:07.585462-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3964 clock overruns, 0 saturated
2026-12-09T04:33:07.588583-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3970 clock overruns, 0 saturated
2026-12-09T04:34:07.696523-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3977 clock overruns, 0 saturated
2026-12-09T04:35:07.801183-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3981 clock overruns, 0 saturated
2026-12-09T04:36:07.864426-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3985 clock overruns, 0 saturated
2026-12-09T04:37:07.883761-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3992 clock overruns, 0 saturated
2026-12-09T04:38:07.901521-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 3997 clock overruns, 0 saturated
2026-12-09T04:39:07.916023-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4002 clock overruns, 0 saturated
2026-12-09T04:40:07.933964-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4007 clock overruns, 0 saturated
2026-12-09T04:41:07.953658-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4010 clock overruns, 0 saturated
2026-12-09T04:42:07.974285-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4014 clock overruns, 0 saturated
2026-12-09T04:43:07.997291-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4021 clock overruns, 0 saturated
2026-12-09T04:44:08.021015-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4029 clock overruns, 0 saturated
2026-12-09T04:45:08.042430-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4031 clock overruns, 0 saturated
2026-12-09T04:46:08.067947-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4039 clock overruns, 0 saturated
2026-12-09T04:47:08.093155-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4041 clock overruns, 0 saturated
2026-12-09T04:48:08.121587-07:00 raspberrypi bouquetd[32228]: scaled: WARN discarded samples: 4046 clock overruns, 0 saturated
```

**Records** (decoded from `raw/`, 5 s before to 120 s after the kill: wall time, type, value):

```
2026-12-09 04:14:43  RECOVERY      0
```
