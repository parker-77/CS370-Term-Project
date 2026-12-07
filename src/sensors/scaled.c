/*
 * scaled: load-cell daemon. Reads the HX711 under the produce shelf and
 * sends logicd an SM_WEIGHT_DELTA once a change has held steady
 * (src/ipc/msg.h).
 *
 *   scaled [--sock PATH] [--hb-fd N] [--stdout] [--state-dir DIR]
 *   scaled --raw [--state-dir DIR]          print raw readings (hardware evidence)
 *   scaled --calibrate REFERENCE_G BOUQUET_G [--state-dir DIR]
 *   scaled --tare [--force] [--state-dir DIR]  re-zero the empty shelf, keep the gain
 *
 * bouquetd starts it as: scaled --sock <rundir>/logicd.sock --hb-fd N
 *
 * SM_SENSOR_OK goes out at the first steady weight. No valid sample for
 * SCALE_NO_DATA_MS (unplugged or dead HX711) is a sensor fault, never theft:
 * scaled sends SM_SENSOR_FAULT and exits BQ_EXIT_FAULT so bouquetd restarts
 * it. The last steady weight is saved, so after a restart the change while
 * scaled was down is logged. Transients, drift and that offline change are
 * logged here only: msg.h has no message type for them.
 *
 * Files in the state dir (default SCALED_STATE_DIR):
 *   calibration.bin     tare, grams per count, bouquet weight
 *   scale_baseline.bin  last steady shelf weight
 */
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../drv/hx711.h"
#include "pins.h"
#include "scale_logic.h"
#include "sensor_config.h"
#include "sensord_common.h"
#include "state_file.h"

#define CAL_FILE     "calibration.bin"
#define CAL_MAGIC    0x4C414342u /* "BCAL" */
#define CAL_VERSION  1
#define BASE_FILE    "scale_baseline.bin"
#define BASE_MAGIC   0x45534142u /* "BASE" */
#define BASE_VERSION 1

#define DISCARD_LOG_NS (60 * NS_PER_S)

/* Saved shelf weight, tied to the calibration it was measured with. */
struct saved_baseline {
	int32_t baseline_g;
	uint32_t cal_crc;
};

enum mode { MODE_RUN, MODE_RAW, MODE_CALIBRATE, MODE_TARE };

enum wait_result {
	WAIT_READY, /* a conversion is waiting on DOUT */
	WAIT_IDLE,  /* timeout or an unrelated wakeup */
	WAIT_STOP,  /* SIGTERM/SIGINT */
	WAIT_ERROR, /* logged; *rc holds the exit code */
};

static void usage(FILE *f)
{
	fprintf(f,
		"usage: scaled [--sock PATH] [--hb-fd N] [--stdout] [--state-dir DIR]\n"
		"       scaled --raw [--state-dir DIR]\n"
		"       scaled --calibrate REFERENCE_G BOUQUET_G [--state-dir DIR]\n"
		"       scaled --tare [--force] [--state-dir DIR]\n"
		"  --sock PATH      logicd's socket (default %s)\n"
		"  --hb-fd N        heartbeat pipe from bouquetd\n"
		"  --stdout         print messages instead of sending them to logicd\n"
		"  --state-dir DIR  calibration and saved baseline (default %s)\n"
		"  --raw            print raw HX711 readings and clock timing until Ctrl-C\n"
		"  --calibrate      weigh the empty shelf, then a REFERENCE_G mass, and save\n"
		"                   calibration.bin (BOUQUET_G = one typical bouquet)\n"
		"  --tare           weigh the empty shelf and save it as the new zero, keeping\n"
		"                   the calibrated gain; refused if the shelf reads half a\n"
		"                   bouquet or more away from the old zero, unless --force\n",
		LOGICD_DEFAULT_SOCK, SCALED_STATE_DIR);
}

static int parse_grams(const char *s, int32_t *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v <= 0 || v > 1000000)
		return -1;
	*out = (int32_t)v;
	return 0;
}

/* Short, predictable PD_SCK pulses; without permission we run anyway. */
static void try_realtime(void)
{
	struct sched_param sp = { .sched_priority = SCALED_RT_PRIORITY };

#ifndef __SANITIZE_ADDRESS__
	/* Skipped under ASan: its shadow memory is far too large to lock. */
	if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
		bq_log(BQ_WARN, "mlockall: %s; page faults may stretch clock pulses",
		       strerror(errno));
#endif
	if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
		bq_log(BQ_WARN, "SCHED_FIFO: %s; slow clock pulses will be discarded",
		       strerror(errno));
}

