#define _GNU_SOURCE

#include "sensord_common.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../common/daemon.h"
#include "sensor_config.h"

#define BQ_CONNECT_MIN_NS (1 * NS_PER_S)
#define BQ_CONNECT_MAX_NS (30 * NS_PER_S)
#define BQ_FLUSH_RETRY_NS (100 * NS_PER_MS)
#define BQ_HEARTBEAT_NS   (SENSOR_HEARTBEAT_MS * NS_PER_MS)

void bq_log(enum bq_level level, const char *fmt, ...)
{
	static const char *const names[] = { "INFO", "WARN", "ERROR" };
	char msg[512];
	va_list ap;

	/* A message longer than the buffer is cut short, never dropped. */
	va_start(ap, fmt);
	(void)vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	daemon_say("%s %s", names[level], msg);
}

int64_t bq_now_ns(void)
{
	return (int64_t)daemon_now_ns();
}

void bq_opts_init(struct bq_opts *o)
{
	o->sock = LOGICD_DEFAULT_SOCK;
	o->hb_fd = -1;
	o->to_stdout = false;
}

int bq_parse_flag(struct bq_opts *o, int argc, char **argv, int *i)
{
	const char *flag = argv[*i];
	uint64_t v;

	if (strcmp(flag, "--stdout") == 0) {
		o->to_stdout = true;
		return 1;
	}
	if (strcmp(flag, "--sock") != 0 && strcmp(flag, "--hb-fd") != 0)
		return 0;
	if (*i + 1 >= argc)
		return -1;
	(*i)++;
	if (strcmp(flag, "--sock") == 0) {
		o->sock = argv[*i];
		return 1;
	}
	if (!daemon_parse_u64(argv[*i], &v) || v > INT_MAX)
		return -1;
	o->hb_fd = (int)v;
	return 1;
}

