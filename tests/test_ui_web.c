/*
 * ui/bouquet_web.c: the LAN page, served in-process on 127.0.0.1 with a random
 * port. The client connects to the listener (the kernel's backlog completes the
 * handshake), sends its request, then the test calls web_step() to serve it and
 * reads the reply. Synthetic data only.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>

#include "../ui/bouquet_web.h"
#include "ui_fakes.h"

#define OPTS(...) ((box_opts){ __VA_ARGS__ })

typedef struct {
    int  status;
    char head[2048];
    char *body; /* malloc'd, NUL-terminated */
    size_t body_len;
} response;

/* ---- the log, captured ---- */

typedef struct {
    char lines[16][512];
    int  n;
} logbuf;

static void capture(void *ctx, const char *line)
{
    logbuf *l = ctx;
    if (l->n < 16)
        snprintf(l->lines[l->n++], sizeof l->lines[0], "%s", line);
}

static logbuf logged;

/* ---- a server on the box ---- */

static void start(web_server *s, box *b, const char *allow, double cache_s, double heartbeat_s)
{
    char err[256];

    box_write(b);
    web_init(s, &b->fm.m);
    s->data_dir = b->dir; /* live_dir stays the real one: "NOT the live log" */
    s->cache_s = cache_s;
    s->heartbeat_s = heartbeat_s;
    s->log = capture;
    s->log_ctx = &logged;
    memset(&logged, 0, sizeof logged);
    s->n_allow = web_parse_allow(allow, s->allow, WEB_MAX_NETS, err, sizeof err);
    if (s->n_allow < 0 || web_listen(s, "127.0.0.1", 0, err, sizeof err) != 0) {
        fprintf(stderr, "server: %s\n", err);
        exit(2);
    }
}

static response get(web_server *s, const char *path, const char *method)
{
    struct sockaddr_in sa;
    response r;
    char req[512], *buf = NULL, *sep;
    size_t len = 0, cap = 0;
    int fd, n;

    memset(&r, 0, sizeof r);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)web_port(s));
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        perror("test client");
        exit(2);
    }
    n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", method, path);
    if (send(fd, req, (size_t)n, MSG_NOSIGNAL) != n) {
        perror("test client send");
        exit(2);
    }
    web_step(s, 2000);
    for (;;) {
        ssize_t got;
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        if (cap - len < 4096) {
            char *nb = realloc(buf, cap + 65536);
            if (!nb)
                exit(2);
            buf = nb;
            cap += 65536;
        }
        if (poll(&pf, 1, 5000) <= 0)
            break;
        got = recv(fd, buf + len, cap - len - 1, 0);
        if (got <= 0)
            break;
        len += (size_t)got;
    }
    close(fd);
    if (!buf)
        exit(2);
    buf[len] = '\0';
    sep = strstr(buf, "\r\n\r\n");
    if (sep) {
        size_t hl = (size_t)(sep - buf) + 2; /* keep the head's last CRLF */
        snprintf(r.head, sizeof r.head, "%.*s", (int)hl, buf);
        r.body_len = len - (size_t)(sep + 4 - buf);
        r.body = malloc(r.body_len + 1);
        if (!r.body)
            exit(2);
        memcpy(r.body, sep + 4, r.body_len);
        r.body[r.body_len] = '\0';
    } else {
        r.body = calloc(1, 1);
    }
    if (sscanf(buf, "HTTP/1.%*d %d", &r.status) != 1)
        r.status = -1;
    free(buf);
    return r;
}

/* The value of a header, "" if absent. Names compare case-sensitively, as we send them. */
static const char *header(const response *r, const char *name, char *out, size_t len)
{
    char pat[96];
    const char *p;

    snprintf(pat, sizeof pat, "\r\n%s: ", name);
    p = strstr(r->head, pat);
    out[0] = '\0';
    if (p) {
        p += strlen(pat);
        snprintf(out, len, "%.*s", (int)strcspn(p, "\r\n"), p);
    }
    return out;
}

/* ---- allowlist ---- */

