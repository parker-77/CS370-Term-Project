/*
 * bouquet_web: the bouquet box's read-only LAN status page.
 *
 * THIS FILE IS THE PRODUCT'S ONLY NETWORKING CODE (handout 10.3). It listens on
 * one TCP port and answers GET/HEAD for "/" (HTML) and "/status.json". It
 * opens no outbound connection of any kind (no cloud, no model, no DNS: the
 * bind address and the allowlist are numeric only), and serves only clients on
 * the LAN, checked here and again by the kernel (IPAddressDeny/IPAddressAllow
 * in deploy/bouquet-ui.service). `make test` checks this boundary
 * (tests/test_ui_boundary.c).
 *
 * It runs as its own systemd unit, outside bouquetd's supervision, so it still
 * reports when the core is down (Design.md, failure row 21). It never slows the
 * core: one request at a time, a 5 s limit per client, and at most one snapshot
 * per cache period however many browsers are open. A self-test line at start
 * and an hourly heartbeat line with request counts, both to the journal.
 */
#include "bouquet_web.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "uiview.h"

#define REQ_MAX 8192

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0 /* main() ignores SIGPIPE */
#endif

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void logf_(web_server *s, const char *fmt, ...)
{
    char line[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    s->log(s->log_ctx, line);
}

static void log_stderr(void *ctx, const char *line)
{
    (void)ctx;
    fprintf(stderr, "bouquet-ui: %s\n", line);
    fflush(stderr);
}

/* ---- allowlist ----------------------------------------------------------- */

static void trim(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    while (s[i] && isspace((unsigned char)s[i]))
        i++;
    memmove(s, s + i, n - i + 1);
}

/* Textual address -> family 4/6 and bytes, 0 if it is none. With unmap, an
 * IPv4-mapped IPv6 address (::ffff:a.b.c.d) becomes IPv4 and a %scope is dropped. */
static int parse_addr(const char *text, unsigned char out[16], bool unmap)
{
    char buf[INET6_ADDRSTRLEN + 8], *pct;

    if (strlen(text) >= sizeof buf)
        return 0;
    snprintf(buf, sizeof buf, "%s", text);
    pct = strchr(buf, '%'); /* fe80::1%eth0 */
    if (pct) {
        if (!unmap)
            return 0;
        *pct = '\0';
    }
    if (inet_pton(AF_INET, buf, out) == 1)
        return 4;
    if (inet_pton(AF_INET6, buf, out) == 1) {
        static const unsigned char mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
        if (unmap && memcmp(out, mapped, 12) == 0) {
            memmove(out, out + 12, 4);
            return 4;
        }
        return 6;
    }
    return 0;
}

int web_parse_allow(const char *text, web_net *out, int max, char *err, size_t errlen)
{
    char buf[1024], *tok, *save = NULL;
    int n = 0;

    if (strlen(text) >= sizeof buf) {
        snprintf(err, errlen, "allowlist too long");
        return -1;
    }
    snprintf(buf, sizeof buf, "%s", text);
    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *slash, *end;
        web_net net;
        long prefix;
        int bits;

        trim(tok);
        if (*tok == '\0')
            continue;
        if (n == max) {
            snprintf(err, errlen, "more than %d networks", max);
            return -1;
        }
        slash = strchr(tok, '/');
        if (slash)
            *slash = '\0';
        memset(&net, 0, sizeof net);
        net.family = parse_addr(tok, net.addr, false);
        if (net.family == 0) {
            snprintf(err, errlen, "'%s' does not appear to be an IPv4 or IPv6 network", tok);
            return -1;
        }
        bits = net.family == 4 ? 32 : 128;
        prefix = bits;
        if (slash) {
            errno = 0;
            prefix = strtol(slash + 1, &end, 10);
            if (slash[1] == '\0' || *end != '\0' || errno || !isdigit((unsigned char)slash[1]) ||
                prefix < 0 || prefix > bits) {
                snprintf(err, errlen, "'%s/%s' has an invalid prefix length", tok, slash + 1);
                return -1;
            }
        }
        net.prefix = (int)prefix;
        out[n++] = net;
    }
    return n;
}