int bq_daemon_init(struct bq_daemon *d, const char *name, sm_source source,
		   const struct bq_opts *o)
{
	memset(d, 0, sizeof(*d));
	d->sig_fd = -1;
	d->sock_fd = -1;
	d->source = source;
	d->to_stdout = o->to_stdout;
	d->sock_path = o->sock;
	daemon_set_name(name);

	if (strlen(d->sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		bq_log(BQ_ERROR, "socket path too long: %s", d->sock_path);
		return BQ_EXIT_USAGE;
	}
	if (o->hb_fd >= 0 && daemon_hb_open(o->hb_fd) < 0) {
		bq_log(BQ_ERROR, "--hb-fd %d: %s", o->hb_fd, strerror(errno));
		return BQ_EXIT_USAGE;
	}
	/* Blocks SIGTERM/SIGINT (they arrive on sig_fd) and ignores SIGPIPE. */
	d->sig_fd = daemon_signalfd();
	if (d->sig_fd < 0) {
		bq_log(BQ_ERROR, "signalfd: %s", strerror(errno));
		return BQ_EXIT_FATAL;
	}
	d->next_hb_ns = bq_now_ns(); /* first heartbeat right away */
	d->next_connect_ns = d->next_hb_ns;
	d->connect_backoff_ns = BQ_CONNECT_MIN_NS;
	return BQ_EXIT_OK;
}

static void close_fd(int *fd, const char *what)
{
	if (*fd >= 0 && close(*fd) < 0)
		bq_log(BQ_WARN, "close %s: %s", what, strerror(errno));
	*fd = -1;
}

void bq_daemon_close(struct bq_daemon *d)
{
	close_fd(&d->sock_fd, "logicd socket");
	close_fd(&d->sig_fd, "signalfd");
}

static const char *type_name(uint8_t type)
{
	switch (type) {
	case SM_HELLO:        return "HELLO";
	case SM_DEPOSIT:      return "DEPOSIT";
	case SM_WEIGHT_DELTA: return "WEIGHT_DELTA";
	case SM_SENSOR_FAULT: return "SENSOR_FAULT";
	case SM_SENSOR_OK:    return "SENSOR_OK";
	}
	return "UNKNOWN";
}

void bq_emit(struct bq_daemon *d, sm_type type, int32_t value, int64_t mono_ns)
{
	sensor_msg m;

	sm_init(&m, type, ++d->seq, (uint64_t)mono_ns, value);
	sm_seal(&m);
	if (d->to_stdout) {
		if (printf("%-13s seq=%" PRIu32 " value=%" PRId32 " t=%" PRId64 ".%03" PRId64 "\n",
			   type_name(m.type), m.seq, value, mono_ns / NS_PER_S,
			   (mono_ns % NS_PER_S) / NS_PER_MS) < 0 ||
		    fflush(stdout) == EOF)
			bq_log(BQ_WARN, "stdout: %s", strerror(errno));
		return;
	}
	if (d->q_len == BQ_QUEUE_LEN) {
		/* logicd is gone or stalled: drop the oldest; logicd sees the seq gap. */
		d->q_head = (d->q_head + 1) % BQ_QUEUE_LEN;
		d->q_len--;
		d->dropped++;
		bq_log(BQ_WARN, "message queue full, dropped oldest (%" PRIu32 " so far)",
		       d->dropped);
	}
	d->queue[(d->q_head + d->q_len) % BQ_QUEUE_LEN] = m;
	d->q_len++;
}

void bq_set_healthy(struct bq_daemon *d, int64_t now_ns)
{
	if (d->healthy)
		return;
	d->healthy = true;
	bq_log(BQ_INFO, "sensor checked, sending SENSOR_OK");
	bq_emit(d, SM_SENSOR_OK, 0, now_ns);
}

static bool queued(const struct bq_daemon *d, sm_type type)
{
	for (unsigned int i = 0; i < d->q_len; i++)
		if (d->queue[(d->q_head + i) % BQ_QUEUE_LEN].type == type)
			return true;
	return false;
}

static void disconnect(struct bq_daemon *d, int64_t now_ns)
{
	close_fd(&d->sock_fd, "logicd socket");
	d->connect_backoff_ns = BQ_CONNECT_MIN_NS;
	d->next_connect_ns = now_ns + BQ_CONNECT_MIN_NS;
}

static void try_connect(struct bq_daemon *d, int64_t now_ns)
{
	struct sockaddr_un addr;
	sensor_msg hello;
	int fd;

	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		bq_log(BQ_ERROR, "socket: %s", strerror(errno));
		goto retry;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, d->sock_path, strlen(d->sock_path) + 1); /* length checked at init */
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		if (!d->connect_warned) {
			bq_log(BQ_INFO, "logicd not reachable at %s (%s); queueing readings",
			       d->sock_path, strerror(errno));
			d->connect_warned = true;
		}
		goto close_sock;
	}
	sm_init(&hello, SM_HELLO, 0, (uint64_t)now_ns, (int32_t)d->source);
	sm_seal(&hello);
	if (send(fd, &hello, sizeof(hello), MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(hello)) {
		bq_log(BQ_WARN, "HELLO to logicd: %s", strerror(errno));
		goto close_sock;
	}
	d->sock_fd = fd;
	d->connect_warned = false;
	d->connect_backoff_ns = BQ_CONNECT_MIN_NS;
	bq_log(BQ_INFO, "connected to logicd at %s", d->sock_path);
	/* logicd holds a new connection in doubt until the sensor vouches again. */
	if (d->healthy && !queued(d, SM_SENSOR_OK))
		bq_emit(d, SM_SENSOR_OK, 0, now_ns);
	return;
close_sock:
	close_fd(&fd, "logicd socket");
retry:
	d->next_connect_ns = now_ns + d->connect_backoff_ns;
	d->connect_backoff_ns *= 2;
	if (d->connect_backoff_ns > BQ_CONNECT_MAX_NS)
		d->connect_backoff_ns = BQ_CONNECT_MAX_NS;
}

