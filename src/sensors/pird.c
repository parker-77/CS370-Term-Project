/*
 * pird: PIR sensor daemon. Watches the PIR inside the deposit box and sends
 * logicd one SM_DEPOSIT per debounced activation (src/ipc/msg.h).
 *
 *   pird [--sock PATH] [--hb-fd N] [--stdout] [--poll[=MS]] [--state-dir DIR]
 *   pird --calibrate [--quiet SECONDS] [--state-dir DIR]
 *
 * bouquetd starts it as: pird --sock <rundir>/logicd.sock --hb-fd N
 *
 * SM_SENSOR_OK goes out once the line is requested and idle. A line that
 * stays active far past the PIR's hold time is a sensor fault, never theft:
 * pird sends SM_SENSOR_FAULT and exits BQ_EXIT_FAULT so bouquetd restarts it.
 *
 * --calibrate watches the slot with nobody there, then times a few test drops,
 * and saves pir_calibration.bin: the stuck-line limit, set from the PIR's
 * measured hold time. Without that file (or with a bad one) pird uses
 * PIR_STUCK_MS, so a missing calibration never stops deposits being seen.
 *
 * --poll[=MS] reads the line on a timer instead of waiting for edge
 * interrupts. It exists only to compare idle CPU and wakeups/s against the
 * interrupt-driven build (evaluation #4); never deploy it.
 */
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../drv/gpio_line.h"
#include "pins.h"
#include "pir_logic.h"
#include "sensor_config.h"
#include "sensord_common.h"
#include "state_file.h"

#define PIR_MAX_EDGES 16

#define CAL_FILE    "pir_calibration.bin"
#define CAL_MAGIC   0x4C414350u /* "PCAL" */
#define CAL_VERSION 1

#define QUIET_DEFAULT_S 30
#define QUIET_MIN_S     5
#define QUIET_MAX_S     600

static void usage(FILE *f)
{
	fprintf(f, "usage: pird [--sock PATH] [--hb-fd N] [--stdout] [--poll[=MS]] [--state-dir DIR]\n"
		   "       pird --calibrate [--quiet SECONDS] [--state-dir DIR]\n"
		   "  --sock PATH      logicd's socket (default %s)\n"
		   "  --hb-fd N        heartbeat pipe from bouquetd\n"
		   "  --stdout         print messages instead of sending them to logicd\n"
		   "  --poll[=MS]      sample the line every MS ms (default %d) instead of\n"
		   "                   using edge interrupts; for evaluation #4 only\n"
		   "  --state-dir DIR  where %s lives (default %s)\n"
		   "  --calibrate      watch the slot with nobody there, then time a few test\n"
		   "                   drops, and save %s (the stuck-line limit)\n"
		   "  --quiet SECONDS  length of the watch with nobody there (default %d)\n",
		LOGICD_DEFAULT_SOCK, PIR_POLL_DEFAULT_MS, CAL_FILE, PIRD_STATE_DIR,
		CAL_FILE, QUIET_DEFAULT_S);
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

static int parse_seconds(const char *s, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < QUIET_MIN_S || v > QUIET_MAX_S)
		return -1;
	*out = (int)v;
	return 0;
}