/* Sleeps until DOUT signals a conversion, a stop signal, or timeout_ms. */
static enum wait_result wait_ready(struct bq_daemon *d, struct hx711 *hx,
				   int timeout_ms, int *rc)
{
	struct pollfd pfd[2] = {
		{ .fd = d->sig_fd, .events = POLLIN },
		{ .fd = hx711_fd(hx), .events = POLLIN },
	};
	int ready;

	if (poll(pfd, 2, timeout_ms) < 0) {
		if (errno == EINTR)
			return WAIT_IDLE;
		bq_log(BQ_ERROR, "poll: %s", strerror(errno));
		*rc = BQ_EXIT_FATAL;
		return WAIT_ERROR;
	}
	if (pfd[0].revents & POLLIN) {
		int stop = bq_stop_requested(d);

		if (stop > 0) {
			*rc = BQ_EXIT_OK;
			return WAIT_STOP;
		}
		if (stop < 0) {
			*rc = BQ_EXIT_FATAL;
			return WAIT_ERROR;
		}
	}
	if (pfd[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
		bq_log(BQ_ERROR, "DOUT line fd error (revents 0x%x)",
		       (unsigned int)pfd[1].revents);
		*rc = BQ_EXIT_HW;
		return WAIT_ERROR;
	}
	/* DOUT low means a conversion is waiting. Checked on every wakeup,
	 * not only after an edge, so a missed edge can't stall the scale. */
	if (hx711_drain(hx) < 0 || (ready = hx711_is_ready(hx)) < 0) {
		bq_log(BQ_ERROR, "HX711 DOUT: %s", strerror(errno));
		*rc = BQ_EXIT_HW;
		return WAIT_ERROR;
	}
	return ready ? WAIT_READY : WAIT_IDLE;
}

/* Loads and checks calibration.bin; logs at `level` and returns an exit code if unusable. */
static int load_calibration(const char *path, struct scale_calibration *cal,
			    enum bq_level level)
{
	const char *why;

	switch (state_file_read(path, CAL_MAGIC, CAL_VERSION, cal, sizeof(*cal))) {
	case STATE_OK:
		break;
	case STATE_MISSING:
		bq_log(level, "%s not found: run scaled --calibrate first", path);
		return BQ_EXIT_USAGE;
	case STATE_CORRUPT:
		bq_log(level, "%s is damaged (size, header or CRC): recalibrate", path);
		return BQ_EXIT_USAGE;
	case STATE_ERROR:
		bq_log(level, "read %s: %s", path, strerror(errno));
		return BQ_EXIT_FATAL;
	}
	why = scale_cal_check(cal);
	if (why) {
		bq_log(level, "%s: %s: recalibrate", path, why);
		return BQ_EXIT_USAGE;
	}
	return BQ_EXIT_OK;
}

/* A missing or bad saved baseline only costs the after-restart comparison. */
static void restore_baseline(const char *path, struct scale_state *st,
			     uint32_t cal_crc)
{
	struct saved_baseline sb;

	switch (state_file_read(path, BASE_MAGIC, BASE_VERSION, &sb, sizeof(sb))) {
	case STATE_OK:
		if (sb.cal_crc != cal_crc) {
			bq_log(BQ_WARN, "saved baseline predates the current calibration, ignoring it");
			return;
		}
		scale_restore(st, sb.baseline_g);
		bq_log(BQ_INFO, "saved baseline %" PRId32 " g", sb.baseline_g);
		return;
	case STATE_MISSING:
		bq_log(BQ_INFO, "no saved baseline yet");
		return;
	case STATE_CORRUPT:
		bq_log(BQ_WARN, "%s is damaged, ignoring it", path);
		return;
	case STATE_ERROR:
		bq_log(BQ_WARN, "read %s: %s; starting without a saved baseline",
		       path, strerror(errno));
		return;
	}
}

static void save_baseline(const char *path, int32_t baseline_g, uint32_t cal_crc)
{
	struct saved_baseline sb = { .baseline_g = baseline_g, .cal_crc = cal_crc };

	/* Not fatal: monitoring goes on; only the after-restart comparison is lost. */
	if (state_file_write(path, BASE_MAGIC, BASE_VERSION, &sb, sizeof(sb)) < 0)
		bq_log(BQ_ERROR, "save baseline to %s: %s", path, strerror(errno));
}

/*
 * Turns a scale_logic result into a message or a log line. Sets *dirty when
 * the baseline changed. Returns BQ_EXIT_FAULT if scaled must exit.
 */
static int handle(struct bq_daemon *d, struct scale_out o, int64_t now_ns,
		  bool *dirty)
{
	switch (o.ev) {
	case SCALE_NONE:
		break;
	case SCALE_BASELINE:
		bq_log(BQ_INFO, "steady at %" PRId32 " g", o.value);
		if (o.restored && o.offline_g != 0)
			bq_log(BQ_WARN, "%+" PRId32 " g changed while scaled was down",
			       o.offline_g);
		else if (o.restored)
			bq_log(BQ_INFO, "no change while scaled was down");
		/* Checked itself: a steady reading (msg.h protocol, step 2). */
		bq_set_healthy(d, now_ns);
		*dirty = true;
		break;
	case SCALE_DELTA:
		bq_log(BQ_INFO, "weight %+" PRId32 " g", o.value);
		bq_emit(d, SM_WEIGHT_DELTA, o.value, now_ns);
		*dirty = true;
		break;
	case SCALE_TRANSIENT:
		bq_log(BQ_INFO, "transient %+" PRId32 " g for %" PRIu32 " ms, ignored",
		       o.value, o.aux);
		break;
	case SCALE_DRIFT:
		bq_log(BQ_INFO, "idle drift %+" PRId32 " g over %" PRIu32 " min, re-zeroed",
		       o.value, o.aux);
		*dirty = true;
		break;
	case SCALE_NO_DATA:
		bq_log(BQ_WARN, "no data %" PRIu32 " ms -> SENSOR_FAULT, exiting", o.aux);
		bq_emit(d, SM_SENSOR_FAULT, BQ_FAULT_SCALE_NO_DATA, now_ns);
		return BQ_EXIT_FAULT;
	}
	return BQ_EXIT_OK;
}

static int run_daemon(struct bq_daemon *d, struct hx711 *hx,
		      const struct scale_calibration *cal, const char *base_path)
{
	const struct scale_config cfg = {
		.tare_counts = cal->tare_counts,
		.grams_per_count = cal->grams_per_count,
		.steady_band_g = SCALE_STEADY_BAND_G,
		.steady_ns = SCALE_STEADY_MS * NS_PER_MS,
		/* Half a bouquet: anything smaller is not a take or a restock. */
		.min_delta_g = cal->bouquet_g / 2,
		.drift_min_g = SCALE_DRIFT_MIN_G,
		.drift_idle_ns = SCALE_DRIFT_IDLE_MS * NS_PER_MS,
		.no_data_ns = SCALE_NO_DATA_MS * NS_PER_MS,
	};
	const uint32_t cal_crc = state_crc32(cal, sizeof(*cal));
	struct scale_state st;
	uint32_t overruns = 0, saturated = 0, discarded_logged = 0;
	int64_t next_discard_log = 0;
	int rc = BQ_EXIT_OK;

	scale_init(&st, &cfg, bq_now_ns());
	restore_baseline(base_path, &st, cal_crc);

	for (;;) {
		int64_t now = bq_now_ns();
		int64_t deadline = bq_min_deadline(scale_deadline(&st),
						   bq_deadline(d, now));
		bool dirty = false;
		int32_t raw;

		/* Wake periodically even without an edge: wait_ready() checks DOUT. */
		deadline = bq_min_deadline(deadline, now + SCALE_READY_POLL_MS * NS_PER_MS);
		switch (wait_ready(d, hx, bq_poll_timeout(now, deadline), &rc)) {
		case WAIT_STOP:
		case WAIT_ERROR:
			return rc;
		case WAIT_IDLE:
			break;
		case WAIT_READY:
			switch (hx711_read(hx, &raw)) {
			case HX711_OK:
				now = bq_now_ns();
				rc = handle(d, scale_sample(&st, raw, now), now, &dirty);
				break;
			case HX711_OVERRUN:
				overruns++;
				break;
			case HX711_SATURATED:
				saturated++;
				break;
			case HX711_ERR:
				bq_log(BQ_ERROR, "HX711 read: %s", strerror(errno));
				return BQ_EXIT_HW;
			}
			break;
		}

		now = bq_now_ns();
		if (rc == BQ_EXIT_OK)
			rc = handle(d, scale_tick(&st, now), now, &dirty);
		if (overruns + saturated != discarded_logged && now >= next_discard_log) {
			bq_log(BQ_WARN, "discarded samples: %" PRIu32 " clock overruns, %"
			       PRIu32 " saturated", overruns, saturated);
			discarded_logged = overruns + saturated;
			next_discard_log = now + DISCARD_LOG_NS;
		}
		/* Runs even after a fault, so SM_SENSOR_FAULT gets a chance to reach logicd. */
		bq_service(d, now);
		/* After the flush, so the fsync never delays a message to logicd. */
		if (dirty)
			save_baseline(base_path, st.baseline_g, cal_crc);
		if (rc != BQ_EXIT_OK)
			return rc;
	}
}

static const char *status_name(enum hx711_status s)
{
	switch (s) {
	case HX711_OK:        return "OK";
	case HX711_OVERRUN:   return "OVERRUN";
	case HX711_SATURATED: return "SATURATED";
	case HX711_ERR:       break;
	}
	return "ERR";
}

/* --raw: one line per reading until Ctrl-C, as evidence for hardware debugging. */
static int run_raw(struct bq_daemon *d, struct hx711 *hx,
		   const struct scale_calibration *cal)
{
	struct scale_config conv = { .tare_counts = 0 };
	int64_t last = bq_now_ns();
	bool quiet_noted = false;
	int rc = BQ_EXIT_OK;

	if (cal) {
		conv.tare_counts = cal->tare_counts;
		conv.grams_per_count = cal->grams_per_count;
	}
	printf("# time_s raw_counts grams max_pulse_us status (Ctrl-C to stop)\n");
	for (;;) {
		enum wait_result w = wait_ready(d, hx, SCALE_READY_POLL_MS, &rc);
		enum hx711_status hs;
		char grams[16] = "-";
		int32_t raw = 0;
		int64_t now;

		if (w == WAIT_STOP || w == WAIT_ERROR)
			return rc;
		now = bq_now_ns();
		if (w == WAIT_IDLE) {
			if (!quiet_noted && now - last >= SCALE_NO_DATA_MS * NS_PER_MS) {
				printf("# no data-ready on DOUT for %" PRId64 " ms\n",
				       (now - last) / NS_PER_MS);
				quiet_noted = true;
			}
		} else {
			hs = hx711_read(hx, &raw);
			if (hs == HX711_ERR) {
				bq_log(BQ_ERROR, "HX711 read: %s", strerror(errno));
				return BQ_EXIT_HW;
			}
			last = now;
			quiet_noted = false;
			if (cal && hs == HX711_OK &&
			    snprintf(grams, sizeof(grams), "%" PRId32,
				     scale_counts_to_grams(&conv, raw)) >= (int)sizeof(grams))
				strcpy(grams, "?");
			printf("%" PRId64 ".%03" PRId64 " %9" PRId32 " %8s %5" PRIu32 " %s\n",
			       now / NS_PER_S, (now % NS_PER_S) / NS_PER_MS, raw, grams,
			       hx->max_high_ns / 1000, status_name(hs));
		}
		if (fflush(stdout) == EOF) {
			bq_log(BQ_ERROR, "stdout: %s", strerror(errno));
			return BQ_EXIT_FATAL;
		}
	}
}

/* Waits for Enter. Ctrl-C arrives on the signalfd, since SIGINT is blocked. */
static int wait_enter(struct bq_daemon *d)
{
	char buf[256];

	if (fflush(stdout) == EOF) {
		bq_log(BQ_ERROR, "stdout: %s", strerror(errno));
		return BQ_EXIT_FATAL;
	}
	for (;;) {
		struct pollfd pfd[2] = {
			{ .fd = d->sig_fd, .events = POLLIN },
			{ .fd = STDIN_FILENO, .events = POLLIN },
		};
		ssize_t n;

		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			bq_log(BQ_ERROR, "poll: %s", strerror(errno));
			return BQ_EXIT_FATAL;
		}
		if ((pfd[0].revents & POLLIN) && bq_stop_requested(d) != 0)
			return BQ_EXIT_FATAL;
		if (!(pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))
			continue;
		n = read(STDIN_FILENO, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			bq_log(BQ_ERROR, "stdin: %s", strerror(errno));
			return BQ_EXIT_FATAL;
		}
		if (n == 0) {
			bq_log(BQ_ERROR, "stdin closed");
			return BQ_EXIT_USAGE;
		}
		if (memchr(buf, '\n', (size_t)n))
			return BQ_EXIT_OK;
	}
}

