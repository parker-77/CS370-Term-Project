/*
 * bouquetd: the supervisor. Linux only.
 *
 * Starts logd, logicd, scaled, pird and alarmd, each with its own heartbeat
 * pipe, and keeps them running: a child that exits is restarted with backoff
 * (restart.c), a child that goes silent is killed and restarted, and a child
 * that keeps failing goes OFFLINE. It tells systemd (sd_notify) when it is ready,
 * that it is alive (watchdog) and what state the children are in.
 *
 * bouquetd never touches the data sockets: each server binds its own and each
 * client retries. It logs to stderr (journald), never through logd.
 *
 * Exit codes: 0 clean SIGTERM/SIGINT, 1 fatal setup error, 3 bad usage.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-daemon.h>
#include <time.h>
#include <unistd.h>

#include "../common/daemon.h"
#include "child.h"
#include "restart.h"

#define EXIT_OK    0
#define EXIT_FATAL 1
#define EXIT_USAGE 3

#define POLL_CAP_MS     1000  /* never sleep longer, whatever the timers say */
#define KILL_REAP_MS    5000  /* after SIGKILL, wait this long for the kernel before giving up */
#define HB_READ_MAX     256   /* heartbeat bytes read per child per wakeup */

typedef struct {
    sup_paths    paths;
    bool         only[CH_COUNT];
    bool         have_only;
    restart_cfg  rcfg;
    uint32_t     hb_timeout_ms;
    uint32_t     start_grace_ms;
    uint32_t     stop_timeout_ms;
    uint32_t     ready_grace_ms;
    uint32_t     heartbeat_log_ms;
} options;

typedef enum {
    ST_OFF,       /* not supervised (--only) */
    ST_STARTING,  /* spawned, no heartbeat yet */
    ST_RUNNING,   /* heartbeating */
    ST_BACKOFF,   /* waiting to restart */
    ST_OFFLINE,   /* given up for now; one retry per offline_retry_ms */
} cstate;

typedef struct {
    child_id      id;
    cstate        state;
    pid_t         pid;          /* > 0 only in STARTING/RUNNING, and until reaped */
    int           hb_rd;        /* -1 when closed */
    uint64_t      started_ms;
    uint64_t      last_hb_ms;
    uint64_t      timer_ms;     /* BACKOFF / OFFLINE: when to start again */
    bool          killed;       /* we sent SIGKILL; waiting for SIGCHLD */
    bool          stable_done;  /* restart_on_stable already applied to this run */
    bool          ever_up;
    uint32_t      restarts;     /* failures since bouquetd started, for the heartbeat log */
    restart_state rs;
} slot;

typedef struct {
    int      sigfd;
    slot     c[CH_COUNT];
    bool     stopping;
    bool     ready_sent;
    uint64_t ready_deadline_ms;
    uint64_t wd_period_ms;      /* 0 = no watchdog */
    uint64_t wd_next_ms;
    uint64_t start_ms;
    uint64_t next_beat_ms;      /* 0 = not yet ready, no heartbeat log */
    char     last_status[256];
} sup;

static const options *opt; /* read-only after startup; avoids threading it through every call */

