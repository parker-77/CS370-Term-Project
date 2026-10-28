/*
 * Stand-in for logd / logicd / pird / scaled / alarmd when testing bouquetd.
 * Linux only. Takes the same flags the real daemons do (ignores all but
 * --hb-fd) and behaves like a well-behaved daemon unless told otherwise.
 *
 * Behaviour comes from $BOUQUET_FAKE_DIR/<basename of argv[0]>.mode, re-read at
 * every start so a test can change what the NEXT restart does. One directive
 * per line (unknown lines are ignored; no file means "ok"):
 *
 *   ok                    heartbeat every hb_ms until SIGTERM (default behaviour)
 *   hb-ms N               heartbeat period (default 50)
 *   exit CODE             exit at once, before any heartbeat
 *   crash                 SIGSEGV at once
 *   exit-after MS CODE    run MS, then exit CODE
 *   crash-after MS        run MS, then SIGSEGV
 *   hang-after MS         heartbeat for MS, then go silent but stay alive
 *   silent                never heartbeat, stay alive
 *   ignore-term           ignore SIGTERM (supervisor must escalate to SIGKILL)
 *   term-delay MS         after SIGTERM, wait MS before exiting 0
 *   flood                 write far more heartbeat bytes than 1 per period
 *   garbage               heartbeat bytes are random, not 'h'
 *   dump                  write open fds and signal state to <name>.dump, then continue
 *   holdpipe              fork a helper that keeps every inherited fd open for 3 s, even
 *                         after this process dies (the heartbeat pipe then never reaches EOF)
 *
 * Every start and stop appends "<name> <pid> START|TERM <mono_ms>" to
 * $BOUQUET_FAKE_DIR/events.log, which is how tests check start order, stop
 * order and restart counts. A heartbeat write that fails with EPIPE ends the
 * process with exit 1, like the real daemons.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    long     hb_ms;
    bool     have_exit, crash, silent, ignore_term, flood, garbage, dump, holdpipe;
    int      exit_code;
    long     exit_after_ms, crash_after_ms, hang_after_ms, term_delay_ms;
    int      after_code;
} mode;

static volatile sig_atomic_t got_term;
static const char *fake_dir;
static char name[64];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void on_term(int sig)
{
    (void)sig;
    got_term = 1;
}

static void log_event(const char *what)
{
    char path[512], line[160];
    int fd, n;

    snprintf(path, sizeof path, "%s/events.log", fake_dir);
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
        return;
    n = snprintf(line, sizeof line, "%s %d %s %llu\n", name, (int)getpid(), what,
                 (unsigned long long)now_ms());
    if (write(fd, line, (size_t)n) < 0) {
        /* a test will notice the missing line */
    }
    close(fd);
}

static void dump_state(void)
{
    char path[512], line[256];
    FILE *f, *st;
    DIR *d;
    struct dirent *e;

    snprintf(path, sizeof path, "%s/%s.dump", fake_dir, name);
    f = fopen(path, "w");
    if (!f)
        return;
    d = opendir("/proc/self/fd");
    if (d) {
        int dfd = dirfd(d), self = fileno(f); /* not the directory scan, nor this report */
        while ((e = readdir(d)) != NULL) {
            int fd = atoi(e->d_name);
            if (e->d_name[0] != '.' && fd != dfd && fd != self)
                fprintf(f, "fd %d\n", fd);
        }
        closedir(d);
    }
    st = fopen("/proc/self/status", "r");
    if (st) {
        while (fgets(line, sizeof line, st))
            if (strncmp(line, "SigBlk:", 7) == 0 || strncmp(line, "SigIgn:", 7) == 0)
                fputs(line, f);
        fclose(st);
    }
    fclose(f);
}

