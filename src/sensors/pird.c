/*
 * pird: PIR sensor daemon. Watches the PIR inside the deposit box and sends
 * logicd one SM_DEPOSIT per debounced activation (src/ipc/msg.h).
 *
 * bouquetd starts it as: pird --sock <rundir>/logicd.sock --hb-fd N
 *
 * SM_SENSOR_OK goes out once the line is requested and idle. A line that
 * stays active far past the PIR's hold time is a sensor fault, never theft:
 * pird sends SM_SENSOR_FAULT and exits BQ_EXIT_FAULT so bouquetd restarts it.
 *
 * --poll[=MS] reads the line on a timer instead of waiting for edge
 * interrupts. It exists only to compare idle CPU and wakeups/s against the
 * interrupt-driven build (evaluation #4); never deploy it.
 */
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drv/gpio_line.h"
#include "pins.h"
#include "pir_logic.h"
#include "sensor_config.h"
#include "sensord_common.h"

#define PIR_MAX_EDGES 16

static void usage(FILE *f)
{
	fprintf(f, "usage: pird [--sock PATH] [--hb-fd N] [--stdout] [--poll[=MS]]\n"
		   "  --sock PATH  logicd's socket (default %s)\n"
		   "  --hb-fd N    heartbeat pipe from bouquetd\n"
		   "  --stdout     print messages instead of sending them to logicd\n"
		   "  --poll[=MS]  sample the line every MS ms (default %d) instead of\n"
		   "               using edge interrupts; for evaluation #4 only\n",
		LOGICD_DEFAULT_SOCK, PIR_POLL_DEFAULT_MS);
}

static int parse_ms(const char *s, int64_t *ns)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < 1 || v > 1000)
		return -1;
	*ns = v * NS_PER_MS;
	return 0;
}

/* Turns a pir_logic result into a message. Returns BQ_EXIT_FAULT if pird must exit. */
static int handle(struct bq_daemon *d, const struct pir_state *st,
		  enum pir_result r, int64_t now_ns)
{
	switch (r) {
	case PIR_NONE:
		break;
	case PIR_DEPOSIT:
		bq_log(BQ_INFO, "deposit #%" PRIu32 " (%" PRIu32 " edge%s)",
		       st->deposits, st->change_edges,
		       st->change_edges == 1 ? "" : "s");
		/* Sent at activation, before the PIR's hold time ends: no duration yet. */
		bq_emit(d, SM_DEPOSIT, 0, st->level_ns);
		break;
	case PIR_STUCK: {
		int64_t ms = (now_ns - st->level_ns) / NS_PER_MS;

		bq_log(BQ_WARN, "PIR active for %" PRId64 " ms -> SENSOR_FAULT, exiting", ms);
		bq_emit(d, SM_SENSOR_FAULT, BQ_FAULT_PIR_STUCK, now_ns);
		return BQ_EXIT_FAULT;
	}
	}
	return BQ_EXIT_OK;
}

