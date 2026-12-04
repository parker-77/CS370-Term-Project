/*
 * The handout 10.3 boundary, as a test: the product's only network activity is
 * its own LAN interface, and that code lives in exactly one file
 * (ui/bouquet_web.c), which only listens. Run from the repository root.
 */
#include <dirent.h>
#include <regex.h>
#include <sys/stat.h>

#include "ui_fakes.h"

#define WEB_FILE "ui/bouquet_web.c"

/* Any IP networking at all: headers and calls. */
static const char *const NETWORK =
    "#[[:space:]]*include[[:space:]]*<(sys/socket|netinet/[a-z_]+|arpa/inet|netdb|sys/un|curl/[a-z_]+|"
    "openssl/[a-z_]+)\\.h>|(^|[^A-Za-z0-9_])(socket|bind|listen|accept4?|connect|send(to|msg)?|recv(from|msg)?|"
    "getaddrinfo|gethostbyname2?|gethostbyaddr|getnameinfo|inet_(pton|ntop|addr|aton)|curl_[a-z_]+)[[:space:]]*\\(|"
    "(^|[^A-Za-z0-9_])(AF|PF)_INET6?([^A-Za-z0-9_]|$)";

/*
 * What the one networking file may still never do: dial out, look names up,
 * open an IPv6 or a local (core) socket. inet_pton(AF_INET6, ...) on the
 * allowlist text is fine: it parses, it opens nothing.
 */
static const char *const DIAL_OUT =
    "(^|[^A-Za-z0-9_])(connect|sendto|sendmsg|getaddrinfo|gethostbyname2?|gethostbyaddr|getnameinfo|"
    "res_[a-z]+|curl_[a-z_]+)[[:space:]]*\\(|#[[:space:]]*include[[:space:]]*<(netdb|curl/[a-z_]+|openssl/[a-z_]+|"
    "sys/un)\\.h>|socket[[:space:]]*\\([[:space:]]*(AF|PF)_INET6|AF_UNIX|AF_LOCAL";

/* src/ and config/: the pattern the Python boundary test used. */
static const char *const CORE_IP =
    "(^|[^A-Za-z0-9_])(AF_INET6?|PF_INET6?|getaddrinfo|gethostbyname|inet_pton|inet_addr|curl)([^A-Za-z0-9_]|$)";

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf = NULL;
    long n;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = malloc((size_t)n + 1);
        if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n)
            buf[n] = '\0';
        else {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    return buf;
}

/* Prints each line of path that matches re. Returns how many. */
static int hits(const char *path, const regex_t *re)
{
    char *text = slurp(path), *save = NULL;
    int n = 0, lineno = 0;

    if (!text) {
        fprintf(stderr, "  cannot read %s\n", path);
        return 1;
    }
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        lineno++;
        if (regexec(re, line, 0, NULL, 0) == 0) {
            fprintf(stderr, "  %s:%d: %s\n", path, lineno, line);
            n++;
        }
    }
    free(text);
    return n;
}

static bool is_source(const char *name)
{
    size_t n = strlen(name);
    return n > 2 && name[n - 2] == '.' && (name[n - 1] == 'c' || name[n - 1] == 'h');
}

typedef void (*visit_fn)(const char *path, void *ctx);

/* Calls fn for every .c/.h under dir. Returns how many files. */
static int walk(const char *dir, visit_fn fn, void *ctx)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int files = 0;

    if (!d) {
        fprintf(stderr, "  cannot open %s (run from the repository root)\n", dir);
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        char path[1024];
        struct stat st;
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            files += walk(path, fn, ctx);
        else if (S_ISREG(st.st_mode) && is_source(e->d_name)) {
            fn(path, ctx);
            files++;
        }
    }
    closedir(d);
    return files;
}

static regex_t compile(const char *pattern)
{
    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED | REG_NOSUB) != 0) {
        fprintf(stderr, "bad regex\n");
        exit(2);
    }
    return re;
}

typedef struct {
    regex_t re;
    int     hits;
    int     web_seen;
} scan_ctx;

static void ui_visit(const char *path, void *ctx)
{
    scan_ctx *c = ctx;
    if (strcmp(path, WEB_FILE) == 0) {
        c->web_seen++;
        return;
    }
    c->hits += hits(path, &c->re);
}

static void core_visit(const char *path, void *ctx)
{
    scan_ctx *c = ctx;
    c->hits += hits(path, &c->re);
}

static void test_only_bouquet_web_does_networking(void)
{
    scan_ctx c = { .re = compile(NETWORK) };
    int files = walk("ui", ui_visit, &c);

    CHECK(files >= 10); /* the scan really saw ui/ */
    CHECK(c.web_seen == 1);
    CHECK(c.hits == 0);
    regfree(&c.re);
}

static void test_the_network_pattern_catches_networking(void)
{
    /* the scan is only as good as its pattern: it must flag these */
    static const char *const bad[] = { "#include <sys/socket.h>", "  fd = socket(AF_INET, SOCK_STREAM, 0);",
                                       "if (connect(fd, sa, n))", "getaddrinfo(host, port, &h, &res);",
                                       "#include <netdb.h>",      "curl_easy_perform(c);" };
    regex_t re = compile(NETWORK);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(regexec(&re, bad[i], 0, NULL, 0) == 0);
    CHECK(regexec(&re, "ui_describe_errno(err, path, out, len);", 0, NULL, 0) != 0);
    regfree(&re);

    re = compile(DIAL_OUT);
    CHECK(regexec(&re, "if (connect(fd, sa, n))", 0, NULL, 0) == 0);
    CHECK(regexec(&re, "fd = socket(AF_INET6, SOCK_STREAM, 0);", 0, NULL, 0) == 0);
    CHECK(regexec(&re, "fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);", 0, NULL, 0) == 0);
    CHECK(regexec(&re, "if (inet_pton(AF_INET6, buf, out) == 1) {", 0, NULL, 0) != 0);
    regfree(&re);
}

static void test_bouquet_web_never_dials_out(void)
{
    regex_t re = compile(DIAL_OUT);

    CHECK(hits(WEB_FILE, &re) == 0);
    regfree(&re);
}

static void test_bouquet_web_only_listens_on_ipv4_numeric(void)
{
    char *text = slurp(WEB_FILE);

    CHECK(text != NULL);
    if (text) {
        CHECK(contains(text, "listen("));
        CHECK(contains(text, "inet_pton(AF_INET, bind_addr"));
        free(text);
    }
}

static void test_c_core_has_no_ip_networking(void)
{
    scan_ctx c = { .re = compile(CORE_IP) };
    int files = walk("src", core_visit, &c) + walk("config", core_visit, &c);

    CHECK(files >= 10);
    CHECK(c.hits == 0);
    regfree(&c.re);
}

int main(void)
{
    RUN(test_only_bouquet_web_does_networking);
    RUN(test_the_network_pattern_catches_networking);
    RUN(test_bouquet_web_never_dials_out);
    RUN(test_bouquet_web_only_listens_on_ipv4_numeric);
    RUN(test_c_core_has_no_ip_networking);
    if (check_failures) {
        fprintf(stderr, "ui_boundary: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