static bool in_net(const unsigned char *a, const web_net *net)
{
    int full = net->prefix / 8, rest = net->prefix % 8;

    if (memcmp(a, net->addr, (size_t)full) != 0)
        return false;
    if (rest) {
        unsigned char mask = (unsigned char)(0xFFu << (8 - rest));
        return (a[full] & mask) == (net->addr[full] & mask);
    }
    return true;
}

bool web_allowed(const char *addr, const web_net *nets, int n)
{
    unsigned char a[16];
    int family = parse_addr(addr, a, true);

    if (family == 0)
        return false;
    for (int i = 0; i < n; i++)
        if (nets[i].family == family && in_net(a, &nets[i]))
            return true;
    return false;
}

/* ---- server -------------------------------------------------------------- */

void web_init(web_server *s, ui_machine *m)
{
    memset(s, 0, sizeof *s);
    s->fd = -1;
    s->data_dir = UI_LIVE_DATA_DIR;
    s->unit = "bouquetd.service";
    s->live_dir = UI_LIVE_DATA_DIR;
    s->machine = m;
    s->refresh_s = WEB_REFRESH_S;
    s->cache_s = WEB_CACHE_S;
    s->heartbeat_s = WEB_HEARTBEAT_S;
    s->max_records = UI_DEFAULT_MAX_RECORDS;
    s->log = log_stderr;
    s->build = ui_snapshot_build;
    s->started = mono_s();
    s->next_beat = s->started + s->heartbeat_s;
}

static int set_flags(int fd)
{
    int fd_fl = fcntl(fd, F_GETFD), fl = fcntl(fd, F_GETFL);

    if (fd_fl < 0 || fl < 0 || fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC) < 0 ||
        fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;
    return 0;
}

int web_listen(web_server *s, const char *bind_addr, int port, char *err, size_t errlen)
{
    struct sockaddr_in sa;
    int one = 1;

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (port < 0 || port > 65535 || inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        snprintf(err, errlen, "--bind must be a numeric IPv4 address and --port 0..65535");
        return -1;
    }
    s->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->fd < 0) {
        snprintf(err, errlen, "socket: %s", strerror(errno));
        return -1;
    }
    if (set_flags(s->fd) != 0 || setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
        bind(s->fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(s->fd, 16) != 0) {
        snprintf(err, errlen, "%s", strerror(errno));
        (void)close(s->fd); /* never served anything */
        s->fd = -1;
        return -1;
    }
    s->started = mono_s();
    s->next_beat = s->started + s->heartbeat_s;
    return 0;
}

int web_port(const web_server *s)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;

    if (s->fd < 0 || getsockname(s->fd, (struct sockaddr *)&sa, &len) != 0)
        return -1;
    return ntohs(sa.sin_port);
}

void web_close(web_server *s)
{
    if (s->fd >= 0 && close(s->fd) != 0)
        logf_(s, "WARN close listening socket: %s", strerror(errno));
    s->fd = -1;
    if (s->snap) {
        ui_snapshot_free(s->snap);
        free(s->snap);
        s->snap = NULL;
    }
}

/* Writes all of buf before the deadline. */
static int send_all(int fd, const char *buf, size_t len, double deadline)
{
    while (len > 0) {
        ssize_t w = send(fd, buf, len, SEND_FLAGS);
        if (w > 0) {
            buf += w;
            len -= (size_t)w;
            continue;
        }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return -1;
        {
            struct pollfd pf = { .fd = fd, .events = POLLOUT };
            double left = deadline - mono_s();
            if (left <= 0 || poll(&pf, 1, (int)(left * 1000) + 1) < 0)
                return -1;
        }
    }
    return 0;
}

static const char *reason_phrase(int code)
{
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    default: return "Error";
    }
}

static void http_date(char *out, size_t len)
{
    time_t t = time(NULL);
    struct tm tm;

    if (!gmtime_r(&t, &tm) || strftime(out, len, "%a, %d %b %Y %H:%M:%S GMT", &tm) == 0)
        snprintf(out, len, "-");
}

