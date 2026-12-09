/*
 * logd: append-only event log for the bouquet box. Linux only.
 *
 * Listens on an AF_UNIX SOCK_SEQPACKET socket; logicd connects. One message is
 * one 32-byte log_record, so there is no framing and no torn message. All the
 * protocol logic is in logsvc.c; this file owns the sockets, the poll loop,
 * the heartbeat and the exit codes.
 *
 * Exit codes: 0 clean SIGTERM/SIGINT, 1 fatal I/O or protocol error,
 *             2 a sync failed (never retried), 3 bad usage or configuration.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../common/daemon.h"
#include "logboot.h"
#include "logsvc.h"

#define EXIT_OK    0
#define EXIT_FATAL 1
#define EXIT_SYNC  2
#define EXIT_USAGE 3

typedef struct {
    const char *dir;
    const char *sock;
    const char *uuid_path;
    uint64_t    segment_bytes;
    int         hb_fd;
} options;

#ifdef LOGD_TEST_HOOKS
/* Test builds only: LOGD_FAIL_SYNC_AFTER=N makes every sync after the Nth fail. */
static long syncs_left = -1;

static int test_sync(int fd)
{
    if (syncs_left == 0)
        return -1;
    if (syncs_left > 0)
        syncs_left--;
    return logstore_default_sync(fd);
}
#endif

static uint32_t wall_s(void)
{
    return (uint32_t)time(NULL);
}

static int exit_code_for(int rc)
{
    return rc == LOGSTORE_ERR_SYNC ? EXIT_SYNC : EXIT_FATAL;
}

/* logstore calls this during long scans so the supervisor sees us alive. */
static void hb_cb(void *arg)
{
    (void)arg;
    daemon_heartbeat();
}

/*
 * Evaluation latency (one journal line per stored client record):
 *   store   DEPOSIT/WEIGHT_DELTA/SENSOR_*: event time -> write() returned
 *   durable PAID/UNPAID/UNKNOWN/DONATION:  logd recv -> fdatasync returned
 * Records wait here from recv until they are written (and, for decisions,
 * synced). Overflow is counted and reported, never silent.
 */
#define LAT_MAX (4 * LOG_WRITE_BUF_RECORDS)

typedef struct {
    uint32_t seq;
    uint8_t  type;
    uint64_t mono_ns;
    uint64_t rx_ns;
} lat_rec;

typedef struct {
    lat_rec  r[LAT_MAX];
    int      n;
    uint64_t untimed;
} lat_ring;

static const char *type_name(uint8_t t)
{
    switch (t) {
    case LOG_T_DEPOSIT:      return "DEPOSIT";
    case LOG_T_WEIGHT_DELTA: return "WEIGHT_DELTA";
    case LOG_T_SENSOR_FAULT: return "SENSOR_FAULT";
    case LOG_T_SENSOR_OK:    return "SENSOR_OK";
    case LOG_T_PAID:         return "PAID";
    case LOG_T_UNPAID:       return "UNPAID";
    case LOG_T_UNKNOWN:      return "UNKNOWN";
    case LOG_T_DONATION:     return "DONATION";
    default:                 return "OTHER";
    }
}

static void lat_add(lat_ring *l, const log_record *r, uint64_t rx_ns)
{
    if (l->n == LAT_MAX) {
        l->untimed++;
        return;
    }
    l->r[l->n++] = (lat_rec){ .seq = r->seq, .type = r->type,
                              .mono_ns = r->mono_ns, .rx_ns = rx_ns };
}

static double ms_since(uint64_t from_ns, uint64_t to_ns)
{
    return to_ns >= from_ns ? (double)(to_ns - from_ns) / 1e6 : -1.0;
}