static void say(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void say(const char *level, const char *fmt, ...)
{
    char prefix[32];
    va_list ap;

    snprintf(prefix, sizeof prefix, "%s supervisor", level);
    va_start(ap, fmt);
    daemon_vsay(prefix, fmt, ap); /* one write(): never interleaves with a child's line */
    va_end(ap);
}

static const char *state_text(cstate s)
{
    switch (s) {
    case ST_STARTING: return "starting";
    case ST_RUNNING:  return "up";
    case ST_BACKOFF:  return "restarting";
    case ST_OFFLINE:  return "OFFLINE";
    case ST_OFF:      break;
    }
    return "off";
}

/* ---- systemd ------------------------------------------------------------ */

/* "logd up, logicd starting, pird OFFLINE"; sent only when it changes. */
static void notify_status(sup *s)
{
    char text[sizeof s->last_status];
    size_t n = 0;

    for (int i = 0; i < CH_COUNT; i++) {
        const slot *c = &s->c[i];
        int w;
        if (c->state == ST_OFF)
            continue;
        w = snprintf(text + n, sizeof text - n, "%s%s %s", n ? ", " : "", child_name(c->id),
                     state_text(c->state));
        if (w < 0 || (size_t)w >= sizeof text - n)
            break;
        n += (size_t)w;
    }
    if (n == 0)
        snprintf(text, sizeof text, "no children");
    if (strcmp(text, s->last_status) == 0)
        return;
    snprintf(s->last_status, sizeof s->last_status, "%s", text);
    char msg[sizeof text + 8];
    snprintf(msg, sizeof msg, "STATUS=%s", text);
    sd_notify(0, msg);
}

/* VmRSS of a process in kB from /proc/<pid>/status. 0, or -1 if it cannot be read. */
static int read_rss_kb(pid_t pid, unsigned long long *kb)
{
    char path[64], line[128];
    FILE *f;
    int rc = -1;

    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    f = fopen(path, "re");
    if (!f)
        return -1;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "VmRSS: %llu kB", kb) == 1) {
            rc = 0;
            break;
        }
    }
    if (fclose(f) != 0)
        rc = -1;
    return rc;
}

static void rss_text(pid_t pid, char *buf, size_t n)
{
    unsigned long long kb;

    if (read_rss_kb(pid, &kb) == 0)
        snprintf(buf, n, "%llu kB", kb);
    else
        snprintf(buf, n, "?");
}

/* One line per process: liveness, uptime, RSS, restarts (Design.md row 19). */
static void log_heartbeat(const sup *s, uint64_t now)
{
    char rss[32];

    rss_text(getpid(), rss, sizeof rss);
    say("INFO", "heartbeat: bouquetd pid %d up for %llu s, rss %s", (int)getpid(),
        (unsigned long long)((now - s->start_ms) / 1000), rss);
    for (int i = 0; i < CH_COUNT; i++) {
        const slot *c = &s->c[i];

        if (c->state == ST_OFF)
            continue;
        if (c->state == ST_STARTING || c->state == ST_RUNNING) {
            rss_text(c->pid, rss, sizeof rss);
            say("INFO", "heartbeat: %s pid %d %s for %llu s, last beat %.1f s ago, rss %s, restarts %u",
                child_name(c->id), (int)c->pid, state_text(c->state),
                (unsigned long long)((now - c->started_ms) / 1000),
                (double)(now - c->last_hb_ms) / 1000.0, rss, c->restarts);
        } else {
            say("INFO", "heartbeat: %s %s, restarts %u", child_name(c->id), state_text(c->state),
                c->restarts);
        }
    }
}

/* The timestamped startup line: once, when READY goes to systemd. */
static void log_startup(const sup *s, uint64_t now)
{
    char wall[64] = "unknown", kids[256] = "";
    size_t n = 0;
    time_t t = time(NULL);
    struct tm tm;

    if (t != (time_t)-1 && localtime_r(&t, &tm) && strftime(wall, sizeof wall, "%F %T %z", &tm) == 0)
        snprintf(wall, sizeof wall, "unknown");
    for (int i = 0; i < CH_COUNT; i++) {
        const slot *c = &s->c[i];
        int w;

        if (c->state == ST_OFF)
            continue;
        if (c->pid > 0)
            w = snprintf(kids + n, sizeof kids - n, "%s%s pid %d %s", n ? ", " : "",
                         child_name(c->id), (int)c->pid, state_text(c->state));
        else
            w = snprintf(kids + n, sizeof kids - n, "%s%s %s", n ? ", " : "", child_name(c->id),
                         state_text(c->state));
        if (w < 0 || (size_t)w >= sizeof kids - n)
            break;
        n += (size_t)w;
    }
    say("INFO", "startup: ready %.1f s after start, wall %s; %s",
        (double)(now - s->start_ms) / 1000.0, wall, kids);
}