/* Averages SCALE_CAL_SAMPLES good readings. */
static int average(struct bq_daemon *d, struct hx711 *hx, struct scale_avg *avg)
{
	int64_t last = bq_now_ns();
	int rc = BQ_EXIT_OK;

	memset(avg, 0, sizeof(*avg));
	while (avg->n < SCALE_CAL_SAMPLES) {
		int32_t raw;

		switch (wait_ready(d, hx, SCALE_READY_POLL_MS, &rc)) {
		case WAIT_STOP:
			return BQ_EXIT_FATAL; /* aborted */
		case WAIT_ERROR:
			return rc;
		case WAIT_IDLE:
			if (bq_now_ns() - last >= SCALE_NO_DATA_MS * NS_PER_MS) {
				bq_log(BQ_ERROR, "no data from the HX711: check the wiring "
				       "(scaled --raw shows live readings)");
				return BQ_EXIT_HW;
			}
			break;
		case WAIT_READY:
			switch (hx711_read(hx, &raw)) {
			case HX711_OK:
				scale_avg_add(avg, raw);
				last = bq_now_ns();
				break;
			case HX711_OVERRUN:
				break; /* timing glitch: take another */
			case HX711_SATURATED:
				bq_log(BQ_ERROR, "HX711 saturated: overload or a broken load-cell wire");
				return BQ_EXIT_HW;
			case HX711_ERR:
				bq_log(BQ_ERROR, "HX711 read: %s", strerror(errno));
				return BQ_EXIT_HW;
			}
			break;
		}
	}
	return BQ_EXIT_OK;
}