/* A missing or bad calibration only costs the tuned stuck limit: defaults stay. */
static void load_calibration(const char *path, struct pir_config *cfg)
{
	struct pir_calibration cal;
	const char *why;

	switch (state_file_read(path, CAL_MAGIC, CAL_VERSION, &cal, sizeof(cal))) {
	case STATE_OK:
		break;
	case STATE_MISSING:
		bq_log(BQ_INFO, "no %s: stuck after %d ms (pird --calibrate tunes it)",
		       path, PIR_STUCK_MS);
		return;
	case STATE_CORRUPT:
		bq_log(BQ_WARN, "%s is damaged (size, header or CRC): using defaults, recalibrate",
		       path);
		return;
	case STATE_ERROR:
		bq_log(BQ_WARN, "read %s: %s; using defaults", path, strerror(errno));
		return;
	}
	why = pir_cal_check(&cal);
	if (why) {
		bq_log(BQ_WARN, "%s: %s: using defaults, recalibrate", path, why);
		return;
	}
	cfg->stuck_ns = (int64_t)cal.stuck_ms * NS_PER_MS;
	bq_log(BQ_INFO, "calibrated: PIR holds %" PRId32 "-%" PRId32 " ms, stuck after %" PRId32 " ms",
	       cal.hold_min_ms, cal.hold_max_ms, cal.stuck_ms);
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

/* ---- --calibrate ---- */

/* One phase of the calibration: activations seen and the holds that finished. */
struct cal_watch {
	struct pir_state st;
	bool verbose;          /* print each drop as it happens */
	int64_t active_ns;     /* start of the current activation, -1 if it began before the watch */
	uint32_t activations;
	uint32_t holds;
	int64_t hold_min_ns;
	int64_t hold_max_ns;
};

enum watch_end { WATCH_TIME, WATCH_ENTER, WATCH_IDLE, WATCH_STOP, WATCH_ERROR };

static void watch_begin(struct cal_watch *w, bool verbose)
{
	w->verbose = verbose;
	w->active_ns = -1;
	w->activations = 0;
	w->holds = 0;
	w->hold_min_ns = 0;
	w->hold_max_ns = 0;
}

/* Feeds one pir_logic step and records activation starts and completed holds. */
static void watch_step(struct cal_watch *w, bool was_active, enum pir_result r)
{
	if (r == PIR_DEPOSIT) {
		w->activations++;
		w->active_ns = w->st.level_ns;
		if (w->verbose) {
			printf("   drop %" PRIu32 " seen\n", w->activations);
			fflush(stdout);
		}
	}
	if (was_active && !w->st.level && w->active_ns >= 0) {
		int64_t hold = w->st.level_ns - w->active_ns;

		if (w->holds == 0 || hold < w->hold_min_ns)
			w->hold_min_ns = hold;
		if (w->holds == 0 || hold > w->hold_max_ns)
			w->hold_max_ns = hold;
		w->holds++;
		w->active_ns = -1;
		if (w->verbose) {
			printf("   held %" PRId64 " ms\n", hold / NS_PER_MS);
			fflush(stdout);
		}
	}
}

/*
 * Watches the PIR until until_ns (-1: no limit), or Enter on stdin (enter), or
 * the line settling idle (until_idle). Ctrl-C arrives on the signalfd: WATCH_STOP.
 */
static enum watch_end watch(struct bq_daemon *d, struct gpio_in *pir, struct cal_watch *w,
			    int64_t until_ns, bool enter, bool until_idle, int *rc)
{
	for (;;) {
		struct gpio_edge ev[PIR_MAX_EDGES];
		struct pollfd pfd[3] = {
			{ .fd = d->sig_fd, .events = POLLIN },
			{ .fd = gpio_in_fd(pir), .events = POLLIN },
			{ .fd = enter ? STDIN_FILENO : -1, .events = POLLIN },
		};
		int64_t now = bq_now_ns();
		bool was;

		if (until_idle && !w->st.level && w->st.raw == w->st.level)
			return WATCH_IDLE;
		if (until_ns >= 0 && now >= until_ns)
			return WATCH_TIME;
		if (poll(pfd, 3, bq_poll_timeout(now, bq_min_deadline(pir_deadline(&w->st), until_ns))) < 0) {
			if (errno == EINTR)
				continue;
			bq_log(BQ_ERROR, "poll: %s", strerror(errno));
			*rc = BQ_EXIT_FATAL;
			return WATCH_ERROR;
		}
		if ((pfd[0].revents & POLLIN) && bq_stop_requested(d) != 0)
			return WATCH_STOP;
		if (pfd[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			bq_log(BQ_ERROR, "PIR line fd error (revents 0x%x)", (unsigned int)pfd[1].revents);
			*rc = BQ_EXIT_HW;
			return WATCH_ERROR;
		}
		if (pfd[1].revents & POLLIN) {
			int n = gpio_in_read_edges(pir, ev, PIR_MAX_EDGES);

			if (n < 0) {
				bq_log(BQ_ERROR, "read PIR edges: %s", strerror(errno));
				*rc = BQ_EXIT_HW;
				return WATCH_ERROR;
			}
			for (int i = 0; i < n; i++) {
				was = w->st.level;
				watch_step(w, was, pir_edge(&w->st, ev[i].active, ev[i].ts_ns));
			}
		}
		was = w->st.level;
		watch_step(w, was, pir_tick(&w->st, bq_now_ns()));
		if (pfd[2].revents & (POLLIN | POLLHUP | POLLERR)) {
			char buf[256];
			ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));

			if (n < 0 && errno != EINTR) {
				bq_log(BQ_ERROR, "stdin: %s", strerror(errno));
				*rc = BQ_EXIT_FATAL;
				return WATCH_ERROR;
			}
			if (n == 0) {
				bq_log(BQ_ERROR, "stdin closed");
				*rc = BQ_EXIT_USAGE;
				return WATCH_ERROR;
			}
			if (n > 0 && memchr(buf, '\n', (size_t)n))
				return WATCH_ENTER;
		}
	}
}