static void tick_heartbeat(sup *s, uint64_t now)
{
    if (s->next_beat_ms == 0 || now < s->next_beat_ms)
        return;
    log_heartbeat(s, now);
    s->next_beat_ms = now + opt->heartbeat_log_ms;
}

static void check_ready(sup *s, uint64_t now)
{
    bool all = true;

    if (s->ready_sent)
        return;
    for (int i = CH_LOGD; i <= CH_LOGICD; i++)
        if (s->c[i].state != ST_OFF && !s->c[i].ever_up)
            all = false;
    if (!all && now < s->ready_deadline_ms)
        return;
    s->ready_sent = true;
    if (!all)
        say("WARN", "ready grace over with %s", s->last_status);
    say("INFO", "ready");
    sd_notify(0, "READY=1");
    log_startup(s, now);
    log_heartbeat(s, now); /* the baseline; then one every heartbeat_log_ms */
    s->next_beat_ms = now + opt->heartbeat_log_ms;
}

static void tick_watchdog(sup *s, uint64_t now)
{
    if (s->wd_period_ms == 0 || now < s->wd_next_ms)
        return;
    sd_notify(0, "WATCHDOG=1");
    s->wd_next_ms = now + s->wd_period_ms;
}

/* ---- children ----------------------------------------------------------- */

static void close_hb(slot *c)
{
    if (c->hb_rd >= 0) {
        close(c->hb_rd);
        c->hb_rd = -1;
    }
}

/* The child ran from c->started_ms and has just failed (or could not start). */
static void enter_failure(slot *c, uint64_t now, bool config_error)
{
    restart_decision d = restart_on_failure(&c->rs, &opt->rcfg, now, now - c->started_ms,
                                            config_error);

    c->pid = 0;
    c->killed = false;
    c->restarts++;
    close_hb(c);
    c->timer_ms = now + d.delay_ms;
    if (d.kind == RESTART_OFFLINE) {
        c->state = ST_OFFLINE;
        if (config_error)
            say("ERROR", "%s: bad usage or configuration, OFFLINE, retry %u ms",
                child_name(c->id), d.delay_ms);
        else
            say("ERROR", "%s: %u restarts in %llu ms -> OFFLINE, retry %u ms", child_name(c->id),
                d.recent, (unsigned long long)opt->rcfg.storm_window_ms, d.delay_ms);
    } else {
        c->state = ST_BACKOFF;
        say("WARN", "%s: restart %u/%u in %u ms", child_name(c->id), d.recent,
            opt->rcfg.storm_max, d.delay_ms);
    }
}

static void start_slot(slot *c, uint64_t now)
{
    int fds[2];
    child_cmd cmd;
    pid_t pid = 0;

    c->started_ms = now;
    c->last_hb_ms = now;
    c->killed = false;
    c->stable_done = false;
    if (child_make_pipe(fds) != 0) {
        say("ERROR", "%s: cannot create heartbeat pipe: %s", child_name(c->id), strerror(errno));
        enter_failure(c, now, false);
        return;
    }
    if (child_build_cmd(&opt->paths, c->id, fds[1], &cmd) != 0) {
        say("ERROR", "%s: command line too long", child_name(c->id));
        close(fds[0]);
        close(fds[1]);
        enter_failure(c, now, true);
        return;
    }
    if (child_spawn(&cmd, fds[1], &pid) != 0) {
        int e = errno;
        say("ERROR", "%s: cannot start %s: %s", child_name(c->id), cmd.strs[0], strerror(e));
        close(fds[0]);
        close(fds[1]);
        /* a missing or non-executable binary will not fix itself by retrying fast */
        enter_failure(c, now, e == ENOENT || e == EACCES || e == ENOEXEC);
        return;
    }
    close(fds[1]); /* the child holds the only write end */
    c->hb_rd = fds[0];
    c->pid = pid;
    c->state = ST_STARTING;
    say("INFO", "%s pid %d started", child_name(c->id), (int)pid);
}

