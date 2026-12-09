/*
 * pirbench: drives the PIR input from a GPIO output and times pird's detection
 * (evaluation #4: interrupt-driven vs polling). Bench tool, Linux only; never
 * part of the box.
 *
 *   pirbench --pird PATH [--poll MS] --pulses N [--high-ms 200] [--low-ms 800]
 *            --out FILE
 *   pirbench --pird PATH [--poll MS] --idle-secs N --out FILE
 *
 * Wiring: the PIR's plug is out and a jumper joins PINS_BENCH_STIM_LINE to
 * PINS_PIR_LINE (config/pins.h). pirbench first checks that jumper, then runs
 * `pird --stdout [--poll=MS]` on a pipe, waits for its SENSOR_OK, and sends N
 * pulses (active for high-ms, then inactive for low-ms). Per pulse it writes:
 *
 *   pulse  t0_ns  set_us  detect_ms  stamp_ms  result
 *
 *   t0_ns      CLOCK_MONOTONIC just before the line was driven active
 *   set_us     how long the write took (the edge lies inside it)
 *   detect_ms  t0 -> pirbench read pird's DEPOSIT line (debounce, wakeup, pipe)
 *   stamp_ms   t0 -> the event time pird recorded (ms resolution: can be -1)
 *   result     ok, missed (no DEPOSIT within the pulse's cycle) or double
 *
 * --idle-secs holds the line inactive (pird pulls an undriven line active, which
 * would read as a stuck PIR) and, after IDLE_WARMUP_S, measures pird for N s:
 *
 *   secs  cpu_ticks  voluntary  involuntary  sys_busy_ticks  sys_total_ticks
 *
 * (deltas over the window, from /proc/<pid>/stat, /proc/<pid>/status, /proc/stat).
 *
 * Exit: 0 every pulse sent (misses are data), 1 runtime error, 2 usage,
 * 3 wiring check failed.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../src/drv/gpio_line.h"
#include "pins.h"

#define EXIT_RUN    1
#define EXIT_USAGE  2
#define EXIT_WIRING 3

#define READY_TIMEOUT_MS 10000
#define STOP_TIMEOUT_MS  3000
#define LINE_MAX_LEN     256
#define IDLE_WARMUP_S    10

/* Raw level that means "PIR active" on the input line. */
#define ACTIVE_LEVEL (PINS_PIR_ACTIVE_LOW ? 0 : 1)

struct opts {
	const char *pird;
	const char *out;
	long poll_ms; /* 0: interrupt-driven pird */
	long pulses;
	long high_ms;
	long low_ms;
	long idle_secs; /* > 0: measure idle cost instead of sending pulses */
};

struct bench {
	struct gpio_out *stim;
	pid_t pird;
	int rd; /* pird's stdout */
	FILE *out;
	char tmpdir[64];
	bool have_tmpdir;
	char buf[4096];
	size_t len;
	bool eof;
};

static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	char msg[512];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	(void)fprintf(stderr, "pirbench: %s\n", msg);
}

static int64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void nap_ms(long ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !stop_flag)
		;
}

static void usage(FILE *f)
{
	(void)fprintf(f, "usage: pirbench --pird PATH [--poll MS] --pulses N [--high-ms 200] "
			 "[--low-ms 800] --out FILE\n"
			 "       pirbench --pird PATH [--poll MS] --idle-secs N --out FILE\n");
}

static bool parse_long(const char *s, long lo, long hi, long *v)
{
	char *end;

	errno = 0;
	*v = strtol(s, &end, 10);
	return errno == 0 && end != s && *end == '\0' && *v >= lo && *v <= hi;
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
	*o = (struct opts){ .high_ms = 200, .low_ms = 800 };
	for (int i = 1; i < argc; i++) {
		const char *f = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		bool ok = v != NULL;

		if (ok && strcmp(f, "--pird") == 0)
			o->pird = v;
		else if (ok && strcmp(f, "--out") == 0)
			o->out = v;
		else if (ok && strcmp(f, "--poll") == 0)
			ok = parse_long(v, 1, 1000, &o->poll_ms);
		else if (ok && strcmp(f, "--pulses") == 0)
			ok = parse_long(v, 1, 100000, &o->pulses);
		else if (ok && strcmp(f, "--high-ms") == 0)
			ok = parse_long(v, 60, 10000, &o->high_ms);
		else if (ok && strcmp(f, "--low-ms") == 0)
			ok = parse_long(v, 100, 60000, &o->low_ms);
		else if (ok && strcmp(f, "--idle-secs") == 0)
			ok = parse_long(v, 1, 86400, &o->idle_secs);
		else
			ok = false;
		if (!ok) {
			say("bad or incomplete option: %s", f);
			return -1;
		}
		i++;
	}
	if (!o->pird || !o->out || (o->pulses == 0) == (o->idle_secs == 0)) {
		say("--pird, --out and one of --pulses or --idle-secs are required");
		return -1;
	}
	return 0;
}