static mode read_mode(void)
{
    mode m;
    char path[512], line[160];
    FILE *f;

    memset(&m, 0, sizeof m);
    m.hb_ms = 50;
    snprintf(path, sizeof path, "%s/%s.mode", fake_dir, name);
    f = fopen(path, "r");
    if (!f)
        return m;
    while (fgets(line, sizeof line, f)) {
        long a = 0;
        int b = 0;
        if (sscanf(line, "hb-ms %ld", &a) == 1) m.hb_ms = a > 0 ? a : 50;
        else if (sscanf(line, "exit-after %ld %d", &a, &b) == 2) { m.exit_after_ms = a; m.after_code = b; }
        else if (sscanf(line, "exit %d", &b) == 1) { m.have_exit = true; m.exit_code = b; }
        else if (sscanf(line, "crash-after %ld", &a) == 1) m.crash_after_ms = a;
        else if (sscanf(line, "hang-after %ld", &a) == 1) m.hang_after_ms = a;
        else if (sscanf(line, "term-delay %ld", &a) == 1) m.term_delay_ms = a;
        else if (strncmp(line, "crash", 5) == 0) m.crash = true;
        else if (strncmp(line, "silent", 6) == 0) m.silent = true;
        else if (strncmp(line, "ignore-term", 11) == 0) m.ignore_term = true;
        else if (strncmp(line, "flood", 5) == 0) m.flood = true;
        else if (strncmp(line, "garbage", 7) == 0) m.garbage = true;
        else if (strncmp(line, "dump", 4) == 0) m.dump = true;
        else if (strncmp(line, "holdpipe", 8) == 0) m.holdpipe = true;
    }
    fclose(f);
    return m;
}

/* One heartbeat. EPIPE means the supervisor is gone: exit like the real daemons do. */
static void beat(int fd, const mode *m)
{
    char buf[512];
    size_t n = m->flood ? sizeof buf : 1;

    memset(buf, m->garbage ? 0xA5 : 'h', sizeof buf);
    if (m->garbage)
        for (size_t i = 0; i < n; i++)
            buf[i] = (char)rand();
    if (write(fd, buf, n) < 0 && errno != EAGAIN && errno != EINTR)
        _exit(1);
}

int main(int argc, char **argv)
{
    int hb_fd = -1;
    mode m;
    uint64_t start;
    char *base;

    base = strdup(argv[0]);
    snprintf(name, sizeof name, "%s", basename(base));
    free(base);
    fake_dir = getenv("BOUQUET_FAKE_DIR");
    if (!fake_dir)
        return 3;
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], "--hb-fd") == 0)
            hb_fd = atoi(argv[i + 1]);
    if (hb_fd < 0)
        return 3; /* same convention as the real daemons: bad usage */

    m = read_mode();
    log_event("START");
    if (m.dump)
        dump_state();
    if (m.holdpipe && fork() == 0) {
        poll(NULL, 0, 3000);
        _exit(0);
    }
    if (m.crash)
        raise(SIGSEGV);
    if (m.have_exit)
        return m.exit_code;

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = m.ignore_term ? SIG_IGN : on_term;
        sigaction(SIGTERM, &sa, NULL);
    }
    {
        int fl = fcntl(hb_fd, F_GETFL);
        if (fl >= 0)
            fcntl(hb_fd, F_SETFL, fl | O_NONBLOCK);
    }

    start = now_ms();
    for (;;) {
        uint64_t up = now_ms() - start;

        if (got_term) {
            log_event("TERM");
            if (m.term_delay_ms > 0)
                poll(NULL, 0, (int)m.term_delay_ms);
            return 0;
        }
        if (m.exit_after_ms > 0 && up >= (uint64_t)m.exit_after_ms)
            return m.after_code;
        if (m.crash_after_ms > 0 && up >= (uint64_t)m.crash_after_ms)
            raise(SIGSEGV);
        if (!m.silent && !(m.hang_after_ms > 0 && up >= (uint64_t)m.hang_after_ms))
            beat(hb_fd, &m);
        poll(NULL, 0, (int)m.hb_ms);
    }
}
