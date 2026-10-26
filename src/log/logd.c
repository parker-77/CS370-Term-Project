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

static int hb_fd = -1;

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

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("logd: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint32_t wall_s(void)
{
    return (uint32_t)time(NULL);
}

static int exit_code_for(int rc)
{
    return rc == LOGSTORE_ERR_SYNC ? EXIT_SYNC : EXIT_FATAL;
}

/* One byte to the supervisor's pipe. A closed pipe means the supervisor is gone. */
static void heartbeat(void *arg)
{
    (void)arg;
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
    if (listen(fd, 1) != 0) {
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
static int read_batch(logsvc *svc, int client, logsvc_replies *q, bool *closed)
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
            say("recv: %s", strerror(errno));
            *closed = true;
            break;
        }
        if (n != (ssize_t)sizeof r) {
            svc->bad_msgs++; /* wrong size: not one of ours */
            continue;
        }
        rc = logsvc_handle(svc, &r, q);
        if (rc != 0)
            return rc;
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
    int sent = 0;
    int rc;
    uint32_t boot = 0;
    uint64_t last_hb = 0, flush_at = 0;

    memset(&scfg, 0, sizeof scfg);
    scfg.dir = o->dir;
    scfg.segment_bytes = o->segment_bytes;
    scfg.max_total_bytes = LOG_MAX_TOTAL_BYTES;
    scfg.heartbeat = heartbeat;
#ifdef LOGD_TEST_HOOKS
    scfg.sync_fn = test_sync;
#endif

    ss->sigfd = make_signalfd();
    if (ss->sigfd < 0) {
        say("signalfd: %s", strerror(errno));
        return EXIT_FATAL;
    }
    heartbeat(NULL); /* alive before the recovery scan, which can take a while */
    rc = logstore_open(&ss->store, &scfg);
    if (rc != 0) {
        say("open %s: %s", o->dir, rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }
    ss->store_open = true;
    say("recovery: %llu records, %llu skipped, %llu bytes truncated, last seq %u",
        (unsigned long long)ss->store.scan.records, (unsigned long long)ss->store.scan.skipped,
        (unsigned long long)ss->store.scan.truncated_bytes, (unsigned)ss->store.scan.last_seq);

    rc = logboot_get(o->dir, o->uuid_path, ss->store.scan.max_boot_id, scfg.sync_fn, &boot);
    if (rc != 0) {
        say("boot counter: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }
    logsvc_init(&svc, &ss->store, boot);
    rc = logsvc_start(&svc, mono_ns(), wall_s());
    if (rc != 0) {
        say("start marker: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
        return exit_code_for(rc);
    }

    ss->listener = make_listener(o->sock);
    if (ss->listener < 0)
        return EXIT_FATAL;
    say("up: boot %u, listening on %s", (unsigned)boot, o->sock);
    last_hb = now_ms();
    heartbeat(NULL);

    for (;;) {
        struct pollfd pfd[3];
        int npfd = 0, i_client = -1;
        uint64_t now = now_ms();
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
            say("poll: %s", strerror(errno));
            return EXIT_FATAL;
        }
        now = now_ms();

        if (pfd[0].revents & POLLIN) {
            struct signalfd_siginfo si;
            if (read(ss->sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
                say("signal %u: shutting down", (unsigned)si.ssi_signo);
                rc = logsvc_shutdown(&svc, mono_ns(), wall_s());
                return rc == 0 ? EXIT_OK : exit_code_for(rc);
            }
        }

        if (pfd[1].revents & POLLIN) {
            int nc = accept4(ss->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (nc >= 0) {
                if (ss->client >= 0) { /* logicd restarted: the newest connection wins */
                    say("new connection replaces the old one");
                    close(ss->client);
                    q.n = 0;
                    sent = 0;
                }
                ss->client = nc;
                i_client = -1; /* poll set is stale; handle it next round */
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
                       errno != ECONNABORTED) {
                say("accept: %s", strerror(errno));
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
                rc = read_batch(&svc, ss->client, &q, &closed);
                if (rc != 0) {
                    say("log write failed: %s", rc == LOGSTORE_ERR_SYNC ? "sync failed" : strerror(errno));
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
                    say("sync on close failed");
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
                    say("flush failed: %s", strerror(errno));
                    return exit_code_for(rc);
                }
                flush_at = 0;
            }
        } else {
            flush_at = 0;
        }

        if (now - last_hb >= (uint64_t)LOG_HEARTBEAT_MS) {
            heartbeat(NULL);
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

    if (o.hb_fd >= 0) {
        int fl = fcntl(o.hb_fd, F_GETFL);
        if (fl < 0 || fcntl(o.hb_fd, F_SETFL, fl | O_NONBLOCK) != 0) {
            say("--hb-fd %d: %s", o.hb_fd, strerror(errno));
            return EXIT_USAGE;
        }
        hb_fd = o.hb_fd;
    }
#ifdef LOGD_TEST_HOOKS
    if (getenv("LOGD_FAIL_SYNC_AFTER"))
        syncs_left = strtol(getenv("LOGD_FAIL_SYNC_AFTER"), NULL, 10);
#endif
    return run(&o);
}
