#ifndef LOGICD_CONFIG_H
#define LOGICD_CONFIG_H

/* Tunables for the logicd process (src/logic/logicd.c). Override at build time with -D. */

#ifndef LOGICD_DEFAULT_SOCK
#define LOGICD_DEFAULT_SOCK "/run/bouquet/logicd.sock"
#endif

#ifndef LOGICD_HEARTBEAT_MS
#define LOGICD_HEARTBEAT_MS 1000
#endif

/*
 * Heartbeat LOG line: cumulative event and verdict counts since logicd started
 * (Design.md row 19). Not the 1 s heartbeat pipe above. The flag
 * --heartbeat-log-ms overrides it; so does make HEARTBEAT_LOG_MS=N.
 */
#ifndef LOGICD_HEARTBEAT_LOG_MS
#define LOGICD_HEARTBEAT_LOG_MS 3600000
#endif

/* Sensor connections held at once: pird, scaled, and room for one reconnecting. */
#ifndef LOGICD_MAX_CONNS
#define LOGICD_MAX_CONNS 4
#endif

/* Verdicts waiting for a free logd slot. One event can yield a few verdicts. */
#ifndef LOGICD_PENDING_MAX
#define LOGICD_PENDING_MAX 64
#endif

/* Messages read from one sensor per wakeup, so one chatty sensor cannot starve the rest. */
#ifndef LOGICD_MSGS_PER_WAKE
#define LOGICD_MSGS_PER_WAKE 16
#endif

/* On SIGTERM, how long to wait for logd to acknowledge outstanding decisions. */
#ifndef LOGICD_DRAIN_MS
#define LOGICD_DRAIN_MS 3000
#endif

/* Logged as the value of a SENSOR_FAULT event that logicd itself raised. */
#ifndef LOGICD_FAULT_DISCONNECT
#define LOGICD_FAULT_DISCONNECT 1
#endif

#endif
