/*
 * The sensor side of the logicd protocol, shared by pird and scaled. Built on
 * src/common/daemon.c (logging, heartbeat, signalfd) and src/ipc/msg.h:
 *
 *   connect to logicd, send SM_HELLO, then readings whose seq goes up by one;
 *   SM_SENSOR_OK once the sensor has checked itself and again after every
 *   reconnect; SM_SENSOR_FAULT just before exiting on a sensor fault.
 *
 * Readings are queued while logicd is unreachable and sent after the next
 * HELLO. A closed connection (logicd restarted) is noticed within a heartbeat,
 * even with nothing to send, and the sensor reconnects and vouches again. Flags both daemons take: --sock PATH, --hb-fd N, --stdout.
 */
#ifndef SENSORD_COMMON_H
#define SENSORD_COMMON_H

#include <stdbool.h>
#include <stdint.h>

#include "../ipc/msg.h"
#include "logicd_config.h"

#define NS_PER_MS INT64_C(1000000)
#define NS_PER_S  INT64_C(1000000000)

#define BQ_QUEUE_LEN 64

/*
 * Exit codes. bouquetd treats 3 as "restarting cannot fix this" and marks the
 * sensor OFFLINE at once; the others get its normal backoff and storm handling.
 */
enum bq_exit {
	BQ_EXIT_OK    = 0, /* SIGTERM or SIGINT */
	BQ_EXIT_FATAL = 1, /* unexpected failure (daemon_heartbeat() also uses 1) */
	BQ_EXIT_USAGE = 3, /* bad flags or configuration, e.g. no calibration */
	BQ_EXIT_HW    = 4, /* GPIO chip or line could not be opened or used */
	BQ_EXIT_FAULT = 5, /* sensor fault; SM_SENSOR_FAULT sent first */
};

/* SM_SENSOR_FAULT values. logicd logs them as is; it uses 1 for "disconnected". */
enum bq_fault {
	BQ_FAULT_PIR_STUCK     = 101,
	BQ_FAULT_SCALE_NO_DATA = 201,
};

enum bq_level { BQ_INFO, BQ_WARN, BQ_ERROR };

struct bq_opts {
	const char *sock; /* logicd's socket */
	int hb_fd;        /* -1 when not run under bouquetd */
	bool to_stdout;   /* print messages instead of sending them */
};

struct bq_daemon {
	sm_source source;
	bool to_stdout;
	bool healthy;     /* the sensor has checked itself */
	int sig_fd;
	int sock_fd;      /* -1 while disconnected from logicd */
	const char *sock_path;
	bool connect_warned;
	uint32_t seq;
	int64_t next_hb_ns;
	int64_t next_connect_ns;
	int64_t connect_backoff_ns;
	sensor_msg queue[BQ_QUEUE_LEN]; /* waiting for logicd */
	unsigned int q_head;
	unsigned int q_len;
	uint32_t dropped;
	uint32_t unexpected; /* messages logicd sent us; it never should */
};

void bq_log(enum bq_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
int64_t bq_now_ns(void);

void bq_opts_init(struct bq_opts *o);
/*
 * Handles a flag both daemons take, at argv[*i] (and its value, advancing *i).
 * 1 = consumed, 0 = not one of them, -1 = missing or bad value.
 */
int bq_parse_flag(struct bq_opts *o, int argc, char **argv, int *i);

/* Returns BQ_EXIT_OK, or the exit code to return from main(). */
int bq_daemon_init(struct bq_daemon *d, const char *name, sm_source source,
		   const struct bq_opts *o);
void bq_daemon_close(struct bq_daemon *d);

/* Queues a reading for logicd (or prints it with --stdout). */
void bq_emit(struct bq_daemon *d, sm_type type, int32_t value, int64_t mono_ns);
/* The sensor has checked itself: sends SM_SENSOR_OK the first time. */
void bq_set_healthy(struct bq_daemon *d, int64_t now_ns);
/* Heartbeat, reconnect, flush. daemon_heartbeat() exits if bouquetd is gone. */
void bq_service(struct bq_daemon *d, int64_t now_ns);
/* Next time bq_service() has work to do, or -1. */
int64_t bq_deadline(const struct bq_daemon *d, int64_t now_ns);
/* Call when sig_fd is readable: 1 = stop requested, 0 = nothing, -1 = error. */
int bq_stop_requested(struct bq_daemon *d);

int64_t bq_min_deadline(int64_t a, int64_t b);
/* poll() timeout in ms for a deadline; -1 (block) when there is none. */
int bq_poll_timeout(int64_t now_ns, int64_t deadline_ns);

#endif