/* SIGCHLD said child c is gone. */
static void on_exit_status(sup *s, slot *c, int status, uint64_t now)
{
    char how[96];

    child_describe_status(status, how, sizeof how);
    if (s->stopping) {
        say("INFO", "%s pid %d stopped (%s)", child_name(c->id), (int)c->pid, how);
        c->pid = 0;
        close_hb(c);
        c->state = ST_OFF;
        return;
    }
    say("WARN", "%s pid %d %s", child_name(c->id), (int)c->pid, how);
    enter_failure(c, now, child_status_is_config_error(status));
}

static void reap(sup *s, uint64_t now)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        slot *c = NULL;

        if (pid < 0 && errno == EINTR)
            continue;
        if (pid <= 0)
            return;
        for (int i = 0; i < CH_COUNT; i++)
            if (s->c[i].pid == pid)
                c = &s->c[i];
        if (c)
            on_exit_status(s, c, status, now);
        else
            say("WARN", "reaped unknown pid %d", (int)pid);
    }
}

static void kill_hung(slot *c, const char *why, uint64_t silent_ms)
{
    say("WARN", "%s pid %d %s (%llu ms), SIGKILL + restart", child_name(c->id), (int)c->pid, why,
        (unsigned long long)silent_ms);
    if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)
        say("ERROR", "%s: kill: %s", child_name(c->id), strerror(errno));
    c->killed = true; /* the normal SIGCHLD path reaps it and restarts */
}

/* Heartbeat bytes are only counted, never interpreted: any byte means "alive". */
static void drain_hb(slot *c, uint64_t now)
{
    char buf[HB_READ_MAX];
    ssize_t n = read(c->hb_rd, buf, sizeof buf);

    if (n > 0) {
        c->last_hb_ms = now;
        if (c->state == ST_STARTING) {
            c->state = ST_RUNNING;
            c->ever_up = true;
            say("INFO", "%s pid %d up", child_name(c->id), (int)c->pid);
        }
    } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
        /* closed (or broken): not a hang by itself; SIGCHLD reports a death, the
         * timeout catches a live child that stopped beating */
        close_hb(c);
    }
}

static void check_timers(sup *s, uint64_t now)
{
    for (int i = 0; i < CH_COUNT; i++) {
        slot *c = &s->c[i];

        switch (c->state) {
        case ST_STARTING:
            if (!c->killed && now - c->started_ms >= opt->start_grace_ms)
                kill_hung(c, "no first heartbeat in", now - c->started_ms);
            break;
        case ST_RUNNING:
            if (!c->killed && now - c->last_hb_ms >= opt->hb_timeout_ms)
                kill_hung(c, "silent", now - c->last_hb_ms);
            if (!c->stable_done && now - c->started_ms >= opt->rcfg.stable_ms) {
                c->stable_done = true;
                restart_on_stable(&c->rs);
            }
            break;
        case ST_BACKOFF:
        case ST_OFFLINE:
            if (now >= c->timer_ms)
                start_slot(c, now);
            break;
        case ST_OFF:
            break;
        }
    }
}