static int run_calibrate(struct bq_daemon *d, struct hx711 *hx,
			 int32_t reference_g, int32_t bouquet_g,
			 const char *cal_path)
{
	struct scale_avg empty, loaded;
	struct scale_calibration cal;
	const char *why;
	int rc;

	printf("Calibrating the HX711 on %s (DOUT %u, PD_SCK %u). Ctrl-C aborts.\n",
	       PINS_GPIOCHIP, PINS_HX711_DOUT, PINS_HX711_SCK);
	printf("1) Empty the shelf, then press Enter.");
	if ((rc = wait_enter(d)) != BQ_EXIT_OK || (rc = average(d, hx, &empty)) != BQ_EXIT_OK)
		goto abort;
	printf("   empty:  %" PRId32 " counts (spread %" PRId32 ")\n",
	       scale_avg_mean(&empty), empty.max - empty.min);
	printf("2) Put the %" PRId32 " g reference mass on the shelf, then press Enter.",
	       reference_g);
	if ((rc = wait_enter(d)) != BQ_EXIT_OK || (rc = average(d, hx, &loaded)) != BQ_EXIT_OK)
		goto abort;
	printf("   loaded: %" PRId32 " counts (spread %" PRId32 ")\n",
	       scale_avg_mean(&loaded), loaded.max - loaded.min);

	why = scale_cal_compute(scale_avg_mean(&empty), scale_avg_mean(&loaded),
				reference_g, bouquet_g, &cal);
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
	printf("Saved %s: tare %" PRId32 " counts, %.7f g/count, bouquet %" PRId32 " g.\n",
	       cal_path, cal.tare_counts, cal.grams_per_count, cal.bouquet_g);
	return BQ_EXIT_OK;
abort:
	printf("\nCalibration not saved.\n");
	return rc;
}