static void reply(int fd, int code, const char *ctype, const char *body, size_t len, bool send_body,
                  bool ok_headers, double deadline)
{
    char head[1024], date[64];
    int n;

    http_date(date, sizeof date);
    n = snprintf(head, sizeof head,
                 "HTTP/1.0 %d %s\r\nServer: bouquet-ui\r\nDate: %s\r\nConnection: close\r\n"
                 "Content-Type: %s\r\nContent-Length: %zu\r\n%s\r\n",
                 code, reason_phrase(code), date, ctype, len,
                 ok_headers ? "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                              "Referrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'none'; "
                              "style-src 'unsafe-inline'; base-uri 'none'; form-action 'none'; "
                              "frame-ancestors 'none'\r\n"
                            : "");
    if (n < 0 || (size_t)n >= sizeof head)
        return;
    if (send_all(fd, head, (size_t)n, deadline) == 0 && send_body && len > 0)
        (void)send_all(fd, body, len, deadline); /* a client that went away is not our error */
}

static void send_error(int fd, int code, const char *explain, bool send_body, double deadline)
{
    char body[512];
    int n = snprintf(body, sizeof body,
                     "<!DOCTYPE HTML>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><title>Error response"
                     "</title></head><body><h1>Error response</h1><p>Error code: %d</p><p>Message: %s.</p>"
                     "<p>%s</p></body></html>\n",
                     code, reason_phrase(code), explain);
    if (n < 0 || (size_t)n >= sizeof body)
        n = 0;
    reply(fd, code, "text/html;charset=utf-8", body, (size_t)n, send_body, false, deadline);
}

/* The cached snapshot, rebuilt at most once per cache period. NULL if a build failed. */
static ui_snapshot *snapshot(web_server *s)
{
    double now = mono_s();
    ui_snapshot *fresh;

    if (s->snap && now - s->snap_at < s->cache_s)
        return s->snap;
    fresh = malloc(sizeof *fresh);
    if (!fresh)
        return NULL;
    if (s->build(fresh, s->data_dir, s->unit, s->machine, s->max_records, s->live_dir) != 0) {
        free(fresh);
        return NULL;
    }
    if (s->snap) {
        ui_snapshot_free(s->snap);
        free(s->snap);
    }
    s->snap = fresh;
    s->snap_at = now;
    return fresh;
}

static void page_stats(const web_server *s, ui_page_stats *p)
{
    p->requests = s->requests;
    p->rejected = s->rejected;
    p->errors = s->errors;
    p->uptime_s = mono_s() - s->started;
}