/* Call once the store's write buffer is empty: everything here is written. */
static void lat_report(lat_ring *l, const logsvc *svc)
{
    uint64_t now = daemon_now_ns();
    int keep = 0;

    if (l->untimed > 0) {
        daemon_say("latency: %llu samples not timed", (unsigned long long)l->untimed);
        l->untimed = 0;
    }
    for (int i = 0; i < l->n; i++) {
        const lat_rec *e = &l->r[i];
        double ms;

        if (log_type_is_decision(e->type)) {
            if (e->seq > svc->last_durable_seq) {
                l->r[keep++] = *e; /* written, not yet synced */
                continue;
            }
            ms = ms_since(e->rx_ns, now);
            if (ms < 0)
                daemon_say("latency: durable %s seq %u recv->synced ms ?",
                           type_name(e->type), (unsigned)e->seq);
            else
                daemon_say("latency: durable %s seq %u recv->synced %.3f ms",
                           type_name(e->type), (unsigned)e->seq, ms);
            continue;
        }
        ms = ms_since(e->mono_ns, now);
        if (ms < 0)
            daemon_say("latency: store %s seq %u event->written ms ?",
                       type_name(e->type), (unsigned)e->seq);
        else
            daemon_say("latency: store %s seq %u event->written %.3f ms",
                       type_name(e->type), (unsigned)e->seq, ms);
    }
    l->n = keep;
}