static void test_lan_and_loopback_only(void)
{
    static const char *const ok[] = { "192.168.1.20", "10.1.2.3", "172.16.5.4", "169.254.7.7",
                                      "127.0.0.1",    "::1",      "fe80::1",    "fd00::5" };
    static const char *const bad[] = { "8.8.8.8", "129.82.1.1", "172.32.0.1", "2001:db8::1", "not-an-ip", "" };
    web_net nets[WEB_MAX_NETS];
    char err[128];
    int n = web_parse_allow(WEB_DEFAULT_ALLOW, nets, WEB_MAX_NETS, err, sizeof err);

    CHECK(n == 8);
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        if (!web_allowed(ok[i], nets, n))
            fprintf(stderr, "  should be allowed: %s\n", ok[i]);
        CHECK(web_allowed(ok[i], nets, n));
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (web_allowed(bad[i], nets, n))
            fprintf(stderr, "  should be refused: %s\n", bad[i]);
        CHECK(!web_allowed(bad[i], nets, n));
    }
}

static void test_ipv4_mapped_ipv6(void)
{
    web_net nets[WEB_MAX_NETS];
    char err[128];
    int n = web_parse_allow("192.168.0.0/16", nets, WEB_MAX_NETS, err, sizeof err);

    CHECK(n == 1);
    CHECK(web_allowed("::ffff:192.168.1.2", nets, n));
}

static void test_bad_allow_list(void)
{
    web_net nets[WEB_MAX_NETS];
    char err[128] = "";

    CHECK(web_parse_allow("192.168.0.0/33", nets, WEB_MAX_NETS, err, sizeof err) < 0);
    CHECK(err[0] != '\0');
}

/* ---- served ---- */

static void test_page_shows_the_fault(void)
{
    static const char *const want[] = { "DEGRADED",         "FAULT", "no HX711 data", "scaled", "restarting",
                                        "NOT the live log", "http-equiv=\"refresh\"" };
    char v[512];
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(.status = "logd up, logicd up, scaled restarting, pird up"));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 201, 400);
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, WEB_HEARTBEAT_S);
    r = get(&s, "/", "GET");
    CHECK(r.status == 200);
    CHECK(strncmp(header(&r, "Content-Type", v, sizeof v), "text/html", 9) == 0);
    CHECK(contains(header(&r, "Content-Security-Policy", v, sizeof v), "default-src 'none'"));
    CHECK(strcmp(header(&r, "Cache-Control", v, sizeof v), "no-store") == 0);
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        if (!contains(r.body, want[i]))
            fprintf(stderr, "  page lacks: %s\n", want[i]);
        CHECK(contains(r.body, want[i]));
    }
    CHECK(!contains(r.body, "<script"));
    free(r.body);
    web_close(&s);
    box_free(&b);
}

static void test_json_and_head_and_404_and_post(void)
{
    char v[64];
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, WEB_HEARTBEAT_S);

    r = get(&s, "/status.json?x=1", "GET");
    CHECK(r.status == 200);
    CHECK(fk_json_valid(r.body));
    CHECK(contains(r.body, "\"overall\": {\n  \"reasons\": [],\n  \"state\": \"OK\"\n }"));
    CHECK(contains(r.body, "\"requests\": 1,"));
    free(r.body);

    r = get(&s, "/", "HEAD");
    CHECK(r.status == 200);
    CHECK(r.body_len == 0);
    CHECK(atoi(header(&r, "Content-Length", v, sizeof v)) > 0);
    free(r.body);

    r = get(&s, "/etc/passwd", "GET");
    CHECK(r.status == 404);
    free(r.body);
    r = get(&s, "/", "POST");
    CHECK(r.status == 501);
    free(r.body);
    r = get(&s, "/", "DELETE");
    CHECK(r.status == 501);
    free(r.body);
    web_close(&s);
    box_free(&b);
}