/* ---- wiring --------------------------------------------------------------- */

static bool input_reads(struct gpio_in *in, int want)
{
	nap_ms(5);
	return gpio_in_get(in) == want;
}

/* Drives the stimulus both ways and checks the PIR input follows. */
static int check_wiring(struct bench *b)
{
	struct gpio_in *in = gpio_in_open(PINS_GPIOCHIP, PINS_PIR_LINE, false,
					  GPIO_BIAS_AS_IS, GPIO_EDGES_NONE, "pirbench-check");
	bool ok;

	if (!in) {
		say("open GPIO%u as input: %s (is bouquetd's pird still running?)",
		    PINS_PIR_LINE, strerror(errno));
		return EXIT_RUN;
	}
	ok = input_reads(in, !ACTIVE_LEVEL);
	ok = ok && gpio_out_set(b->stim, ACTIVE_LEVEL) == 0 && input_reads(in, ACTIVE_LEVEL);
	ok = ok && gpio_out_set(b->stim, !ACTIVE_LEVEL) == 0 && input_reads(in, !ACTIVE_LEVEL);
	gpio_in_close(in);
	if (!ok) {
		say("GPIO%u does not follow GPIO%u: unplug the PIR and jumper pin 13 to pin 15",
		    PINS_PIR_LINE, PINS_BENCH_STIM_LINE);
		return EXIT_WIRING;
	}
	say("wiring ok: GPIO%u follows GPIO%u", PINS_PIR_LINE, PINS_BENCH_STIM_LINE);
	return 0;
}

/* ---- pird ----------------------------------------------------------------- */

static int spawn_pird(struct bench *b, const struct opts *o)
{
	int fds[2];
	char poll_arg[32];
	pid_t pid;

	if (!mkdtemp(strcpy(b->tmpdir, "/tmp/pirbench-XXXXXX"))) {
		say("mkdtemp: %s", strerror(errno));
		return EXIT_RUN;
	}
	b->have_tmpdir = true;
	if (pipe2(fds, O_CLOEXEC) != 0) {
		say("pipe: %s", strerror(errno));
		return EXIT_RUN;
	}
	(void)snprintf(poll_arg, sizeof poll_arg, "--poll=%ld", o->poll_ms);
	pid = fork();
	if (pid < 0) {
		say("fork: %s", strerror(errno));
		close(fds[0]);
		close(fds[1]);
		return EXIT_RUN;
	}
	if (pid == 0) {
		char *argv[] = { (char *)o->pird, "--stdout", "--state-dir", b->tmpdir,
				 o->poll_ms ? poll_arg : NULL, NULL };
		if (dup2(fds[1], STDOUT_FILENO) < 0)
			_exit(127);
		execv(o->pird, argv);
		(void)fprintf(stderr, "pirbench: exec %s: %s\n", o->pird, strerror(errno));
		_exit(127);
	}
	close(fds[1]);
	b->pird = pid;
	b->rd = fds[0];
	return 0;
}

/*
 * Next complete line from pird into line, waiting until deadline (ns).
 * Returns 1 with a line, 0 on timeout, -1 on error or end of output.
 */