int main(int argc, char **argv)
{
	static const struct pir_config cfg = {
		.debounce_ns = PIR_DEBOUNCE_MS * NS_PER_MS,
		.stuck_ns = PIR_STUCK_MS * NS_PER_MS,
	};
	struct bq_opts opts;
	struct bq_daemon d;
	struct pir_state st;
	struct gpio_in *pir = NULL;
	uint64_t lost_logged = 0;
	int64_t poll_ns = 0, next_sample_ns = 0; /* poll_ns 0 = edge interrupts */
	int level, rc;

	bq_opts_init(&opts);
	for (int i = 1; i < argc; i++) {
		int got = bq_parse_flag(&opts, argc, argv, &i);

		if (got > 0)
			continue;
		if (got == 0 && strcmp(argv[i], "--help") == 0) {
			usage(stdout);
			return BQ_EXIT_OK;
		}
		if (got == 0 && strcmp(argv[i], "--poll") == 0)
			poll_ns = PIR_POLL_DEFAULT_MS * NS_PER_MS;
		else if (got < 0 || strncmp(argv[i], "--poll=", 7) != 0 ||
			 parse_ms(argv[i] + 7, &poll_ns) < 0) {
			usage(stderr);
			return BQ_EXIT_USAGE;
		}
	}

	rc = bq_daemon_init(&d, "pird", SM_SRC_PIRD, &opts);
	if (rc != BQ_EXIT_OK)
		goto out;

	/* Pull toward the active level: an unplugged PIR then reads as a
	 * stuck line and faults, instead of looking idle forever. */
	pir = gpio_in_open(PINS_GPIOCHIP, PINS_PIR_LINE, PINS_PIR_ACTIVE_LOW,
			   PINS_PIR_ACTIVE_LOW ? GPIO_BIAS_PULL_DOWN : GPIO_BIAS_PULL_UP,
			   poll_ns ? GPIO_EDGES_NONE : GPIO_EDGES_BOTH, "pird");
	if (!pir) {
		bq_log(BQ_ERROR, "open %s line %u: %s", PINS_GPIOCHIP,
		       PINS_PIR_LINE, strerror(errno));
		rc = BQ_EXIT_HW;
		goto out;
	}
	level = gpio_in_get(pir);
	if (level < 0) {
		bq_log(BQ_ERROR, "read PIR line: %s", strerror(errno));
		rc = BQ_EXIT_HW;
		goto out;
	}
	pir_init(&st, &cfg, level == 1, bq_now_ns());
	if (poll_ns)
		bq_log(BQ_WARN, "polling every %" PRId64 " ms (evaluation build, not for deployment)",
		       poll_ns / NS_PER_MS);
	bq_log(BQ_INFO, "up: %s line %u, PIR %s", PINS_GPIOCHIP, PINS_PIR_LINE,
	       level ? "active" : "idle");

	for (;;) {
		struct gpio_edge ev[PIR_MAX_EDGES];
		struct pollfd pfd[2] = {
			{ .fd = d.sig_fd, .events = POLLIN },
			/* poll() skips negative fds: no edge events when polling. */
			{ .fd = poll_ns ? -1 : gpio_in_fd(pir), .events = POLLIN },
		};
		int64_t now = bq_now_ns();
		int64_t deadline = bq_min_deadline(pir_deadline(&st),
						   bq_deadline(&d, now));

		if (poll_ns)
			deadline = bq_min_deadline(deadline, next_sample_ns);
		if (poll(pfd, 2, bq_poll_timeout(now, deadline)) < 0) {
			if (errno == EINTR)
				continue;
			bq_log(BQ_ERROR, "poll: %s", strerror(errno));
			rc = BQ_EXIT_FATAL;
			goto out;
		}
		if (pfd[0].revents & POLLIN) {
			int stop = bq_stop_requested(&d);

			if (stop != 0) {
				rc = stop > 0 ? BQ_EXIT_OK : BQ_EXIT_FATAL;
				goto out;
			}
		}
		if (pfd[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			bq_log(BQ_ERROR, "PIR line fd error (revents 0x%x)",
			       (unsigned int)pfd[1].revents);
			rc = BQ_EXIT_HW;
			goto out;
		}
		if (pfd[1].revents & POLLIN) {
			int n = gpio_in_read_edges(pir, ev, PIR_MAX_EDGES);

			if (n < 0) {
				bq_log(BQ_ERROR, "read PIR edges: %s", strerror(errno));
				rc = BQ_EXIT_HW;
				goto out;
			}
			for (int i = 0; i < n && rc == BQ_EXIT_OK; i++)
				rc = handle(&d, &st, pir_edge(&st, ev[i].active, ev[i].ts_ns),
					    ev[i].ts_ns);
			if (gpio_in_lost(pir) != lost_logged) {
				lost_logged = gpio_in_lost(pir);
				bq_log(BQ_WARN, "kernel dropped PIR edges (%" PRIu64 " so far)",
				       lost_logged);
			}
		}
		now = bq_now_ns();
		if (poll_ns && now >= next_sample_ns) {
			/* Polling build: a level change seen on the timer stands in for an edge. */
			level = gpio_in_get(pir);
			if (level < 0) {
				bq_log(BQ_ERROR, "read PIR line: %s", strerror(errno));
				rc = BQ_EXIT_HW;
				goto out;
			}
			if (rc == BQ_EXIT_OK && (level == 1) != st.raw)
				rc = handle(&d, &st, pir_edge(&st, level == 1, now), now);
			next_sample_ns = now + poll_ns;
		}
		if (rc == BQ_EXIT_OK)
			rc = handle(&d, &st, pir_tick(&st, now), now);
		/* Checked itself: line requested and idle (msg.h protocol, step 2). */
		if (rc == BQ_EXIT_OK && !st.level)
			bq_set_healthy(&d, now);
		/* Runs even after a fault, so SM_SENSOR_FAULT gets a chance to reach logicd. */
		bq_service(&d, now);
		if (rc != BQ_EXIT_OK)
			goto out;
	}
out:
	gpio_in_close(pir);
	bq_daemon_close(&d);
	return rc;
}
