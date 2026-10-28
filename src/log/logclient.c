#include "logclient.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define BACKOFF_MIN_MS 100u
#define BACKOFF_MAX_MS 1000u

int logclient_init(logclient *c, const char *sock_path)
{
    memset(c, 0, sizeof *c);
    if (strlen(sock_path) >= sizeof c->path)
        return -1;
    strcpy(c->path, sock_path);
    c->fd = -1;
    c->state = LOGC_DISCONNECTED;
    c->next_seq = 1;
    c->backoff_ms = BACKOFF_MIN_MS;
    return 0;
}

int logclient_fd(const logclient *c)
{
    return c->fd;
}

uint64_t logclient_next_wakeup_ms(const logclient *c)
{
    return c->state == LOGC_DISCONNECTED ? c->next_retry_ms : UINT64_MAX;
}

static void disconnect(logclient *c, uint64_t now_ms)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->state = LOGC_DISCONNECTED;
    c->next_retry_ms = now_ms + BACKOFF_MIN_MS;
    c->backoff_ms = BACKOFF_MIN_MS;
}

/* 0 on success; -1 after a failure (EPIPE/ECONNRESET/EAGAIN all mean "resync"). */
static int send_rec(logclient *c, const log_record *r)
{
    ssize_t n;
    do {
        n = send(c->fd, r, sizeof *r, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof *r ? 0 : -1;
}

static bool set_flags(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fl >= 0 &&
           fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

/* A nonblocking connected socket, or -1 if the server is not there. */
static int dial(const char *path)
{
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);

    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    if (!set_flags(fd) || connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void schedule_retry(logclient *c, uint64_t now_ms)
{
    c->next_retry_ms = now_ms + c->backoff_ms;
    c->backoff_ms = c->backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS
                                                       : c->backoff_ms * 2;
}

void logclient_tick(logclient *c, uint64_t now_ms)
{
    log_record hello;
    int fd;

    if (c->state != LOGC_DISCONNECTED || now_ms < c->next_retry_ms)
        return;

    fd = dial(c->path);
    if (fd < 0) {
        schedule_retry(c, now_ms);
        return;
    }
    c->fd = fd;
    log_rec_init(&hello, LOG_T_HELLO, 0, 0, (int32_t)LOG_VERSION, 0);
    log_rec_seal(&hello);
    if (send_rec(c, &hello) != 0) {
        disconnect(c, now_ms);
        return;
    }
    c->state = LOGC_CONNECTING;
    c->reconnects++;
}

static void drop_acked(logclient *c, uint32_t durable)
{
    int keep = 0;
    for (int i = 0; i < c->n_unacked; i++)
        if (c->unacked[i].seq > durable)
            c->unacked[keep++] = c->unacked[i];
    c->n_unacked = keep;
    if (durable > c->last_durable)
        c->last_durable = durable;
}

static void on_hello_ack(logclient *c, const log_record *r, uint64_t now_ms)
{
    c->boot_id = r->boot_id;
    c->last_durable = r->seq;
    if (c->next_seq <= r->seq) {
        /* logd holds seqs we never issued (a previous logicd's), so it has none
         * of ours: anything at or below its seq would have been a duplicate.
         * Renumber the queue after logd's instead of treating it as acked. */
        c->next_seq = r->seq + 1;
        for (int i = 0; i < c->n_unacked; i++) {
            c->unacked[i].seq = c->next_seq++;
            log_rec_seal(&c->unacked[i]);
        }
    } else {
        drop_acked(c, r->seq);
    }
    for (int i = 0; i < c->n_unacked; i++) {
        if (send_rec(c, &c->unacked[i]) != 0) {
            disconnect(c, now_ms);
            return;
        }
    }
    c->state = LOGC_READY;
    c->backoff_ms = BACKOFF_MIN_MS;
}

void logclient_on_readable(logclient *c, uint64_t now_ms)
{
    for (;;) {
        log_record r;
        ssize_t n;

        if (c->fd < 0)
            return;
        do {
            n = recv(c->fd, &r, sizeof r, MSG_DONTWAIT | MSG_TRUNC);
        } while (n < 0 && errno == EINTR);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0) {
            disconnect(c, now_ms);
            return;
        }
        if (n != (ssize_t)sizeof r || !log_rec_valid(&r))
            continue;
        if (r.type == LOG_T_HELLO_ACK && c->state == LOGC_CONNECTING)
            on_hello_ack(c, &r, now_ms);
        else if (r.type == LOG_T_ACK && c->state == LOGC_READY)
            drop_acked(c, r.seq);
    }
}

static void build(logclient *c, log_record *r, log_type type, uint64_t mono_ns,
                  int32_t value, uint32_t wall_s)
{
    log_rec_init(r, type, c->next_seq++, mono_ns, value, wall_s);
    log_rec_seal(r);
}

void logclient_send_event(logclient *c, uint64_t now_ms, log_type type,
                          uint64_t mono_ns, int32_t value, uint32_t wall_s)
{
    log_record r;

    build(c, &r, type, mono_ns, value, wall_s);
    if (c->state != LOGC_READY) {
        c->dropped_events++;
        return;
    }
    if (send_rec(c, &r) != 0) {
        c->dropped_events++;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            disconnect(c, now_ms);
    }
}

int logclient_send_decision(logclient *c, uint64_t now_ms, log_type type,
                            uint64_t mono_ns, int32_t value, uint32_t wall_s)
{
    log_record r;

    if (c->n_unacked == LOG_MAX_UNACKED)
        return -1;
    build(c, &r, type, mono_ns, value, wall_s);
    c->unacked[c->n_unacked++] = r;
    /* Not READY: it is sent after the next HELLO_ACK. A failed send forces a
     * reconnect, and the resend after it covers this record. */
    if (c->state == LOGC_READY && send_rec(c, &r) != 0)
        disconnect(c, now_ms);
    return 0;
}

void logclient_close(logclient *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->state = LOGC_DISCONNECTED;
}
