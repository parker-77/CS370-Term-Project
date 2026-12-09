/*
 * The sensor side of the logicd protocol (src/sensors/sensord_common.c)
 * against a fake logicd socket. Every message pird/scaled put on the wire
 * must pass logicd's own check, sm_valid(), and follow the msg.h protocol:
 * HELLO first, readings with seq one higher each time, SENSOR_OK again after
 * a reconnect. Linux only (signalfd, SOCK_SEQPACKET).
 */
#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "check.h"
#include "../src/common/daemon.h"
#include "../src/ipc/msg.h"
#include "../src/sensors/sensord_common.h"

static char dir[PATH_MAX];
static char sock_path[PATH_MAX];

/* Accepts the sensor's connection on the fake logicd listener (waits up to 1 s). */
static int accept_sensor(int lfd)
{
	struct pollfd p = { .fd = lfd, .events = POLLIN };

	if (poll(&p, 1, 1000) != 1)
		return -1;
	return accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
}

/* One message, checked the way logicd checks it; false if none or invalid. */
static bool recv_valid(int fd, sensor_msg *m)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	if (poll(&p, 1, 1000) != 1)
		return false;
	return recv(fd, m, sizeof(*m), 0) == (ssize_t)sizeof(*m) && sm_valid(m);
}

static bool nothing_waiting(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return poll(&p, 1, 50) == 0;
}

static void start(struct bq_daemon *d, sm_source src)
{
	struct bq_opts o;

	bq_opts_init(&o);
	o.sock = sock_path;
	CHECK(bq_daemon_init(d, "test_sensord", src, &o) == BQ_EXIT_OK);
}

static void test_hello_readings_and_ok(void)
{
	struct bq_daemon d;
	sensor_msg m;
	int64_t now;
	int lfd = daemon_listen(sock_path, 4), cfd;

	CHECK(lfd >= 0);
	start(&d, SM_SRC_PIRD);
	now = bq_now_ns(); /* after init, like the daemons: the first connect is due now */
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(cfd >= 0);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO && m.value == SM_SRC_PIRD && m.seq == 0);

	bq_set_healthy(&d, now);
	bq_emit(&d, SM_DEPOSIT, 0, now);
	bq_set_healthy(&d, now); /* only the first one counts */
	bq_service(&d, now);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_OK && m.seq == 1);
	CHECK(recv_valid(cfd, &m) && m.type == SM_DEPOSIT && m.seq == 2 &&
	      m.mono_ns == (uint64_t)now);
	CHECK(nothing_waiting(cfd));

	bq_emit(&d, SM_SENSOR_FAULT, BQ_FAULT_PIR_STUCK, now);
	bq_service(&d, now);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_FAULT &&
	      m.value == BQ_FAULT_PIR_STUCK && m.seq == 3);

	bq_daemon_close(&d);
	CHECK(close(cfd) == 0 && close(lfd) == 0);
}

/* logicd restarts: the reading is kept, then HELLO, the reading, SENSOR_OK. */
static void test_reconnect_resends(void)
{
	struct bq_daemon d;
	sensor_msg m;
	int64_t now;
	int lfd = daemon_listen(sock_path, 4), cfd;

	CHECK(lfd >= 0);
	start(&d, SM_SRC_SCALED);
	now = bq_now_ns();
	bq_set_healthy(&d, now);
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO && m.value == SM_SRC_SCALED);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_OK && m.seq == 1);
	CHECK(nothing_waiting(cfd)); /* healthy before connecting: still one SENSOR_OK */

	CHECK(close(cfd) == 0); /* logicd goes away */
	bq_emit(&d, SM_WEIGHT_DELTA, -450, now);
	bq_service(&d, now);
	CHECK(d.sock_fd < 0);
	CHECK(d.q_len == 1);

	now += 2 * NS_PER_S; /* past the reconnect backoff */
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(cfd >= 0);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO && m.seq == 0);
	CHECK(recv_valid(cfd, &m) && m.type == SM_WEIGHT_DELTA && m.value == -450 && m.seq == 2);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_OK && m.seq == 3);
	CHECK(nothing_waiting(cfd));

	bq_daemon_close(&d);
	CHECK(close(cfd) == 0 && close(lfd) == 0);
}

/*
 * logicd restarts while the sensor has nothing to send (no deposit, no weight
 * change): the sensor notices within a heartbeat, reconnects and vouches again,
 * without waiting for a reading. A live logicd is left alone.
 */