static void test_core_down_page(void)
{
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(.active = "failed", .sub = "failed", .no_procs = true));
    both_ok(&b);
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, WEB_HEARTBEAT_S);
    r = get(&s, "/", "GET");
    CHECK(contains(r.body, "CORE DOWN"));
    CHECK(!contains(r.body, ">up<"));
    free(r.body);
    web_close(&s);
    box_free(&b);
}

static void test_client_outside_the_allowlist_gets_403(void)
{
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    start(&s, &b, "192.168.0.0/16", WEB_CACHE_S, WEB_HEARTBEAT_S);
    r = get(&s, "/", "GET");
    CHECK(r.status == 403);
    CHECK(!contains(r.body, "bouquetd"));
    CHECK(s.rejected == 1);
    free(r.body);
    web_close(&s);
    box_free(&b);
}

static void test_at_most_one_snapshot_per_cache_period(void)
{
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    start(&s, &b, WEB_DEFAULT_ALLOW, 60.0, WEB_HEARTBEAT_S);
    for (int i = 0; i < 5; i++) {
        r = get(&s, "/", "GET");
        free(r.body);
    }
    CHECK(b.fm.show_calls == 1);
    web_close(&s);
    box_free(&b);
}

static void test_status_text_is_escaped(void)
{
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(.status = "<script>alert(1)</script> up"));
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, WEB_HEARTBEAT_S);
    r = get(&s, "/", "GET");
    CHECK(r.status == 200);
    CHECK(!contains(r.body, "<script>"));
    free(r.body);
    web_close(&s);
    box_free(&b);
}

static void test_heartbeat_counts_requests(void)
{
    const char *beat = NULL;
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, 0.0);
    r = get(&s, "/", "GET");
    free(r.body);
    web_service_actions(&s);
    for (int i = 0; i < logged.n; i++)
        if (contains(logged.lines[i], "heartbeat:"))
            beat = logged.lines[i];
    CHECK(beat != NULL);
    CHECK(beat && contains(beat, "requests="));
    CHECK(beat && contains(beat, "rejected="));
    web_close(&s);
    box_free(&b);
}

static int failing_build(ui_snapshot *s, const char *data_dir, const char *unit, ui_machine *m, size_t max_records,
                         const char *live_dir)
{
    (void)s, (void)data_dir, (void)unit, (void)m, (void)max_records, (void)live_dir;
    return -1;
}

static void test_snapshot_failure_is_500_not_a_crash(void)
{
    web_server s;
    response r;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    start(&s, &b, WEB_DEFAULT_ALLOW, WEB_CACHE_S, WEB_HEARTBEAT_S);
    s.build = failing_build;
    r = get(&s, "/", "GET");
    CHECK(r.status == 500);
    free(r.body);
    s.build = ui_snapshot_build;
    r = get(&s, "/", "GET");
    CHECK(r.status == 200);
    free(r.body);
    CHECK(s.errors == 1);
    web_close(&s);
    box_free(&b);
}

/* Python's test_bind_does_not_resolve_names: web_listen takes numeric addresses only. */
static void test_bind_is_numeric_only(void)
{
    web_server s;
    char err[256] = "";
    box b;

    box_init(&b, OPTS(0));
    web_init(&s, &b.fm.m);
    s.log = capture;
    s.log_ctx = &logged;
    CHECK(web_listen(&s, "localhost", 0, err, sizeof err) != 0);
    CHECK(contains(err, "numeric"));
    CHECK(s.fd == -1);
    web_close(&s);
    box_free(&b);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    RUN(test_lan_and_loopback_only);
    RUN(test_ipv4_mapped_ipv6);
    RUN(test_bad_allow_list);
    RUN(test_page_shows_the_fault);
    RUN(test_json_and_head_and_404_and_post);
    RUN(test_core_down_page);
    RUN(test_client_outside_the_allowlist_gets_403);
    RUN(test_at_most_one_snapshot_per_cache_period);
    RUN(test_status_text_is_escaped);
    RUN(test_heartbeat_counts_requests);
    RUN(test_snapshot_failure_is_500_not_a_crash);
    RUN(test_bind_is_numeric_only);
    if (check_failures) {
        fprintf(stderr, "ui_web: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