static int run_calibrate(struct bq_daemon *d, struct gpio_in *pir, int quiet_s,
			 const char *cal_path)
{
	/* No stuck fault while calibrating: a long hold is what we measure. */
	const struct pir_config cfg = {
		.debounce_ns = PIR_DEBOUNCE_MS * NS_PER_MS,
		.stuck_ns = (int64_t)PIR_CAL_STUCK_MAX_MS * NS_PER_MS,
	};
	struct pir_cal_measure m = { 0 };
	struct pir_calibration cal;
	struct cal_watch w;
	const char *why;
	int level, rc = BQ_EXIT_OK;
	int64_t now;

	level = gpio_in_get(pir);
	if (level < 0) {
		bq_log(BQ_ERROR, "read PIR line: %s", strerror(errno));
		return BQ_EXIT_HW;
	}
	pir_init(&w.st, &cfg, level == 1, bq_now_ns());
	printf("Calibrating the PIR on %s line %u. Ctrl-C aborts.\n", PINS_GPIOCHIP, PINS_PIR_LINE);

	/* 1. Let a hold from the person setting up run out, then watch the empty slot. */
	printf("1) Step away from the box and keep the slot clear for %d s.\n", quiet_s);
	fflush(stdout);
	watch_begin(&w, false);
	now = bq_now_ns();
	switch (watch(d, pir, &w, now + (int64_t)(PIR_CAL_MAX_HOLD_MS + 1000) * NS_PER_MS,
		      false, true, &rc)) {
	case WATCH_STOP:
		rc = BQ_EXIT_FATAL;
		goto abort;
	case WATCH_ERROR:
		goto abort;
	default:
		break;
	}
	watch_begin(&w, false);
	m.quiet_stuck = w.st.level;
	if (!m.quiet_stuck) {
		switch (watch(d, pir, &w, bq_now_ns() + (int64_t)quiet_s * NS_PER_S, false, false, &rc)) {
		case WATCH_STOP:
			rc = BQ_EXIT_FATAL;
			goto abort;
		case WATCH_ERROR:
			goto abort;
		default:
			break;
		}
		m.quiet_triggers = w.activations;
		m.quiet_stuck = w.activations == 0 && w.st.level;
	}
	printf("   %" PRIu32 " activation%s with nobody there%s\n", m.quiet_triggers,
	       m.quiet_triggers == 1 ? "" : "s", m.quiet_stuck ? " (line stuck active)" : "");

	/* 2. Time real drops. */
	if (m.quiet_triggers == 0 && !m.quiet_stuck) {
		printf("2) Drop a test bill through the slot at least %d times, a few seconds\n"
		       "   apart, then press Enter.\n", PIR_CAL_MIN_DROPS);
		fflush(stdout);
		watch_begin(&w, true);
		switch (watch(d, pir, &w, -1, true, false, &rc)) {
		case WATCH_STOP:
			rc = BQ_EXIT_FATAL;
			goto abort;
		case WATCH_ERROR:
			goto abort;
		default:
			break;
		}
		/* The last drop may still be holding: wait for it to end. */
		if (w.st.level && w.active_ns >= 0) {
			printf("   waiting for the last drop to end...\n");
			fflush(stdout);
			switch (watch(d, pir, &w, bq_now_ns() + (int64_t)(PIR_CAL_MAX_HOLD_MS + 1000) * NS_PER_MS,
				      false, true, &rc)) {
			case WATCH_STOP:
				rc = BQ_EXIT_FATAL;
				goto abort;
			case WATCH_ERROR:
				goto abort;
			default:
				break;
			}
		}
		m.drops = w.holds;
		m.hold_min_ns = w.hold_min_ns;
		m.hold_max_ns = w.hold_max_ns;
		printf("   %" PRIu32 " drop%s timed", m.drops, m.drops == 1 ? "" : "s");
		if (m.drops)
			printf(": held %" PRId64 "-%" PRId64 " ms", m.hold_min_ns / NS_PER_MS,
			       m.hold_max_ns / NS_PER_MS);
		printf("\n");
	}

	why = pir_cal_compute(&m, cfg.debounce_ns, PIR_STUCK_MS, &cal);
	if (why) {
		bq_log(BQ_ERROR, "calibration rejected: %s", why);
		rc = BQ_EXIT_USAGE;
		goto abort;
	}
	if (state_file_write(cal_path, CAL_MAGIC, CAL_VERSION, &cal, sizeof(cal)) < 0) {
		bq_log(BQ_ERROR, "save %s: %s", cal_path, strerror(errno));
		rc = BQ_EXIT_FATAL;
		goto abort;
	}
	printf("Saved %s: PIR holds %" PRId32 "-%" PRId32 " ms over %" PRIu32
	       " drops; stuck after %" PRId32 " ms.\n",
	       cal_path, cal.hold_min_ms, cal.hold_max_ms, cal.drops, cal.stuck_ms);
	return BQ_EXIT_OK;
abort:
	printf("\nCalibration not saved.\n");
	return rc;
}

