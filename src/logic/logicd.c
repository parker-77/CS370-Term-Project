/*
 * logicd: matches takes to deposits and decides PAID / UNPAID / UNKNOWN / DONATION.
 * Linux only.
 *
 * pird and scaled connect to this process's SOCK_SEQPACKET socket and send
 * sensor_msg datagrams (src/ipc/msg.h). Every reading is forwarded to logd as an
 * event and fed to the decision core (logic.c); every verdict goes to logd as a
 * decision that is kept until logd acknowledges it (logclient.c).
 *
 * A sensor in doubt is never theft: a sensor that has not connected, whose
 * connection dropped, or that reported a fault is marked faulted in the core,
 * so any take whose window it overlaps ends UNKNOWN, not UNPAID. Both sensors
 * are event-driven and can be silent for hours, so a sensor is trusted when it
 * sends SM_SENSOR_OK after connecting (or any reading).
 *
 * Exit codes: 0 clean SIGTERM/SIGINT, 1 fatal error (or decisions left
 *             unacknowledged at shutdown), 3 bad usage.
 *
 * Not yet: state.bin (open payment windows are lost if logicd dies), the
 * alarm output to alarmd, bouquet.conf parsing.
 */
#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../ipc/msg.h"
#include "../log/logclient.h"
#include "logic.h"
#include "logicd_config.h"

#define EXIT_OK    0
#define EXIT_FATAL 1
#define EXIT_USAGE 3

typedef struct {
    const char *sock;
    const char *logd_sock;
    int         hb_fd;
    uint64_t    window_ms;
    uint64_t    pre_window_ms;
    int32_t     min_take_grams;
} options;

typedef struct {
    int      fd;
    int      src;   /* sm_source once HELLO arrives, -1 before */
    bool     seen;  /* a reading has arrived on this connection */
    bool     parked; /* hung up with a backlog while logd is backed up: not polled */
    uint32_t last_seq;
} conn;

typedef struct {
    log_type type;
    uint64_t t_ns;
    int32_t  grams;
} pending_verdict;

typedef struct {
    int             listener;
    int             sigfd;
    conn            conns[LOGICD_MAX_CONNS];
    logclient       lc;
    logic_state     ls;
    pending_verdict pend[LOGICD_PENDING_MAX];
    int             n_pend;
    bool            stale[SM_SRC_COUNT];          /* no reading since (re)connect */
    bool            explicit_fault[SM_SRC_COUNT]; /* the sensor said it is failing */
    int32_t         fault_reason[SM_SRC_COUNT];
    bool            faulted[SM_SRC_COUNT];        /* what the core currently believes */
    uint64_t        bad_msgs, stale_msgs, lost_msgs;
} session;