/* --tare: a new zero from the empty shelf; the saved baseline goes stale with it. */
static int run_tare(struct bq_daemon *d, struct hx711 *hx,
		    const struct scale_calibration *old, bool force,
		    const char *cal_path)
{
	struct scale_calibration cal;
	struct scale_avg empty;
	const char *why;
	int32_t shift_g;
	int rc;

	printf("Taring the scale (HX711 on %s, DOUT %u, PD_SCK %u). Ctrl-C aborts.\n",
	       PINS_GPIOCHIP, PINS_HX711_DOUT, PINS_HX711_SCK);
	printf("Empty the shelf, then press Enter.");
	if ((rc = wait_enter(d)) != BQ_EXIT_OK || (rc = average(d, hx, &empty)) != BQ_EXIT_OK)
		goto abort;
	printf("   empty: %" PRId32 " counts (spread %" PRId32 ")\n",
	       scale_avg_mean(&empty), empty.max - empty.min);

	why = scale_cal_retare(old, scale_avg_mean(&empty), force, &cal, &shift_g);
	if (why) {
		bq_log(BQ_ERROR, "tare rejected: %s (%+" PRId32 " g from the old zero%s)",
		       why, shift_g, force ? "" : "; --force overrides");
		rc = BQ_EXIT_USAGE;
		goto abort;
	}
	if (state_file_write(cal_path, CAL_MAGIC, CAL_VERSION, &cal, sizeof(cal)) < 0) {
		bq_log(BQ_ERROR, "save %s: %s", cal_path, strerror(errno));
		rc = BQ_EXIT_FATAL;
		goto abort;
	}
	printf("Saved %s: zero moved %+" PRId32 " g (tare %" PRId32 " -> %" PRId32
	       " counts), gain kept.\n", cal_path, shift_g, old->tare_counts, cal.tare_counts);
	return BQ_EXIT_OK;
abort:
	printf("\nTare not saved.\n");
	return rc;
}

