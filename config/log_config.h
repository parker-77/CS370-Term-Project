#ifndef LOG_CONFIG_H
#define LOG_CONFIG_H

/*
 * Tunables for logd (src/log/). Every value can be overridden at build time,
 * e.g. make test CPPFLAGS=-DLOG_FLUSH_MS=50
 */

/* Segment file size; must be a multiple of the 32-byte record. */
#ifndef LOG_SEGMENT_BYTES
#define LOG_SEGMENT_BYTES (1024 * 1024)
#endif

/* Total log size; the oldest segment is deleted past this. */
#ifndef LOG_MAX_TOTAL_BYTES
#define LOG_MAX_TOTAL_BYTES (64 * 1024 * 1024)
#endif

/* Records buffered in memory before a write(). */
#ifndef LOG_WRITE_BUF_RECORDS
#define LOG_WRITE_BUF_RECORDS 64
#endif

/* Non-decision records are written (not synced) at most this long after arrival. */
#ifndef LOG_FLUSH_MS
#define LOG_FLUSH_MS 200
#endif

/* Messages logd reads per wakeup; one fdatasync and one ACK cover the batch. */
#ifndef LOG_BATCH_MAX
#define LOG_BATCH_MAX 64
#endif

/* Decisions logicd keeps for resend until logd acknowledges them. */
#ifndef LOG_MAX_UNACKED
#define LOG_MAX_UNACKED 16
#endif

#ifndef LOG_HEARTBEAT_MS
#define LOG_HEARTBEAT_MS 1000
#endif

#ifndef LOG_DEFAULT_DIR
#define LOG_DEFAULT_DIR "/var/lib/bouquet"
#endif

#ifndef LOG_DEFAULT_SOCK
#define LOG_DEFAULT_SOCK "/run/bouquet/logd.sock"
#endif

#endif