static uint64_t earliest(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* Milliseconds until the next timer needs service. */
static int poll_timeout(const sup *s, uint64_t now)
{
    uint64_t next = now + POLL_CAP_MS;

    for (int i = 0; i < CH_COUNT; i++) {
        const slot *c = &s->c[i];
        switch (c->state) {
        case ST_STARTING:
            if (!c->killed)
                next = earliest(next, c->started_ms + opt->start_grace_ms);
            break;
        case ST_RUNNING:
            if (!c->killed)
                next = earliest(next, c->last_hb_ms + opt->hb_timeout_ms);
            if (!c->stable_done)
                next = earliest(next, c->started_ms + opt->rcfg.stable_ms);
            break;
        case ST_BACKOFF:
        case ST_OFFLINE:
            next = earliest(next, c->timer_ms);
            break;
        case ST_OFF:
            break;
        }
    }
    if (s->wd_period_ms)
        next = earliest(next, s->wd_next_ms);
    if (!s->ready_sent)
        next = earliest(next, s->ready_deadline_ms);
    return next > now ? (int)(next - now) : 0;
}

/* ---- signals ------------------------------------------------------------ */

static int make_signalfd(void)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
        say("ERROR", "sigprocmask: %s", strerror(errno));
        return -1;
    }
    int fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0)
        say("ERROR", "signalfd: %s", strerror(errno));
    return fd;
}

/* Reads every pending signal. Sets *chld; marks stopping on SIGTERM/SIGINT. */
static void read_signals(sup *s, bool *chld)
{
    struct signalfd_siginfo si;

    while (read(s->sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGCHLD) {
            *chld = true;
        } else if (!s->stopping) {
            say("INFO", "signal %u, stopping", si.ssi_signo);
            s->stopping = true;
        }
    }
}

/* ---- shutdown ----------------------------------------------------------- */

/*
 * SIGTERM, wait, SIGKILL; returns only when the child is reaped. A child the
 * kernel will not release (stuck in D state) is never abandoned: we stop the
 * watchdog pings and keep waiting, so systemd's watchdog or stop timeout takes
 * over the whole cgroup instead of bouquetd exiting with the child still alive.
 */
static void stop_one(sup *s, slot *c)
{
    uint64_t now = daemon_now_ms();
    uint64_t deadline = now + opt->stop_timeout_ms;
    bool killed = false;
    bool wedged = false;

    say("INFO", "stopping %s pid %d", child_name(c->id), (int)c->pid);
    if (kill(c->pid, SIGTERM) != 0 && errno != ESRCH)
        say("ERROR", "%s: kill: %s", child_name(c->id), strerror(errno));
    while (c->pid > 0) {
        struct pollfd pf = { .fd = s->sigfd, .events = POLLIN };
        bool chld = false;

        now = daemon_now_ms();
        if (!wedged)
            tick_watchdog(s, now);
        if (!wedged && now >= deadline) {
            if (killed) {
                say("ERROR", "%s pid %d will not die after SIGKILL, waiting; systemd will take over",
                    child_name(c->id), (int)c->pid);
                wedged = true;
            } else {
                say("WARN", "%s pid %d ignored SIGTERM for %u ms, SIGKILL", child_name(c->id),
                    (int)c->pid, opt->stop_timeout_ms);
                if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)
                    say("ERROR", "%s: kill: %s", child_name(c->id), strerror(errno));
                killed = true;
                deadline = now + KILL_REAP_MS;
            }
        }
        if (poll(&pf, 1, 100) > 0)
            read_signals(s, &chld);
        reap(s, daemon_now_ms());
    }
    close_hb(c);
    c->state = ST_OFF;
}

/* Reverse start order: sensors and alarm first, logicd (drains its acks), then logd. */
static void stop_all(sup *s)
{
    sd_notify(0, "STOPPING=1");
    for (int i = CH_COUNT - 1; i >= 0; i--) {
        slot *c = &s->c[i];
        if (c->pid > 0)
            stop_one(s, c);
        else if (c->state != ST_OFF) {
            close_hb(c);
            c->state = ST_OFF;
        }
    }
}

/* ---- main loop ---------------------------------------------------------- */