int main(int argc, char **argv)
{
	struct bq_opts opts;
	struct bq_daemon d;
	struct hx711 hx = { .dout = NULL, .sck = NULL };
	struct scale_calibration cal;
	char cal_path[PATH_MAX], base_path[PATH_MAX];
	const char *state_dir = SCALED_STATE_DIR;
	enum mode mode = MODE_RUN;
	bool have_cal = false, force = false;
	int32_t reference_g = 0, bouquet_g = 0;
	int rc;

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
		} else if (strcmp(argv[i], "--raw") == 0) {
			mode = MODE_RAW;
		} else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
			state_dir = argv[++i];
		} else if (strcmp(argv[i], "--calibrate") == 0 && i + 2 < argc &&
			   parse_grams(argv[i + 1], &reference_g) == 0 &&
			   parse_grams(argv[i + 2], &bouquet_g) == 0) {
			mode = MODE_CALIBRATE;
			i += 2;
		} else if (strcmp(argv[i], "--tare") == 0) {
			mode = MODE_TARE;
		} else if (strcmp(argv[i], "--force") == 0) {
			force = true;
		} else {
			goto bad_usage;
		}
	}
	/* --force only loosens the tare check. */
	if (force && mode != MODE_TARE)
		goto bad_usage;
	/* Only the normal run talks to logicd. */
	if (mode != MODE_RUN)
		opts.to_stdout = true;

	rc = bq_daemon_init(&d, "scaled", SM_SRC_SCALED, &opts);
	if (rc != BQ_EXIT_OK)
		goto out;
	if (snprintf(cal_path, sizeof(cal_path), "%s/%s", state_dir, CAL_FILE) >= (int)sizeof(cal_path) ||
	    snprintf(base_path, sizeof(base_path), "%s/%s", state_dir, BASE_FILE) >= (int)sizeof(base_path)) {
		bq_log(BQ_ERROR, "--state-dir path too long");
		rc = BQ_EXIT_USAGE;
		goto out;
	}
	if (mode != MODE_CALIBRATE) {
		/* Required to run and to tare; --raw just shows counts without grams. */
		int cal_rc = load_calibration(cal_path, &cal,
					      mode == MODE_RAW ? BQ_INFO : BQ_ERROR);

		if (cal_rc != BQ_EXIT_OK && mode != MODE_RAW) {
			rc = cal_rc;
			goto out;
		}
		have_cal = cal_rc == BQ_EXIT_OK;
	}

	if (hx711_open(&hx, PINS_GPIOCHIP, PINS_HX711_DOUT, PINS_HX711_SCK,
		       "scaled") < 0) {
		bq_log(BQ_ERROR, "open HX711 on %s lines %u/%u: %s", PINS_GPIOCHIP,
		       PINS_HX711_DOUT, PINS_HX711_SCK, strerror(errno));
		rc = BQ_EXIT_HW;
		goto out;
	}
	try_realtime();
	bq_log(BQ_INFO, "up: %s DOUT %u, PD_SCK %u", PINS_GPIOCHIP,
	       PINS_HX711_DOUT, PINS_HX711_SCK);

	switch (mode) {
	case MODE_RUN:
		rc = run_daemon(&d, &hx, &cal, base_path);
		break;
	case MODE_RAW:
		rc = run_raw(&d, &hx, have_cal ? &cal : NULL);
		break;
	case MODE_CALIBRATE:
		rc = run_calibrate(&d, &hx, reference_g, bouquet_g, cal_path);
		break;
	case MODE_TARE:
		rc = run_tare(&d, &hx, &cal, force, cal_path);
		break;
	}
out:
	hx711_close(&hx);
	bq_daemon_close(&d);
	return rc;
bad_usage:
	usage(stderr);
	return BQ_EXIT_USAGE;
}