int main(int argc, char **argv)
{
	struct pir_config cfg = {
		.debounce_ns = PIR_DEBOUNCE_MS * NS_PER_MS,
		.stuck_ns = PIR_STUCK_MS * NS_PER_MS,
	};
	struct bq_opts opts;
	struct bq_daemon d;
	struct pir_state st;
	struct gpio_in *pir = NULL;
	const char *state_dir = PIRD_STATE_DIR;
	char cal_path[PATH_MAX];
	uint64_t lost_logged = 0;
	int64_t poll_ns = 0, next_sample_ns = 0; /* poll_ns 0 = edge interrupts */
	bool calibrate = false;
	int quiet_s = QUIET_DEFAULT_S, have_quiet = 0;
	int level, rc;

	bq_opts_init(&opts);
	for (int i = 1; i < argc; i++) {
		int got = bq_parse_flag(&opts, argc, argv, &i);

		if (got > 0)
			continue;
		if (got < 0)
			goto bad_usage;
		if (strcmp(argv[i], "--help") == 0) {
			usage(stdout);
			return BQ_EXIT_OK;
		} else if (strcmp(argv[i], "--poll") == 0) {
			poll_ns = PIR_POLL_DEFAULT_MS * NS_PER_MS;
		} else if (strncmp(argv[i], "--poll=", 7) == 0) {
			if (parse_ms(argv[i] + 7, &poll_ns) < 0)
				goto bad_usage;
		} else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
			state_dir = argv[++i];
		} else if (strcmp(argv[i], "--calibrate") == 0) {
			calibrate = true;
		} else if (strcmp(argv[i], "--quiet") == 0 && i + 1 < argc &&
			   parse_seconds(argv[i + 1], &quiet_s) == 0) {
			have_quiet = 1;
			i++;
		} else {
			goto bad_usage;
		}
	}
	/* --quiet only shapes a calibration; polling is never calibrated. */
	if ((have_quiet && !calibrate) || (calibrate && poll_ns))
		goto bad_usage;
	if (calibrate)
		opts.to_stdout = true;

	rc = bq_daemon_init(&d, "pird", SM_SRC_PIRD, &opts);
	if (rc != BQ_EXIT_OK)
		goto out;
	if (snprintf(cal_path, sizeof(cal_path), "%s/%s", state_dir, CAL_FILE) >= (int)sizeof(cal_path)) {
		bq_log(BQ_ERROR, "--state-dir path too long");
		rc = BQ_EXIT_USAGE;
		goto out;
	}
	if (!calibrate)
		load_calibration(cal_path, &cfg);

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
	if (calibrate) {
		rc = run_calibrate(&d, pir, quiet_s, cal_path);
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
bad_usage:
	usage(stderr);
	return BQ_EXIT_USAGE;
}