/* Renders "/" or "/status.json" into a malloc'd buffer. */
static char *render(web_server *s, const ui_snapshot *snap, bool html, size_t *len)
{
    char *buf = NULL;
    FILE *f = open_memstream(&buf, len);
    ui_page_stats p;

    if (!f)
        return NULL;
    page_stats(s, &p);
    if (html)
        ui_html_page(f, snap, &p, s->refresh_s);
    else
        ui_json(f, snap,
                UI_J_BOOT | UI_J_CORE | UI_J_COUNTS | UI_J_DAEMONS | UI_J_DISK | UI_J_EVENTS | UI_J_GENERATED |
                    UI_J_LAST_VERDICT | UI_J_LOG | UI_J_OVERALL | UI_J_SENSORS | UI_J_SOURCE | UI_J_UI,
                NULL, 0, &p);
    if (ferror(f)) {
        fclose(f);
        free(buf);
        return NULL;
    }
    if (fclose(f) != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* Reads the request head (up to a blank line) before the deadline. Returns its length, 0 if none. */
static size_t read_head(int fd, char *buf, size_t cap, double deadline, bool *too_big)
{
    size_t len = 0;

    *too_big = false;
    buf[0] = '\0';
    for (;;) {
        ssize_t r;
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n"))
            return len;
        if (len + 1 >= cap) {
            *too_big = true;
            return len;
        }
        r = recv(fd, buf + len, cap - 1 - len, 0);
        if (r > 0) {
            len += (size_t)r;
            buf[len] = '\0';
            continue;
        }
        if (r == 0)
            return len; /* the client is done sending: serve what it sent */
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return 0;
        {
            struct pollfd pf = { .fd = fd, .events = POLLIN };
            double left = deadline - mono_s();
            if (left <= 0 || poll(&pf, 1, (int)(left * 1000) + 1) < 0)
                return 0; /* stalled: drop it */
        }
    }
}

static void serve(web_server *s, int fd, const char *peer)
{
    char *req, method[16], target[2048], version[32];
    double deadline = mono_s() + WEB_CONN_TIMEOUT_MS / 1000.0;
    bool too_big, head_only, html;
    size_t len, blen = 0;
    char *nl, *body;
    ui_snapshot *snap;
    int fields;

    req = malloc(REQ_MAX);
    if (!req) {
        s->errors++;
        logf_(s, "ERROR out of memory for a request");
        return;
    }
    len = read_head(fd, req, REQ_MAX, deadline, &too_big);
    if (len == 0)
        goto out;
    nl = strpbrk(req, "\r\n");
    if (nl)
        *nl = '\0';
    method[0] = target[0] = version[0] = '\0';
    fields = sscanf(req, "%15s %2047s %31s", method, target, version);
    if (too_big || fields < 2 || (fields == 3 && strncmp(version, "HTTP/", 5) != 0)) {
        send_error(fd, 400, "Bad request syntax.", true, deadline);
        goto out;
    }
    if (!web_allowed(peer, s->allow, s->n_allow)) {
        s->rejected++;
        send_error(fd, 403, "This page is served to the local network only.", strcmp(method, "HEAD") != 0,
                   deadline);
        goto out;
    }
    s->requests++;
    head_only = strcmp(method, "HEAD") == 0;
    if (!head_only && strcmp(method, "GET") != 0) {
        send_error(fd, 501, "Unsupported method.", true, deadline);
        goto out;
    }
    target[strcspn(target, "?#")] = '\0'; /* the path alone */
    if (strcmp(target, "/") != 0 && strcmp(target, "/status.json") != 0) {
        send_error(fd, 404, "Nothing matches the given URI.", !head_only, deadline);
        goto out;
    }
    html = strcmp(target, "/") == 0;
    snap = snapshot(s);
    body = snap ? render(s, snap, html, &blen) : NULL;
    if (!body) {
        s->errors++;
        logf_(s, "ERROR snapshot failed: %s", snap ? "cannot render the page" : "cannot build a snapshot");
        send_error(fd, 500, "Server got itself in trouble.", !head_only, deadline);
        goto out;
    }
    reply(fd, 200, html ? "text/html; charset=utf-8" : "application/json", body, blen, !head_only, true,
          deadline);
    free(body);
out:
    free(req);
}

static void own_rss(char *out, size_t len)
{
    char line[256];
    FILE *f = fopen("/proc/self/status", "r");

    snprintf(out, len, "?");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            snprintf(out, len, "%ldkB", strtol(line + 6, NULL, 10));
            break;
        }
    }
    fclose(f);
}

void web_service_actions(web_server *s)
{
    double now = mono_s();
    char rss[32];

    if (now < s->next_beat)
        return;
    s->next_beat = now + s->heartbeat_s;
    own_rss(rss, sizeof rss);
    logf_(s, "INFO heartbeat: alive uptime=%ds requests=%llu rejected=%llu errors=%llu rss=%s",
          (int)(now - s->started), (unsigned long long)s->requests, (unsigned long long)s->rejected,
          (unsigned long long)s->errors, rss);
}

void web_step(web_server *s, int timeout_ms)
{
    struct pollfd pf = { .fd = s->fd, .events = POLLIN };

    if (s->fd >= 0 && poll(&pf, 1, timeout_ms) > 0 && (pf.revents & POLLIN)) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        int c = accept(s->fd, (struct sockaddr *)&peer, &plen);

        if (c >= 0) {
            char addr[INET_ADDRSTRLEN] = "";
            if (set_flags(c) != 0 || !inet_ntop(AF_INET, &peer.sin_addr, addr, sizeof addr)) {
                s->errors++;
                logf_(s, "ERROR client socket setup: %s", strerror(errno));
            } else {
                serve(s, c, addr);
            }
            if (close(c) != 0)
                logf_(s, "WARN close client socket: %s", strerror(errno));
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED) {
            s->errors++;
            logf_(s, "ERROR accept: %s", strerror(errno));
        }
    }
    web_service_actions(s);
}

