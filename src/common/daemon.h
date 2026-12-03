#ifndef DAEMON_H
#define DAEMON_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * Helpers shared by the daemons (logd, logicd, bouquetd): stderr logging, the
 * monotonic clock, flag parsing, the supervisor heartbeat, the listening
 * socket and the shutdown signalfd. Linux only.
 */

/* Exit code when the heartbeat pipe shows the supervisor is gone. */
#define DAEMON_EXIT_FATAL 1

/* Prefix for daemon_say ("logd", "logicd"). Call first thing in main. */
void daemon_set_name(const char *prog);

/* One line to stderr (journald): "<prog>: <message>". */
void daemon_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * "<prefix>: <message>\n" to stderr in a single write(), so lines from the
 * processes sharing bouquetd's stderr never interleave. Lines longer than
 * DAEMON_LINE_MAX are cut short, never dropped.
 */
#define DAEMON_LINE_MAX 1024 /* <= PIPE_BUF: one write() to a pipe is atomic */
void daemon_vsay(const char *prefix, const char *fmt, va_list ap)
    __attribute__((format(printf, 2, 0)));

uint64_t daemon_now_ns(void); /* CLOCK_MONOTONIC */
uint64_t daemon_now_ms(void);

/* A whole non-negative decimal number; false on junk, a sign or overflow. */
bool daemon_parse_u64(const char *s, uint64_t *out);

/* Makes fd the heartbeat pipe (non-blocking). -1 with errno set on failure. */
int daemon_hb_open(int fd);

/* One byte to the supervisor's pipe; exits DAEMON_EXIT_FATAL if the pipe is closed. */
void daemon_heartbeat(void);

/* A non-blocking SOCK_SEQPACKET listener on path (a stale file is replaced), or -1. */
int daemon_listen(const char *path, int backlog);

/* Blocks SIGTERM/SIGINT, ignores SIGPIPE, and returns a signalfd for them, or -1. */
int daemon_signalfd(void);

#endif