static int next_line(struct bench *b, int64_t deadline, char *line, int64_t *t_read)
{
	for (;;) {
		char *nl = memchr(b->buf, '\n', b->len);
		struct pollfd p = { .fd = b->rd, .events = POLLIN };
		int64_t now;
		ssize_t n;
		int rc;

		if (nl) {
			size_t k = (size_t)(nl - b->buf);
			size_t c = k < LINE_MAX_LEN - 1 ? k : LINE_MAX_LEN - 1;

			memcpy(line, b->buf, c);
			line[c] = '\0';
			memmove(b->buf, nl + 1, b->len - k - 1);
			b->len -= k + 1;
			return 1;
		}
		if (b->eof || stop_flag)
			return -1;
		now = now_ns();
		if (now < 0)
			return -1;
		if (now >= deadline)
			return 0;
		rc = poll(&p, 1, (int)((deadline - now + 999999) / 1000000));
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 0) {
			say("poll: %s", strerror(errno));
			return -1;
		}
		if (rc == 0)
			continue;
		*t_read = now_ns();
		if (b->len == sizeof b->buf) {
			say("pird line too long");
			return -1;
		}
		n = read(b->rd, b->buf + b->len, sizeof b->buf - b->len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			say("read pird: %s", strerror(errno));
			return -1;
		}
		if (n == 0)
			b->eof = true;
		b->len += (size_t)n;
	}
}

/* pird's "TYPE seq=N value=V t=S.MMM"; returns t in ms or -1. */
static int64_t line_t_ms(const char *line)
{
	const char *t = strstr(line, " t=");
	long long s;
	int ms;

	if (!t || sscanf(t + 3, "%lld.%3d", &s, &ms) != 2)
		return -1;
	return (int64_t)s * 1000 + ms;
}

static int wait_ready(struct bench *b)
{
	char line[LINE_MAX_LEN];
	int64_t t, deadline = now_ns() + (int64_t)READY_TIMEOUT_MS * 1000000;

	for (;;) {
		int rc = next_line(b, deadline, line, &t);

		if (rc <= 0) {
			say("pird sent no SENSOR_OK within %d s", READY_TIMEOUT_MS / 1000);
			return EXIT_RUN;
		}
		if (strncmp(line, "SENSOR_OK", 9) == 0)
			return 0;
		if (strncmp(line, "SENSOR_FAULT", 12) == 0) {
			say("pird reported a fault before the run: %s", line);
			return EXIT_RUN;
		}
	}
}

/* ---- pulses --------------------------------------------------------------- */

static int one_pulse(struct bench *b, const struct opts *o, long i, long *missed, long *doubles)
{
	char line[LINE_MAX_LEN];
	int64_t ta, tb, t_read = 0, t_first = -1, stamp = 0, low_at, end;
	int deposits = 0, low_done = 0;

	ta = now_ns();
	if (gpio_out_set(b->stim, ACTIVE_LEVEL) != 0) {
		say("drive GPIO%u: %s", PINS_BENCH_STIM_LINE, strerror(errno));
		return EXIT_RUN;
	}
	tb = now_ns();
	low_at = ta + o->high_ms * 1000000L;
	end = ta + (o->high_ms + o->low_ms) * 1000000L;
	while (!stop_flag) {
		int rc = next_line(b, low_done ? end : low_at, line, &t_read);

		if (rc < 0) {
			say("pird stopped during pulse %ld", i);
			return EXIT_RUN;
		}
		if (rc == 0 && !low_done) {
			if (gpio_out_set(b->stim, !ACTIVE_LEVEL) != 0) {
				say("drive GPIO%u: %s", PINS_BENCH_STIM_LINE, strerror(errno));
				return EXIT_RUN;
			}
			low_done = 1;
			continue;
		}
		if (rc == 0)
			break;
		if (strncmp(line, "DEPOSIT", 7) != 0)
			continue;
		if (deposits++ == 0) {
			int64_t t_ms = line_t_ms(line);
			t_first = t_read;
			stamp = t_ms < 0 ? INT64_MIN : t_ms - ta / 1000000;
		}
	}
	if (deposits == 0)
		(*missed)++;
	if (deposits > 1)
		(*doubles)++;
	if (deposits == 0)
		return fprintf(b->out, "%ld\t%" PRId64 "\t%.1f\t-\t-\tmissed\n", i, ta,
			       (double)(tb - ta) / 1e3) < 0 ? EXIT_RUN : 0;
	if (stamp == INT64_MIN)
		return fprintf(b->out, "%ld\t%" PRId64 "\t%.1f\t%.3f\t-\t%s\n", i, ta,
			       (double)(tb - ta) / 1e3, (double)(t_first - ta) / 1e6,
			       deposits > 1 ? "double" : "ok") < 0 ? EXIT_RUN : 0;
	return fprintf(b->out, "%ld\t%" PRId64 "\t%.1f\t%.3f\t%" PRId64 "\t%s\n", i, ta,
		       (double)(tb - ta) / 1e3, (double)(t_first - ta) / 1e6, stamp,
		       deposits > 1 ? "double" : "ok") < 0 ? EXIT_RUN : 0;
}