void web_self_test(web_server *s)
{
    ui_snapshot *snap = malloc(sizeof *snap);
    char sys[UI_ERR_MAX + 160], lg[UI_ERR_MAX + 64];
    bool bad;

    if (!snap || s->build(snap, s->data_dir, s->unit, s->machine, s->max_records, s->live_dir) != 0) {
        free(snap);
        logf_(s, "WARN self-test: cannot build a snapshot (out of memory)");
        return;
    }
    if (snap->core.error[0])
        snprintf(sys, sizeof sys, "%s", snap->core.error);
    else
        snprintf(sys, sizeof sys, "ok (%s %s)", snap->core.unit, snap->core.active_state);
    if (snap->scan.error[0])
        snprintf(lg, sizeof lg, "%s", snap->scan.error);
    else
        snprintf(lg, sizeof lg, "ok (%zu records)", snap->scan.n);
    bad = snap->core.error[0] || snap->scan.error[0] || !snap->has_boot;
    logf_(s, "%s self-test: systemd %s; log %s; boot.state %s", bad ? "WARN" : "INFO", sys, lg,
          snap->has_boot ? "ok" : snap->boot_note);
    ui_snapshot_free(snap);
    free(snap);
}

#ifndef UI_NO_MAIN
static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static int usage(const char *msg)
{
    fprintf(stderr,
            "usage: bouquet_web [--bind IPV4] [--port N] [--allow CIDR,...] [--data-dir DIR] [--unit UNIT]\n"
            "  --bind      IPv4 address to listen on (default 0.0.0.0)\n"
            "  --port      TCP port (default %d)\n"
            "  --allow     clients served, comma-separated CIDRs; keep in sync with IPAddressAllow= in the unit\n"
            "              (default " WEB_DEFAULT_ALLOW ")\n"
            "  --data-dir  logd's directory (default " UI_LIVE_DATA_DIR ")\n"
            "  --unit      systemd unit of the core (default bouquetd.service)\n",
            WEB_DEFAULT_PORT);
    if (msg)
        fprintf(stderr, "bouquet_web: error: %s\n", msg);
    return msg ? 3 : 0; /* 3 = bad usage, like the daemons */
}

int main(int argc, char **argv)
{
    const char *bind_addr = "0.0.0.0", *allow = WEB_DEFAULT_ALLOW;
    ui_machine m;
    web_server s;
    struct sigaction sa;
    char err[UI_ERR_MAX];
    int port = WEB_DEFAULT_PORT;

    ui_machine_real(&m);
    web_init(&s, &m);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *end;

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)
            return usage(NULL);
        if (!v)
            return usage("every option takes a value");
        if (strcmp(a, "--bind") == 0) {
            bind_addr = v;
        } else if (strcmp(a, "--port") == 0) {
            long p = strtol(v, &end, 10);
            if (*v == '\0' || *end != '\0' || p < 0 || p > 65535)
                return usage("--port must be 0..65535");
            port = (int)p;
        } else if (strcmp(a, "--allow") == 0) {
            allow = v;
        } else if (strcmp(a, "--data-dir") == 0) {
            s.data_dir = v;
        } else if (strcmp(a, "--unit") == 0) {
            s.unit = v;
        } else {
            return usage("unknown option");
        }
        i++;
    }
    s.n_allow = web_parse_allow(allow, s.allow, WEB_MAX_NETS, err, sizeof err);
    if (s.n_allow < 0) {
        char msg[UI_ERR_MAX + 16];
        snprintf(msg, sizeof msg, "--allow: %s", err);
        return usage(msg);
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal; /* no SA_RESTART: poll() returns and the loop sees stop */
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        fprintf(stderr, "bouquet-ui: ERROR signals: %s\n", strerror(errno));
        return 1;
    }
    if (web_listen(&s, bind_addr, port, err, sizeof err) != 0) {
        logf_(&s, "ERROR cannot listen on %s:%d: %s", bind_addr, port, err);
        return 1;
    }
    logf_(&s, "INFO up: http://%s:%d/ (read-only), data %s, serving %s", bind_addr, port, s.data_dir, allow);
    web_self_test(&s);
    while (!stop)
        web_step(&s, 500);
    logf_(&s, "INFO stopping");
    web_close(&s);
    return 0;
}
#endif
