#ifndef SUPERVISOR_CONFIG_H
#define SUPERVISOR_CONFIG_H

/*
 * Tunables for bouquetd (src/sup/). Override at build time with -D; the process
 * tests also shorten them with flags.
 */

/* A RUNNING child that sends no heartbeat for this long is hung: SIGKILL + restart (row 10). */
#ifndef SUP_HB_TIMEOUT_MS
#define SUP_HB_TIMEOUT_MS 10000
#endif

/* A STARTING child has this long to send its first heartbeat. */
#ifndef SUP_START_GRACE_MS
#define SUP_START_GRACE_MS 20000
#endif

/* Restart delay: BASE << (streak-1), capped. */
#ifndef SUP_BACKOFF_BASE_MS
#define SUP_BACKOFF_BASE_MS 100
#endif
#ifndef SUP_BACKOFF_CAP_MS
#define SUP_BACKOFF_CAP_MS 5000
#endif

/* More than STORM_MAX restarts inside STORM_WINDOW_MS => OFFLINE, one retry per OFFLINE_RETRY_MS (row 11). */
#ifndef SUP_STORM_MAX
#define SUP_STORM_MAX 5
#endif
#ifndef SUP_STORM_WINDOW_MS
#define SUP_STORM_WINDOW_MS 600000
#endif
#ifndef SUP_OFFLINE_RETRY_MS
#define SUP_OFFLINE_RETRY_MS 60000
#endif

/* Up this long without failing: the failure streak resets and OFFLINE is cleared. */
#ifndef SUP_STABLE_MS
#define SUP_STABLE_MS 30000
#endif

/* At shutdown each stage gets this long after SIGTERM before SIGKILL. */
#ifndef SUP_STOP_TIMEOUT_MS
#define SUP_STOP_TIMEOUT_MS 8000
#endif

/* READY=1 goes to systemd once logd and logicd beat, or after this long regardless. */
#ifndef SUP_READY_GRACE_MS
#define SUP_READY_GRACE_MS 20000
#endif

/*
 * Heartbeat LOG line (liveness, RSS, restarts per process; Design.md row 19), not
 * the per-child heartbeat pipe. The first goes out right after READY. The
 * flag --heartbeat-log-ms overrides it; so does make HEARTBEAT_LOG_MS=N.
 */
#ifndef SUP_HEARTBEAT_LOG_MS
#define SUP_HEARTBEAT_LOG_MS 3600000
#endif

/* Upper bound on SUP_STORM_MAX: size of the per-child restart history. */
#define SUP_RESTART_RING 16

#endif