static int stop_pird(struct bench *b)
{
	int64_t deadline = now_ns() + (int64_t)STOP_TIMEOUT_MS * 1000000;
	int status;

	if (kill(b->pird, SIGTERM) != 0) {
		say("kill pird: %s", strerror(errno));
		return EXIT_RUN;
	}
	for (;;) {
		pid_t r = waitpid(b->pird, &status, WNOHANG);

		if (r == b->pird)
			break;
		if (r < 0 && errno != EINTR) {
			say("waitpid: %s", strerror(errno));
			return EXIT_RUN;
		}
		if (now_ns() >= deadline) {
			say("pird ignored SIGTERM for %d s: SIGKILL", STOP_TIMEOUT_MS / 1000);
			(void)kill(b->pird, SIGKILL);
			(void)waitpid(b->pird, &status, 0);
			b->pird = 0;
			return EXIT_RUN;
		}
		nap_ms(20);
	}
	b->pird = 0;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		say("pird exited abnormally (status 0x%x)", (unsigned)status);
		return EXIT_RUN;
	}
	return 0;
}

/* ---- idle cost ------------------------------------------------------------ */

struct counts {
	int64_t t_ns;
	unsigned long long cpu, vol, invol, sys_busy, sys_total;
};

static bool read_status_field(const char *path, const char *key, unsigned long long *v)
{
	char line[256];
	size_t k = strlen(key);
	bool found = false;
	FILE *f = fopen(path, "r");

	if (!f)
		return false;
	while (!found && fgets(line, sizeof line, f))
		if (strncmp(line, key, k) == 0)
			found = sscanf(line + k, "%llu", v) == 1;
	if (fclose(f) != 0)
		return false;
	return found;
}

static int snapshot(pid_t pid, struct counts *c)
{
	char path[64], buf[1024];
	unsigned long long ut, st, f[10] = { 0 };
	const char *p;
	FILE *fp;
	size_t n;
	int got;

	c->t_ns = now_ns();
	(void)snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
	fp = fopen(path, "r");
	if (!fp)
		return -1;
	n = fread(buf, 1, sizeof buf - 1, fp);
	if (fclose(fp) != 0 || n == 0)
		return -1;
	buf[n] = '\0';
	/* Fields after the ")" that closes comm: state is field 3, utime 14, stime 15. */
	p = strrchr(buf, ')');
	if (!p || sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
		return -1;
	c->cpu = ut + st;
	(void)snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
	if (!read_status_field(path, "voluntary_ctxt_switches:", &c->vol) ||
	    !read_status_field(path, "nonvoluntary_ctxt_switches:", &c->invol))
		return -1;
	fp = fopen("/proc/stat", "r");
	if (!fp)
		return -1;
	got = fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &f[0], &f[1], &f[2], &f[3],
		     &f[4], &f[5], &f[6], &f[7]);
	if (fclose(fp) != 0 || got != 8)
		return -1;
	c->sys_total = f[0] + f[1] + f[2] + f[3] + f[4] + f[5] + f[6] + f[7];
	c->sys_busy = c->sys_total - f[3] - f[4]; /* idle and iowait are idle */
	return 0;
}

/* Sleeps ms while draining pird's output; -1 if pird ended or we were stopped. */
static int idle_wait(struct bench *b, long ms)
{
	char line[LINE_MAX_LEN];
	int64_t t, deadline = now_ns() + (int64_t)ms * 1000000;

	for (;;) {
		int rc = next_line(b, deadline, line, &t);

		if (rc < 0)
			return -1;
		if (rc == 0)
			return 0;
		if (strncmp(line, "SENSOR_FAULT", 12) == 0 || strncmp(line, "DEPOSIT", 7) == 0)
			say("pird while idle: %s", line);
	}
}

