#define _GNU_SOURCE

#include "daemon.h"

#include <errno.h>
#include <fcntl.h>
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

static const char *prog_name = "daemon";
static int hb_fd = -1;

void daemon_set_name(const char *prog)
{
    prog_name = prog;
}

void daemon_vsay(const char *prefix, const char *fmt, va_list ap)
{
    char buf[DAEMON_LINE_MAX];
    const size_t text_max = sizeof buf - 2; /* room for '\n' and the NUL */
    size_t len, off = 0;
    int n;

    n = snprintf(buf, sizeof buf, "%s: ", prefix);
    len = n < 0 ? 0 : (size_t)n < text_max ? (size_t)n : text_max;
    n = vsnprintf(buf + len, sizeof buf - 1 - len, fmt, ap);
    if (n > 0)
        len += (size_t)n < text_max - len ? (size_t)n : text_max - len;
    buf[len++] = '\n';

    /* Nowhere to report a failed write to stderr; retry only interruptions
     * and short writes (a terminal or file; a pipe takes it whole). */
    while (off < len) {
        ssize_t w = write(STDERR_FILENO, buf + off, len - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return;
        off += (size_t)w;
    }
}

void daemon_say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    daemon_vsay(prog_name, fmt, ap);
    va_end(ap);
}

uint64_t daemon_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uint64_t daemon_now_ms(void)
{
    return daemon_now_ns() / 1000000u;
}

bool daemon_parse_u64(const char *s, uint64_t *out)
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

int daemon_hb_open(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0)
        return -1;
    hb_fd = fd;
    return 0;
}

void daemon_heartbeat(void)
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
        daemon_say("heartbeat pipe: %s, exiting", strerror(errno));
        _exit(DAEMON_EXIT_FATAL);
    }
}

/* Binds and listens on fd. The caller closes fd on failure. */
static int bind_listener(int fd, const struct sockaddr_un *addr, int backlog)
{
    if (unlink(addr->sun_path) != 0 && errno != ENOENT) {
        daemon_say("unlink %s: %s", addr->sun_path, strerror(errno));
        return -1;
    }
    if (bind(fd, (const struct sockaddr *)addr, sizeof *addr) != 0) {
        daemon_say("bind %s: %s", addr->sun_path, strerror(errno));
        return -1;
    }
    if (listen(fd, backlog) != 0) {
        daemon_say("listen: %s", strerror(errno));
        return -1;
    }
    return 0;
}

int daemon_listen(const char *path, int backlog)
{
    struct sockaddr_un addr;
    int fd;

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        daemon_say("socket path too long: %s", path);
        return -1;
    }
    strcpy(addr.sun_path, path);
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        daemon_say("socket: %s", strerror(errno));
        return -1;
    }
    if (bind_listener(fd, &addr, backlog) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int daemon_signalfd(void)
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