static void flush(struct bq_daemon *d, int64_t now_ns)
{
	while (d->q_len > 0) {
		const sensor_msg *m = &d->queue[d->q_head];
		ssize_t n = send(d->sock_fd, m, sizeof(*m), MSG_DONTWAIT | MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return; /* logicd is busy; retry shortly */
		if (n != (ssize_t)sizeof(*m)) {
			/* The message stays queued and goes out after reconnecting. */
			bq_log(BQ_WARN, "lost connection to logicd: %s",
			       n < 0 ? strerror(errno) : "short send");
			disconnect(d, now_ns);
			return;
		}
		d->q_head = (d->q_head + 1) % BQ_QUEUE_LEN;
		d->q_len--;
	}
}

/*
 * logicd never writes to a sensor, so the socket only becomes readable when
 * logicd has closed it or died. Without this check a sensor with nothing to
 * send (no deposit, no weight change) never notices, and a restarted logicd
 * holds it in doubt indefinitely.
 */
static void check_peer(struct bq_daemon *d, int64_t now_ns)
{
	char buf[sizeof(sensor_msg)];

	for (;;) {
		ssize_t n = recv(d->sock_fd, buf, sizeof(buf), MSG_DONTWAIT);

		if (n > 0) {
			if (d->unexpected++ == 0)
				bq_log(BQ_WARN, "unexpected data from logicd: ignored");
			continue;
		}
		if (n == 0) {
			bq_log(BQ_WARN, "logicd closed the connection; reconnecting");
			disconnect(d, now_ns);
			return;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return; /* logicd is still there */
		bq_log(BQ_WARN, "lost connection to logicd: %s", strerror(errno));
		disconnect(d, now_ns);
		return;
	}
}

void bq_service(struct bq_daemon *d, int64_t now_ns)
{
	if (now_ns >= d->next_hb_ns) {
		daemon_heartbeat(); /* no-op without --hb-fd */
		d->next_hb_ns = now_ns + BQ_HEARTBEAT_NS;
		/* Once per heartbeat: no extra wakeups, a dead peer found within ~1 s. */
		if (!d->to_stdout && d->sock_fd >= 0)
			check_peer(d, now_ns);
	}
	if (d->to_stdout)
		return;
	if (d->sock_fd < 0 && now_ns >= d->next_connect_ns)
		try_connect(d, now_ns);
	if (d->sock_fd >= 0)
		flush(d, now_ns);
}

int64_t bq_deadline(const struct bq_daemon *d, int64_t now_ns)
{
	int64_t t = d->next_hb_ns;

	if (!d->to_stdout) {
		if (d->sock_fd < 0)
			t = bq_min_deadline(t, d->next_connect_ns);
		else if (d->q_len > 0)
			t = bq_min_deadline(t, now_ns + BQ_FLUSH_RETRY_NS);
	}
	return t;
}

int bq_stop_requested(struct bq_daemon *d)
{
	struct signalfd_siginfo si;
	ssize_t n = read(d->sig_fd, &si, sizeof(si));

	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		bq_log(BQ_ERROR, "signalfd: %s", strerror(errno));
		return -1;
	}
	if (n != (ssize_t)sizeof(si)) {
		bq_log(BQ_ERROR, "signalfd: short read");
		return -1;
	}
	bq_log(BQ_INFO, "%s, exiting", strsignal((int)si.ssi_signo));
	return 1;
}

int64_t bq_min_deadline(int64_t a, int64_t b)
{
	if (a < 0)
		return b;
	if (b < 0)
		return a;
	return a < b ? a : b;
}

int bq_poll_timeout(int64_t now_ns, int64_t deadline_ns)
{
	int64_t ms;

	if (deadline_ns < 0)
		return -1;
	if (deadline_ns <= now_ns)
		return 0;
	/* Round up, so we never wake just before the deadline and spin. */
	ms = (deadline_ns - now_ns + NS_PER_MS - 1) / NS_PER_MS;
	return ms > INT_MAX ? INT_MAX : (int)ms;
}