static int hb_fd = -1;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("logicd: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t now_ms(void)
{
    return now_ns() / 1000000u;
}

static uint32_t wall_s(void)
{
    return (uint32_t)time(NULL);
}

/* One byte to the supervisor's pipe. A closed pipe means the supervisor is gone. */
static void heartbeat(void)
{
    if (hb_fd < 0)
        return;
    for (;;) {
        ssize_t n = write(hb_fd, "h", 1);
        if (n == 1)
            return;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return; /* supervisor is slow, not gone */
        say("heartbeat pipe: %s, exiting", strerror(errno));
        _exit(EXIT_FATAL);
    }
}

static logic_source core_source(int src)
{
    return src == SM_SRC_PIRD ? LOGIC_SRC_BEAM : LOGIC_SRC_SCALE;
}

static log_type verdict_type(logic_verdict_kind k)
{
    switch (k) {
    case LOGIC_PAID:     return LOG_T_PAID;
    case LOGIC_UNPAID:   return LOG_T_UNPAID;
    case LOGIC_UNKNOWN:  return LOG_T_UNKNOWN;
    case LOGIC_DONATION: return LOG_T_DONATION;
    }
    return LOG_T_UNKNOWN; /* never theft by accident */
}

/* ---- verdicts -> logd ---------------------------------------------------- */

static void flush_pending(session *ss)
{
    int sent = 0;

    while (sent < ss->n_pend) {
        const pending_verdict *v = &ss->pend[sent];
        if (logclient_send_decision(&ss->lc, now_ms(), v->type, v->t_ns, v->grams,
                                    wall_s()) != 0)
            break; /* logd has LOG_MAX_UNACKED outstanding: wait for an ACK */
        sent++;
    }
    if (sent > 0) {
        ss->n_pend -= sent;
        memmove(ss->pend, ss->pend + sent, (size_t)ss->n_pend * sizeof ss->pend[0]);
    }
}

/*
 * No sensor is read while verdicts are pending, so the queue holds at most what
 * the core's tables held when reading stopped plus one message's verdicts.
 */
_Static_assert(LOGICD_PENDING_MAX >= 2 * LOGIC_MAX_ACTIONS,
               "pending queue must hold a full table flush plus one message's verdicts");

static void queue_verdicts(session *ss, const logic_actions *a)
{
    for (int i = 0; i < a->n; i++) {
        assert(ss->n_pend < LOGICD_PENDING_MAX);
        ss->pend[ss->n_pend++] = (pending_verdict){
            .type = verdict_type(a->v[i].kind),
            .t_ns = a->v[i].t_ns,
            .grams = a->v[i].grams,
        };
    }
    flush_pending(ss);
}

static void log_event(session *ss, log_type t, uint64_t t_ns, int32_t value)
{
    logclient_send_event(&ss->lc, now_ms(), t, t_ns, value, wall_s());
}

/* ---- sensor health ------------------------------------------------------- */

/* Bring the core's view of one sensor in line with what we know about it. */
static void update_fault(session *ss, int src)
{
    bool want = ss->stale[src] || ss->explicit_fault[src];

    if (want == ss->faulted[src])
        return;
    ss->faulted[src] = want;
    if (want) {
        int32_t reason = ss->explicit_fault[src] ? ss->fault_reason[src]
                                                 : LOGICD_FAULT_DISCONNECT;
        logic_sensor_fault(&ss->ls, core_source(src));
        log_event(ss, LOG_T_SENSOR_FAULT, now_ns(), reason);
        say("sensor %d faulted (reason %d): takes in its window end UNKNOWN", src, reason);
    } else {
        logic_sensor_ok(&ss->ls, core_source(src));
        log_event(ss, LOG_T_SENSOR_OK, now_ns(), src);
        say("sensor %d healthy", src);
    }
}

static void close_conn(session *ss, conn *c)
{
    int src = c->src;

    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->src = -1;
    c->seen = false;
    if (src >= 0) {
        ss->stale[src] = true; /* connection lost: in doubt until the next reading */
        update_fault(ss, src);
    }
}

/* ---- sensor messages ----------------------------------------------------- */

typedef enum { MSG_KEEP, MSG_CLOSE } msg_result;

static msg_result on_hello(session *ss, conn *c, const sensor_msg *m)
{
    int src = m->value;

    if (c->src >= 0)
        return MSG_CLOSE; /* HELLO twice on one connection */
    for (int i = 0; i < LOGICD_MAX_CONNS; i++) {
        conn *o = &ss->conns[i];
        if (o != c && o->fd >= 0 && o->src == src) {
            say("sensor %d reconnected: old connection replaced", src);
            close_conn(ss, o);
        }
    }
    c->src = src;
    c->seen = false;
    ss->stale[src] = true;
    update_fault(ss, src);
    return MSG_KEEP;
}

static msg_result on_reading(session *ss, conn *c, const sensor_msg *m)
{
    int src = c->src;
    logic_actions a;

    if (c->seen && m->seq <= c->last_seq) {
        ss->stale_msgs++; /* duplicate or out of order: drop */
        return MSG_KEEP;
    }
    if (c->seen && m->seq > c->last_seq + 1) {
        ss->lost_msgs += m->seq - c->last_seq - 1;
        say("sensor %d: seq %u -> %u, %u lost", src, (unsigned)c->last_seq,
            (unsigned)m->seq, (unsigned)(m->seq - c->last_seq - 1));
    }
    c->seen = true;
    c->last_seq = m->seq;

    /*
     * Expire windows up to this event's own time first, so a backlog of old
     * readings is judged in order instead of piling into the take table.
     * Clamped to now: a sensor with a wrong clock cannot force early verdicts.
     */
    logic_tick(&ss->ls, m->mono_ns < now_ns() ? m->mono_ns : now_ns(), &a);
    queue_verdicts(ss, &a);

    ss->stale[src] = false;
    update_fault(ss, src);

    switch ((sm_type)m->type) {
    case SM_DEPOSIT:
        log_event(ss, LOG_T_DEPOSIT, m->mono_ns, m->value);
        logic_deposit(&ss->ls, m->mono_ns, &a);
        queue_verdicts(ss, &a);
        break;
    case SM_WEIGHT_DELTA:
        log_event(ss, LOG_T_WEIGHT_DELTA, m->mono_ns, m->value);
        logic_weight_delta(&ss->ls, m->mono_ns, m->value, &a);
        queue_verdicts(ss, &a);
        break;
    case SM_SENSOR_FAULT:
        ss->explicit_fault[src] = true;
        ss->fault_reason[src] = m->value;
        update_fault(ss, src);
        break;
    case SM_SENSOR_OK:
        ss->explicit_fault[src] = false;
        update_fault(ss, src); /* stale was already cleared above: OK also vouches for the sensor */
        break;
    case SM_HELLO:
        break; /* handled by on_hello */
    }
    return MSG_KEEP;
}

static msg_result on_message(session *ss, conn *c, const sensor_msg *m)
{
    if (!sm_valid(m)) {
        ss->bad_msgs++;
        return c->src < 0 ? MSG_CLOSE : MSG_KEEP; /* garbage before HELLO: not ours */
    }
    if (m->type == SM_HELLO)
        return on_hello(ss, c, m);
    if (c->src < 0)
        return MSG_CLOSE; /* a reading before HELLO */
    return on_reading(ss, c, m);
}

static void read_conn(session *ss, conn *c)
{
    /* logd is backed up while n_pend > 0: stop reading sensors until it catches up */
    for (int i = 0; i < LOGICD_MSGS_PER_WAKE && c->fd >= 0 && ss->n_pend == 0; i++) {
        sensor_msg m;
        ssize_t n = recv(c->fd, &m, sizeof m, MSG_DONTWAIT | MSG_TRUNC);

        if (n < 0 && errno == EINTR) {
            i--;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0) { /* EOF, reset or error: the sensor is gone */
            close_conn(ss, c);
            return;
        }
        if (n != (ssize_t)sizeof m) {
            ss->bad_msgs++;
            if (c->src < 0)
                close_conn(ss, c);
            continue;
        }
        if (on_message(ss, c, &m) == MSG_CLOSE) {
            close_conn(ss, c);
            return;
        }
    }
}

/*
 * A sensor woke poll while logd is backed up, so it is not read. If it hung up
 * with nothing queued it is closed now, so it is in doubt from this moment; if
 * a backlog is queued it is parked until logd catches up, so poll does not spin
 * on its hangup. Neither path produces a verdict.
 */
static void hold_conn(session *ss, conn *c)
{
    sensor_msg m;
    ssize_t n;

    do {
        n = recv(c->fd, &m, sizeof m, MSG_PEEK | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
        close_conn(ss, c);
    else
        c->parked = true;
}

static void accept_conn(session *ss)
{
    int fd = accept4(ss->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

    if (fd < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED)
            say("accept: %s", strerror(errno));
        return;
    }
    for (int i = 0; i < LOGICD_MAX_CONNS; i++) {
        if (ss->conns[i].fd < 0) {
            ss->conns[i] = (conn){ .fd = fd, .src = -1 };
            return;
        }
    }
    say("too many connections: refusing one");
    close(fd);
}

/* ---- sockets ------------------------------------------------------------- */

/* Binds and listens on fd. The caller closes fd on failure. */
static int bind_listener(int fd, const struct sockaddr_un *addr)
{
    if (unlink(addr->sun_path) != 0 && errno != ENOENT) {
        say("unlink %s: %s", addr->sun_path, strerror(errno));
        return -1;
    }
    if (bind(fd, (const struct sockaddr *)addr, sizeof *addr) != 0) {
        say("bind %s: %s", addr->sun_path, strerror(errno));
        return -1;
    }
    if (listen(fd, LOGICD_MAX_CONNS) != 0) {
        say("listen: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int make_listener(const char *path)
{
    struct sockaddr_un addr;
    int fd;

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        say("socket path too long: %s", path);
        return -1;
    }
    strcpy(addr.sun_path, path);
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        say("socket: %s", strerror(errno));
        return -1;
    }
    if (bind_listener(fd, &addr) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int make_signalfd(void)
{
    sigset_t mask;

    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0)
        return -1;
    signal(SIGPIPE, SIG_IGN);
    return signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
}

/* ---- main loop ----------------------------------------------------------- */

static void pump_logd(session *ss)
{
    logclient_tick(&ss->lc, now_ms());
    flush_pending(ss);
}

/* Milliseconds until the next thing logicd must do on its own. */
static int next_timeout_ms(const session *ss, uint64_t last_hb)
{
    uint64_t now = now_ns(), nowm = now_ms();
    uint64_t hb_due = last_hb + LOGICD_HEARTBEAT_MS;
    int64_t t = hb_due > nowm ? (int64_t)(hb_due - nowm) : 0;
    uint64_t dl = logic_next_deadline(&ss->ls);
    uint64_t wake = logclient_next_wakeup_ms(&ss->lc);

    if (dl != UINT64_MAX) {
        int64_t d = dl > now ? (int64_t)((dl - now + 999999u) / 1000000u) : 0;
        if (d < t)
            t = d;
    }
    if (wake != UINT64_MAX) {
        int64_t w = wake > nowm ? (int64_t)(wake - nowm) : 0;
        if (w < t)
            t = w;
    }
    return (int)t;
}

/* Waits for logd to acknowledge everything. Returns true if nothing is left unacked. */
static bool drain(session *ss)
{
    uint64_t end = now_ms() + LOGICD_DRAIN_MS;

    while (now_ms() < end && (ss->lc.n_unacked > 0 || ss->n_pend > 0)) {
        struct pollfd pf = { .fd = logclient_fd(&ss->lc), .events = POLLIN };

        pump_logd(ss);
        if (pf.fd >= 0 && poll(&pf, 1, 20) > 0)
            logclient_on_readable(&ss->lc, now_ms());
        else if (pf.fd < 0)
            poll(NULL, 0, 20);
        flush_pending(ss);
        heartbeat();
    }
    return ss->lc.n_unacked == 0 && ss->n_pend == 0;
}

static int serve(const options *o, session *ss)
{
    logic_config cfg = logic_default_config();
    uint64_t last_hb;

    if (o->window_ms)
        cfg.window_ns = o->window_ms * 1000000u;
    if (o->pre_window_ms != UINT64_MAX)
        cfg.pre_window_ns = o->pre_window_ms * 1000000u;
    if (o->min_take_grams)
        cfg.min_take_grams = o->min_take_grams;
    if (logic_init(&ss->ls, &cfg) != 0) {
        say("invalid window or threshold");
        return EXIT_USAGE;
    }
    for (int i = 0; i < SM_SRC_COUNT; i++) {
        /* Nothing has connected yet: both sensors are in doubt until they do. */
        ss->stale[i] = true;
        ss->faulted[i] = true;
        logic_sensor_fault(&ss->ls, core_source(i));
    }
    for (int i = 0; i < LOGICD_MAX_CONNS; i++)
        ss->conns[i] = (conn){ .fd = -1, .src = -1 };
    if (logclient_init(&ss->lc, o->logd_sock) != 0) {
        say("logd socket path too long: %s", o->logd_sock);
        return EXIT_USAGE;
    }

    ss->sigfd = make_signalfd();
    if (ss->sigfd < 0) {
        say("signalfd: %s", strerror(errno));
        return EXIT_FATAL;
    }
    heartbeat();
    ss->listener = make_listener(o->sock);
    if (ss->listener < 0)
        return EXIT_FATAL;
    say("up: listening on %s, logd at %s, window %llu ms", o->sock, o->logd_sock,
        (unsigned long long)(cfg.window_ns / 1000000u));
    last_hb = now_ms();
    heartbeat();

    for (;;) {
        struct pollfd pfd[3 + LOGICD_MAX_CONNS];
        int owner[3 + LOGICD_MAX_CONNS]; /* conn index per entry, -1 for the others */
        int npfd = 0;
        short sensor_events = ss->n_pend > 0 ? 0 : POLLIN; /* backpressure from logd */

        pfd[npfd] = (struct pollfd){ .fd = ss->sigfd, .events = POLLIN };
        owner[npfd++] = -1;
        pfd[npfd] = (struct pollfd){ .fd = ss->listener, .events = POLLIN };
        owner[npfd++] = -1;
        pfd[npfd] = (struct pollfd){ .fd = logclient_fd(&ss->lc), .events = POLLIN };
        owner[npfd++] = -1;
        for (int i = 0; i < LOGICD_MAX_CONNS; i++) {
            if (ss->n_pend == 0)
                ss->conns[i].parked = false;
            if (ss->conns[i].fd < 0 || ss->conns[i].parked)
                continue;
            pfd[npfd] = (struct pollfd){ .fd = ss->conns[i].fd, .events = sensor_events };
            owner[npfd++] = i;
        }

        if (poll(pfd, (nfds_t)npfd, next_timeout_ms(ss, last_hb)) < 0 && errno != EINTR) {
            say("poll: %s", strerror(errno));
            return EXIT_FATAL;
        }

        if (pfd[0].revents & POLLIN) {
            struct signalfd_siginfo si;
            if (read(ss->sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
                say("signal %u: shutting down", (unsigned)si.ssi_signo);
                bool clean = drain(ss);
                if (!clean)
                    say("%d decision(s) never acknowledged by logd", ss->lc.n_unacked + ss->n_pend);
                return clean ? EXIT_OK : EXIT_FATAL;
            }
        }
        if (pfd[1].revents & POLLIN)
            accept_conn(ss);
        if (pfd[2].revents & (POLLIN | POLLHUP | POLLERR)) {
            logclient_on_readable(&ss->lc, now_ms());
            flush_pending(ss);
        }
        for (int k = 3; k < npfd; k++) {
            conn *c = &ss->conns[owner[k]];
            if (!pfd[k].revents || c->fd != pfd[k].fd)
                continue;
            if (ss->n_pend > 0)
                hold_conn(ss, c);
            else
                read_conn(ss, c);
        }

        {
            logic_actions a;
            logic_tick(&ss->ls, now_ns(), &a);
            queue_verdicts(ss, &a);
        }
        pump_logd(ss);
        if (now_ms() - last_hb >= (uint64_t)LOGICD_HEARTBEAT_MS) {
            heartbeat();
            last_hb = now_ms();
        }
    }
}

static int run(const options *o)
{
    session ss;
    int code;

    memset(&ss, 0, sizeof ss);
    ss.listener = -1;
    ss.sigfd = -1;
    code = serve(o, &ss);

    for (int i = 0; i < LOGICD_MAX_CONNS; i++)
        if (ss.conns[i].fd >= 0)
            close(ss.conns[i].fd);
    if (ss.listener >= 0) {
        close(ss.listener);
        unlink(o->sock);
    }
    if (ss.sigfd >= 0)
        close(ss.sigfd);
    logclient_close(&ss.lc);
    return code;
}

static int usage(void)
{
    fputs("usage: logicd [--sock S] [--logd-sock S] [--hb-fd N] [--window-ms N]\n"
          "              [--pre-window-ms N] [--min-take-grams N]\n",
          stderr);
    return EXIT_USAGE;
}

static bool parse_u64(const char *s, uint64_t *out)
{
    char *end;
    unsigned long long v;

    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || s[0] == '-')
        return false;
    *out = v;
    return true;
}

int main(int argc, char **argv)
{
    options o = {
        .sock = LOGICD_DEFAULT_SOCK,
        .logd_sock = LOG_DEFAULT_SOCK,
        .hb_fd = -1,
        .window_ms = 0,
        .pre_window_ms = UINT64_MAX, /* UINT64_MAX = keep the config default */
        .min_take_grams = 0,
    };

    for (int i = 1; i < argc; i += 2) {
        uint64_t v;
        if (i + 1 >= argc)
            return usage();
        if (strcmp(argv[i], "--sock") == 0) {
            o.sock = argv[i + 1];
        } else if (strcmp(argv[i], "--logd-sock") == 0) {
            o.logd_sock = argv[i + 1];
        } else if (strcmp(argv[i], "--hb-fd") == 0) {
            if (!parse_u64(argv[i + 1], &v) || v > 1023)
                return usage();
            o.hb_fd = (int)v;
        } else if (strcmp(argv[i], "--window-ms") == 0) {
            if (!parse_u64(argv[i + 1], &v) || v == 0)
                return usage();
            o.window_ms = v;
        } else if (strcmp(argv[i], "--pre-window-ms") == 0) {
            if (!parse_u64(argv[i + 1], &v) || v == UINT64_MAX)
                return usage();
            o.pre_window_ms = v;
        } else if (strcmp(argv[i], "--min-take-grams") == 0) {
            if (!parse_u64(argv[i + 1], &v) || v == 0 || v > INT32_MAX)
                return usage();
            o.min_take_grams = (int32_t)v;
        } else {
            return usage();
        }
    }

    if (o.hb_fd >= 0) {
        int fl = fcntl(o.hb_fd, F_GETFL);
        if (fl < 0 || fcntl(o.hb_fd, F_SETFL, fl | O_NONBLOCK) != 0) {
            say("--hb-fd %d: %s", o.hb_fd, strerror(errno));
            return EXIT_USAGE;
        }
        hb_fd = o.hb_fd;
    }
    return run(&o);
}