static void test_peer_close_reconnects_without_readings(void)
{
	struct bq_daemon d;
	sensor_msg m;
	int64_t now;
	int lfd = daemon_listen(sock_path, 4), cfd;

	CHECK(lfd >= 0);
	start(&d, SM_SRC_PIRD);
	now = bq_now_ns();
	bq_set_healthy(&d, now);
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO && m.value == SM_SRC_PIRD);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_OK && m.seq == 1);

	now += NS_PER_S + 1; /* a heartbeat later, logicd still there: stay connected */
	bq_service(&d, now);
	CHECK(d.sock_fd >= 0);
	CHECK(nothing_waiting(cfd));

	CHECK(close(cfd) == 0); /* logicd killed; the sensor has nothing queued */
	now += NS_PER_S + 1;
	bq_service(&d, now);
	CHECK(d.sock_fd < 0); /* noticed with nothing to send */
	CHECK(d.q_len == 0);

	now += 2 * NS_PER_S; /* past the reconnect backoff */
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(cfd >= 0);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO && m.seq == 0);
	CHECK(recv_valid(cfd, &m) && m.type == SM_SENSOR_OK && m.seq == 2);
	CHECK(nothing_waiting(cfd));
	CHECK(d.unexpected == 0);

	bq_daemon_close(&d);
	CHECK(close(cfd) == 0 && close(lfd) == 0);
}

/* A long logicd outage drops the oldest readings; logicd sees the seq gap. */
static void test_queue_overflow_shows_as_gap(void)
{
	struct bq_daemon d;
	sensor_msg m;
	int64_t now;
	uint32_t expect;
	int lfd, cfd;

	CHECK(unlink(sock_path) == 0 || errno == ENOENT);
	start(&d, SM_SRC_PIRD);
	now = bq_now_ns();
	bq_service(&d, now); /* nobody listening */
	for (int i = 0; i < BQ_QUEUE_LEN + 6; i++)
		bq_emit(&d, SM_DEPOSIT, 0, now);
	CHECK(d.q_len == BQ_QUEUE_LEN);
	CHECK(d.dropped == 6);

	lfd = daemon_listen(sock_path, 4);
	CHECK(lfd >= 0);
	now += 31 * NS_PER_S; /* past the longest backoff */
	bq_service(&d, now);
	cfd = accept_sensor(lfd);
	CHECK(recv_valid(cfd, &m) && m.type == SM_HELLO);
	for (expect = 7; expect <= BQ_QUEUE_LEN + 6; expect++) {
		/* logicd reads 16 per wake; the socket buffer may need a second flush */
		if (!recv_valid(cfd, &m)) {
			bq_service(&d, now);
			if (!recv_valid(cfd, &m))
				break;
		}
		CHECK(m.type == SM_DEPOSIT && m.seq == expect);
	}
	CHECK(expect == BQ_QUEUE_LEN + 7);

	bq_daemon_close(&d);
	CHECK(close(cfd) == 0 && close(lfd) == 0);
}

static void test_shared_flags(void)
{
	struct bq_opts o;
	char *ok[] = { "pird", "--sock", "/run/x.sock", "--hb-fd", "7", "--stdout" };
	char *bad[] = { "pird", "--hb-fd", "seven" };
	char *missing[] = { "pird", "--sock" };
	int i;

	bq_opts_init(&o);
	for (i = 1; i < 6; i++)
		CHECK(bq_parse_flag(&o, 6, ok, &i) == 1);
	CHECK(strcmp(o.sock, "/run/x.sock") == 0 && o.hb_fd == 7 && o.to_stdout);
	i = 1;
	CHECK(bq_parse_flag(&o, 3, bad, &i) == -1);
	i = 1;
	CHECK(bq_parse_flag(&o, 2, missing, &i) == -1);
	i = 0;
	CHECK(bq_parse_flag(&o, 2, missing, &i) == 0); /* "pird": not a shared flag */
}

int main(void)
{
	const char *base = getenv("TMPDIR");

	if (!base || !*base)
		base = "/tmp";
	if (snprintf(dir, sizeof(dir), "%s/bq-sensord-test-XXXXXX", base) >= (int)sizeof(dir) ||
	    !mkdtemp(dir) ||
	    snprintf(sock_path, sizeof(sock_path), "%s/logicd.sock", dir) >= (int)sizeof(sock_path)) {
		perror("temp dir");
		return 1;
	}

	RUN(test_hello_readings_and_ok);
	RUN(test_reconnect_resends);
	RUN(test_peer_close_reconnects_without_readings);
	RUN(test_queue_overflow_shows_as_gap);
	RUN(test_shared_flags);

	if ((unlink(sock_path) < 0 && errno != ENOENT) || rmdir(dir) < 0)
		perror("cleanup");
	if (check_failures) {
		fprintf(stderr, "sensord: %d check(s) failed\n", check_failures);
		return 1;
	}
	printf("sensord: all tests passed\n");
	return 0;
}