static void sup_init(sup *s)
{
    uint64_t now = daemon_now_ms();
    uint64_t usec = 0;

    memset(s, 0, sizeof *s);
    s->sigfd = -1;
    s->start_ms = now;
    s->ready_deadline_ms = now + opt->ready_grace_ms;
    if (sd_watchdog_enabled(0, &usec) > 0 && usec >= 2000) {
        s->wd_period_ms = usec / 2000;
        s->wd_next_ms = now; /* first ping right away */
    }
    for (int i = 0; i < CH_COUNT; i++) {
        slot *c = &s->c[i];
        c->id = (child_id)i;
        c->hb_rd = -1;
        c->state = (!opt->have_only || opt->only[i]) ? ST_BACKOFF : ST_OFF;
        c->timer_ms = now; /* BACKOFF with an expired timer = start now, in order */
        restart_init(&c->rs);
    }
}

static int serve(sup *s)
{
    for (;;) {
        struct pollfd pf[1 + CH_COUNT];
        int owner[1 + CH_COUNT];
        int np = 0;
        bool chld = false;
        uint64_t now = daemon_now_ms();

        pf[np] = (struct pollfd){ .fd = s->sigfd, .events = POLLIN };
        owner[np++] = -1;
        for (int i = 0; i < CH_COUNT; i++) {
            if (s->c[i].hb_rd >= 0) {
                pf[np] = (struct pollfd){ .fd = s->c[i].hb_rd, .events = POLLIN };
                owner[np++] = i;
            }
        }
        if (poll(pf, (nfds_t)np, poll_timeout(s, now)) < 0 && errno != EINTR) {
            say("ERROR", "poll: %s", strerror(errno));
            return EXIT_FATAL;
        }
        now = daemon_now_ms();
        for (int k = 0; k < np; k++) {
            if (!pf[k].revents)
                continue;
            if (owner[k] < 0)
                read_signals(s, &chld);
            else if (s->c[owner[k]].hb_rd == pf[k].fd)
                drain_hb(&s->c[owner[k]], now);
        }
        if (s->stopping)
            return EXIT_OK;
        if (chld)
            reap(s, now);
        check_timers(s, now);
        check_ready(s, now);
        tick_watchdog(s, now);
        tick_heartbeat(s, now);
        notify_status(s);
    }
}

static int run(void)
{
    sup s;
    int code;
    struct stat st;

    sup_init(&s);
    if (mkdir(opt->paths.rundir, 0755) != 0 && errno != EEXIST) {
        say("ERROR", "mkdir %s: %s", opt->paths.rundir, strerror(errno));
        return EXIT_FATAL;
    }
    if (stat(opt->paths.rundir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        say("ERROR", "%s is not a directory", opt->paths.rundir);
        return EXIT_FATAL;
    }
    s.sigfd = make_signalfd();
    if (s.sigfd < 0)
        return EXIT_FATAL;

    code = serve(&s);
    stop_all(&s);
    close(s.sigfd);
    return code;
}

/* ---- command line ------------------------------------------------------- */

static int usage(void)
{
    fputs("usage: bouquetd [--bindir D] [--rundir D] [--datadir D] [--only a,b,..]\n"
          "                [--bin NAME=PATH] [--hb-timeout-ms N] [--start-grace-ms N]\n"
          "                [--backoff-base-ms N] [--backoff-cap-ms N] [--storm-max N]\n"
          "                [--storm-window-ms N] [--offline-retry-ms N] [--stable-ms N]\n"
          "                [--stop-timeout-ms N] [--ready-grace-ms N]\n"
          "                [--heartbeat-log-ms N]\n",
          stderr);
    return EXIT_USAGE;
}

static bool set_path(char *dst, const char *src)
{
    if (strlen(src) >= CHILD_PATH_MAX)
        return false;
    snprintf(dst, CHILD_PATH_MAX, "%s", src);
    return true;
}

static bool parse_only(options *o, const char *list)
{
    char buf[128];
    char *tok, *save = NULL;

    if (strlen(list) >= sizeof buf)
        return false;
    snprintf(buf, sizeof buf, "%s", list);
    o->have_only = true;
    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        child_id id;
        if (!child_from_name(tok, &id))
            return false;
        o->only[id] = true;
    }
    return true;
}