static int measure_idle(struct bench *b, const struct opts *o)
{
	struct counts a, z;

	if (idle_wait(b, IDLE_WARMUP_S * 1000L) != 0 || snapshot(b->pird, &a) != 0) {
		say("pird stopped during warmup");
		return EXIT_RUN;
	}
	if (idle_wait(b, o->idle_secs * 1000L) != 0 || snapshot(b->pird, &z) != 0) {
		say("pird stopped during the idle window");
		return EXIT_RUN;
	}
	if (fprintf(b->out, "secs\tcpu_ticks\tvoluntary\tinvoluntary\tsys_busy_ticks\tsys_total_ticks\n"
			    "%.3f\t%llu\t%llu\t%llu\t%llu\t%llu\n",
		    (double)(z.t_ns - a.t_ns) / 1e9, z.cpu - a.cpu, z.vol - a.vol, z.invol - a.invol,
		    z.sys_busy - a.sys_busy, z.sys_total - a.sys_total) < 0)
		return EXIT_RUN;
	say("idle: %ld s measured", o->idle_secs);
	return 0;
}

/* Everything that needs releasing lives in b; bench_cleanup() frees it. */
static int bench_run(struct bench *b, const struct opts *o)
{
	long missed = 0, doubles = 0;
	int rc;

	b->stim = gpio_out_open(PINS_GPIOCHIP, PINS_BENCH_STIM_LINE, !ACTIVE_LEVEL, "pirbench");
	if (!b->stim) {
		say("open GPIO%u as output: %s", PINS_BENCH_STIM_LINE, strerror(errno));
		return EXIT_RUN;
	}
	if ((rc = check_wiring(b)) != 0)
		return rc;
	b->out = fopen(o->out, "w");
	if (!b->out) {
		say("open %s: %s", o->out, strerror(errno));
		return EXIT_RUN;
	}
	if ((rc = spawn_pird(b, o)) != 0 || (rc = wait_ready(b)) != 0)
		return rc;
	if (o->idle_secs > 0) {
		if ((rc = measure_idle(b, o)) != 0)
			return rc;
		return stop_pird(b);
	}
	if (fprintf(b->out, "pulse\tt0_ns\tset_us\tdetect_ms\tstamp_ms\tresult\n") < 0)
		return EXIT_RUN;
	say("pird %s ready; %ld pulses of %ld ms every %ld ms",
	    o->poll_ms ? "(polling)" : "(interrupts)", o->pulses, o->high_ms, o->high_ms + o->low_ms);
	nap_ms(o->low_ms);
	for (long i = 1; i <= o->pulses && !stop_flag; i++)
		if ((rc = one_pulse(b, o, i, &missed, &doubles)) != 0)
			return rc;
	if (stop_flag) {
		say("interrupted");
		return EXIT_RUN;
	}
	if ((rc = stop_pird(b)) != 0)
		return rc;
	say("done: %ld pulses, %ld missed, %ld double", o->pulses, missed, doubles);
	return 0;
}

static void remove_tmpdir(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *e;

	if (d) {
		while ((e = readdir(d)) != NULL) {
			char p[PATH_MAX];

			if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
				continue;
			(void)snprintf(p, sizeof p, "%s/%s", path, e->d_name);
			if (unlink(p) != 0)
				say("unlink %s: %s", p, strerror(errno));
		}
		closedir(d);
	}
	if (rmdir(path) != 0)
		say("rmdir %s: %s", path, strerror(errno));
}

static int bench_cleanup(struct bench *b, int rc)
{
	if (b->pird > 0) {
		(void)kill(b->pird, SIGKILL);
		(void)waitpid(b->pird, NULL, 0);
	}
	if (b->rd >= 0)
		close(b->rd);
	if (b->stim) {
		if (gpio_out_set(b->stim, !ACTIVE_LEVEL) != 0)
			say("release GPIO%u: %s", PINS_BENCH_STIM_LINE, strerror(errno));
		gpio_out_close(b->stim);
	}
	if (b->out && fclose(b->out) != 0) {
		say("close output: %s", strerror(errno));
		rc = rc ? rc : EXIT_RUN;
	}
	if (b->have_tmpdir)
		remove_tmpdir(b->tmpdir);
	return rc;
}

int main(int argc, char **argv)
{
	struct opts o;
	struct bench b = { .rd = -1 };
	struct sigaction sa = { .sa_handler = on_signal };

	if (parse_opts(argc, argv, &o) != 0) {
		usage(stderr);
		return EXIT_USAGE;
	}
	if (sigemptyset(&sa.sa_mask) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
	    sigaction(SIGTERM, &sa, NULL) != 0) {
		say("sigaction: %s", strerror(errno));
		return EXIT_RUN;
	}
	return bench_cleanup(&b, bench_run(&b, &o));
}