/* Sends queued replies. Returns 0 when empty, 1 if the peer would block, -1 if gone. */
static int flush_replies(int client, logsvc_replies *q, int *sent)
{
    while (*sent < q->n) {
        ssize_t n = send(client, &q->r[*sent], sizeof q->r[0],
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n == (ssize_t)sizeof q->r[0]) {
            (*sent)++;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 1;
        return -1;
    }
    q->n = 0;
    *sent = 0;
    return 0;
}

/*
 * Read up to LOG_BATCH_MAX messages. Returns 0, 1 if the client closed,
 * or a LOGSTORE_ERR_* code from the protocol layer.
 */
static int read_batch(logsvc *svc, int client, logsvc_replies *q, bool *closed,
                      lat_ring *lat)
{
    int rc = 0;

    *closed = false;
    for (int i = 0; i < LOG_BATCH_MAX; i++) {
        log_record r;
        ssize_t n = recv(client, &r, sizeof r, MSG_DONTWAIT | MSG_TRUNC);

        if (n < 0 && errno == EINTR) {
            i--;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (n == 0 || (n < 0 && errno == ECONNRESET)) {
            *closed = true;
            break;
        }
        if (n < 0) {
            daemon_say("recv: %s", strerror(errno));
            *closed = true;
            break;
        }
        if (n != (ssize_t)sizeof r) {
            svc->bad_msgs++; /* wrong size: not one of ours */
            continue;
        }
        uint64_t rx_ns = daemon_now_ns();
        uint32_t before = svc->last_written_seq;
        rc = logsvc_handle(svc, &r, q);
        if (rc != 0)
            return rc;
        if (svc->last_written_seq != before)
            lat_add(lat, &r, rx_ns);
    }
    return logsvc_end_batch(svc, q);
}

/* Everything run() must release, however serve() exits. */
typedef struct {
    logstore store;
    bool     store_open;
    int      listener;
    int      sigfd;
    int      client;
} session;

static int serve(const options *o, session *ss)
{
    logsvc svc;
    logstore_cfg scfg;
    logsvc_replies q = {0};
    lat_ring lat = {0};
    int sent = 0;
    int rc;
    uint32_t boot = 0;
    uint64_t last_hb = 0, flush_at = 0;

    memset(&scfg, 0, sizeof scfg);
    scfg.dir = o->dir;
    scfg.segment_bytes = o->segment_bytes;
    scfg.max_total_bytes = LOG_MAX_TOTAL_BYTES;
    scfg.heartbeat = hb_cb;
#ifdef LOGD_TEST_HOOKS
    scfg.sync_fn = test_sync;
#endif

    ss->sigfd = daemon_signalfd();
    if (ss->sigfd < 0) {
        daemon_say("signalfd: %s", strerror(errno));
        return EXIT_FATAL;
    }
    daemon_heartbeat(); /* alive before the recovery scan, which can take a while */
    rc = logstore_open(&ss->store, &scfg);
    if (rc != 0) {
        daemon_say("open %s: %s", o->dir, rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }
    ss->store_open = true;
    daemon_say("recovery: %llu records, %llu skipped, %llu bytes truncated, last seq %u",
        (unsigned long long)ss->store.scan.records, (unsigned long long)ss->store.scan.skipped,
        (unsigned long long)ss->store.scan.truncated_bytes, (unsigned)ss->store.scan.last_seq);

    rc = logboot_get(o->dir, o->uuid_path, ss->store.scan.max_boot_id, scfg.sync_fn, &boot);
    if (rc != 0) {
        daemon_say("boot counter: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }
    logsvc_init(&svc, &ss->store, boot);
    rc = logsvc_start(&svc, daemon_now_ns(), wall_s());
    if (rc != 0) {
        daemon_say("start marker: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }

    ss->listener = daemon_listen(o->sock, 1);
    if (ss->listener < 0)
        return EXIT_FATAL;
    daemon_say("up: boot %u, listening on %s", (unsigned)boot, o->sock);
    last_hb = daemon_now_ms();
    daemon_heartbeat();

    for (;;) {
        struct pollfd pfd[3];
        int npfd = 0, i_client = -1;
        uint64_t now = daemon_now_ms();
        uint64_t hb_due = last_hb + LOG_HEARTBEAT_MS;
        int timeout = (int)(hb_due > now ? hb_due - now : 0);

        pfd[npfd++] = (struct pollfd){ .fd = ss->sigfd, .events = POLLIN };
        pfd[npfd++] = (struct pollfd){ .fd = ss->listener, .events = POLLIN };
        if (ss->client >= 0) {
            i_client = npfd;
            /* While replies are queued, stop reading: bounded memory, and a
             * HELLO_ACK is never dropped. */
            pfd[npfd++] = (struct pollfd){ .fd = ss->client,
                                           .events = q.n > 0 ? POLLOUT : POLLIN };
        }
        if (flush_at != 0) {
            int t = (int)(flush_at > now ? flush_at - now : 0);
            if (t < timeout)
                timeout = t;
        }

        if (poll(pfd, (nfds_t)npfd, timeout) < 0 && errno != EINTR) {
            daemon_say("poll: %s", strerror(errno));
            return EXIT_FATAL;
        }
        now = daemon_now_ms();

        if (pfd[0].revents & POLLIN) {
            struct signalfd_siginfo si;
            if (read(ss->sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
                daemon_say("signal %u: shutting down", (unsigned)si.ssi_signo);
                rc = logsvc_shutdown(&svc, daemon_now_ns(), wall_s());
                return rc == 0 ? EXIT_OK : exit_code_for(rc);
            }
        }

        if (pfd[1].revents & POLLIN) {
            int nc = accept4(ss->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (nc >= 0) {
                if (ss->client >= 0) { /* logicd restarted: the newest connection wins */
                    daemon_say("new connection replaces the old one");
                    close(ss->client);
                    q.n = 0;
                    sent = 0;
                }
                ss->client = nc;
                i_client = -1; /* poll set is stale; handle it next round */
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
                       errno != ECONNABORTED) {
                daemon_say("accept: %s", strerror(errno));
                return EXIT_FATAL;
            }
        }

        if (i_client >= 0 && ss->client >= 0 && pfd[i_client].revents) {
            bool closed = false;

            if (q.n > 0) {
                int fr = flush_replies(ss->client, &q, &sent);
                if (fr < 0)
                    closed = true;
            } else if (pfd[i_client].revents & (POLLIN | POLLHUP | POLLERR)) {
                rc = read_batch(&svc, ss->client, &q, &closed, &lat);
                if (rc != 0) {
                    daemon_say("log write failed: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
                    return exit_code_for(rc);
                }
                if (!closed && q.n > 0 && flush_replies(ss->client, &q, &sent) < 0)
                    closed = true;
            }
            if (closed) {
                /* Peer gone. Make what we have durable; unacked decisions are
                 * logicd's to resend. */
                rc = logsvc_sync(&svc);
                if (rc != 0) {
                    daemon_say("sync on close failed");
                    return exit_code_for(rc);
                }
                close(ss->client);
                ss->client = -1;
                q.n = 0;
                sent = 0;
            }
        }

        if (logstore_pending(&ss->store) > 0) {
            if (flush_at == 0)
                flush_at = now + LOG_FLUSH_MS;
            if (now >= flush_at) {
                rc = logstore_flush(&ss->store);
                if (rc != 0) {
                    daemon_say("flush failed: %s", strerror(errno));
                    return exit_code_for(rc);
                }
                flush_at = 0;
            }
        } else {
            flush_at = 0;
        }
        if (lat.n > 0 && logstore_pending(&ss->store) == 0)
            lat_report(&lat, &svc);

        if (now - last_hb >= (uint64_t)LOG_HEARTBEAT_MS) {
            daemon_heartbeat();
            last_hb = now;
        }
    }
}

static int run(const options *o)
{
    session ss = { .listener = -1, .sigfd = -1, .client = -1 };
    int code = serve(o, &ss);

    if (ss.client >= 0)
        close(ss.client);
    if (ss.listener >= 0) {
        close(ss.listener);
        unlink(o->sock);
    }
    if (ss.sigfd >= 0)
        close(ss.sigfd);
    if (ss.store_open)
        logstore_close(&ss.store);
    return code;
}

static int usage(void)
{
    fputs("usage: logd [--dir D] [--sock S] [--hb-fd N] [--segment-bytes B] [--boot-id-path P]\n",
          stderr);
    return EXIT_USAGE;
}

int main(int argc, char **argv)
{
    options o = {
        .dir = LOG_DEFAULT_DIR,
        .sock = LOG_DEFAULT_SOCK,
        .uuid_path = LOGBOOT_UUID_PATH,
        .segment_bytes = LOG_SEGMENT_BYTES,
        .hb_fd = -1,
    };

    daemon_set_name("logd");
    for (int i = 1; i < argc; i += 2) {
        char *end;
        if (i + 1 >= argc)
            return usage();
        if (strcmp(argv[i], "--dir") == 0) {
            o.dir = argv[i + 1];
        } else if (strcmp(argv[i], "--sock") == 0) {
            o.sock = argv[i + 1];
        } else if (strcmp(argv[i], "--boot-id-path") == 0) {
            o.uuid_path = argv[i + 1];
        } else if (strcmp(argv[i], "--hb-fd") == 0) {
            o.hb_fd = (int)strtol(argv[i + 1], &end, 10);
            if (*end != '\0' || o.hb_fd < 0)
                return usage();
        } else if (strcmp(argv[i], "--segment-bytes") == 0) {
            o.segment_bytes = strtoull(argv[i + 1], &end, 10);
            if (*end != '\0' || o.segment_bytes == 0 || o.segment_bytes % sizeof(log_record) != 0)
                return usage();
        } else {
            return usage();
        }
    }

    if (o.hb_fd >= 0 && daemon_hb_open(o.hb_fd) != 0) {
        daemon_say("--hb-fd %d: %s", o.hb_fd, strerror(errno));
        return EXIT_USAGE;
    }
#ifdef LOGD_TEST_HOOKS
    if (getenv("LOGD_FAIL_SYNC_AFTER"))
        syncs_left = strtol(getenv("LOGD_FAIL_SYNC_AFTER"), NULL, 10);
#endif
    return run(&o);
}