static bool parse_bin(options *o, const char *spec)
{
    const char *eq = strchr(spec, '=');
    char name[32];
    child_id id;

    if (!eq || (size_t)(eq - spec) >= sizeof name)
        return false;
    memcpy(name, spec, (size_t)(eq - spec));
    name[eq - spec] = '\0';
    return child_from_name(name, &id) && set_path(o->paths.bin_override[id], eq + 1);
}

/* A numeric flag; false if the text is not a number or is zero. */
static bool parse_ms(const char *text, uint64_t *out)
{
    return daemon_parse_u64(text, out) && *out > 0 && *out <= 0xFFFFFFFFu;
}

static bool parse_flag(options *o, const char *flag, const char *val)
{
    uint64_t n = 0;

    if (strcmp(flag, "--bindir") == 0)
        return set_path(o->paths.bindir, val);
    if (strcmp(flag, "--rundir") == 0)
        return set_path(o->paths.rundir, val);
    if (strcmp(flag, "--datadir") == 0)
        return set_path(o->paths.datadir, val);
    if (strcmp(flag, "--only") == 0)
        return parse_only(o, val);
    if (strcmp(flag, "--bin") == 0)
        return parse_bin(o, val);
    if (!parse_ms(val, &n))
        return false;
    if (strcmp(flag, "--hb-timeout-ms") == 0)
        o->hb_timeout_ms = (uint32_t)n;
    else if (strcmp(flag, "--start-grace-ms") == 0)
        o->start_grace_ms = (uint32_t)n;
    else if (strcmp(flag, "--backoff-base-ms") == 0)
        o->rcfg.base_ms = (uint32_t)n;
    else if (strcmp(flag, "--backoff-cap-ms") == 0)
        o->rcfg.cap_ms = (uint32_t)n;
    else if (strcmp(flag, "--storm-max") == 0)
        o->rcfg.storm_max = (uint32_t)n;
    else if (strcmp(flag, "--storm-window-ms") == 0)
        o->rcfg.storm_window_ms = n;
    else if (strcmp(flag, "--offline-retry-ms") == 0)
        o->rcfg.offline_retry_ms = (uint32_t)n;
    else if (strcmp(flag, "--stable-ms") == 0)
        o->rcfg.stable_ms = n;
    else if (strcmp(flag, "--stop-timeout-ms") == 0)
        o->stop_timeout_ms = (uint32_t)n;
    else if (strcmp(flag, "--ready-grace-ms") == 0)
        o->ready_grace_ms = (uint32_t)n;
    else if (strcmp(flag, "--heartbeat-log-ms") == 0)
        o->heartbeat_log_ms = (uint32_t)n;
    else
        return false;
    return true;
}

int main(int argc, char **argv)
{
    static options o;

    memset(&o, 0, sizeof o);
    snprintf(o.paths.bindir, sizeof o.paths.bindir, "%s", "/usr/local/bin");
    snprintf(o.paths.rundir, sizeof o.paths.rundir, "%s", "/run/bouquet");
    snprintf(o.paths.datadir, sizeof o.paths.datadir, "%s", "/var/lib/bouquet");
    o.rcfg = restart_cfg_default();
    o.hb_timeout_ms = SUP_HB_TIMEOUT_MS;
    o.start_grace_ms = SUP_START_GRACE_MS;
    o.stop_timeout_ms = SUP_STOP_TIMEOUT_MS;
    o.ready_grace_ms = SUP_READY_GRACE_MS;
    o.heartbeat_log_ms = SUP_HEARTBEAT_LOG_MS;

    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc || !parse_flag(&o, argv[i], argv[i + 1]))
            return usage();
    }
    if (!restart_cfg_valid(&o.rcfg)) {
        say("ERROR", "invalid restart configuration");
        return EXIT_USAGE;
    }
    opt = &o;
    return run();
}
