#ifndef PROCUTIL_H
#define PROCUTIL_H

/*
 * Helpers for tests that fork+exec the real daemons (Linux only): process
 * control with heartbeat pipes, a fake sensor client, and a reader for logd's
 * segment file.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

#include "../src/ipc/msg.h"
#include "../src/log/logrec.h"
#include "testutil.h"

#define REC_SZ sizeof(log_record)

static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static inline uint64_t now_ms(void)
{
    return now_ns() / 1000000u;
}

static inline void nap_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

typedef struct {
    char dir[96];
    char logd_sock[160];
    char logicd_sock[160];
    char uuid[160];
    char seg1[160];
} env;

static inline void env_make(env *e)
{
    char tmp[64];
    tmpdir_make(tmp);
    snprintf(e->dir, sizeof e->dir, "%s", tmp);
    snprintf(e->logd_sock, sizeof e->logd_sock, "%s/logd.sock", e->dir);
    snprintf(e->logicd_sock, sizeof e->logicd_sock, "%s/logicd.sock", e->dir);
    snprintf(e->uuid, sizeof e->uuid, "%s/fake_boot_id", e->dir);
    snprintf(e->seg1, sizeof e->seg1, "%s/seg-00000001.log", e->dir);
    write_file(e->uuid, "boot-uuid-1\n", 12);
}

/* ---- child processes ----------------------------------------------------- */

typedef struct {
    pid_t pid;
    bool  reaped;
    int   status;
    int   hb_rd; /* read end of the heartbeat pipe, -1 if closed */
} proc;

static inline bool exited_with(int status, int code)
{
    return status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

/* Starts argv[0] with "--hb-fd N" appended and a heartbeat pipe. stderr appends to err_path. */
static inline void proc_spawn(proc *p, const char *err_path, const char *const argv_in[])
{
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        const char *argv[24];
        char hb[16];
        int n = 0;
        int fd = open(err_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0)
            dup2(fd, 2);
        close(pfd[0]);
        setenv("ASAN_OPTIONS", "exitcode=99:detect_leaks=1", 1);
        setenv("UBSAN_OPTIONS", "print_stacktrace=1", 1);
        for (; argv_in[n] && n < 20; n++)
            argv[n] = argv_in[n];
        snprintf(hb, sizeof hb, "%d", pfd[1]);
        argv[n++] = "--hb-fd";
        argv[n++] = hb;
        argv[n] = NULL;
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
    p->pid = pid;
    p->reaped = false;
    p->status = 0;
    p->hb_rd = pfd[0];
}

/* Heartbeat bytes waiting in the pipe (consumed). */
static inline int proc_heartbeats(proc *p)
{
    char buf[64];
    int total = 0;
    ssize_t n;
    while (p->hb_rd >= 0 && (n = read(p->hb_rd, buf, sizeof buf)) > 0)
        total += (int)n;
    return total;
}

static inline void proc_note(proc *p, int st)
{
    p->reaped = true;
    p->status = st;
    if (p->hb_rd >= 0) {
        close(p->hb_rd);
        p->hb_rd = -1;
    }
    CHECK(!(WIFEXITED(st) && WEXITSTATUS(st) == 99)); /* sanitizer report */
    CHECK(!(WIFSIGNALED(st) && WTERMSIG(st) != SIGKILL && WTERMSIG(st) != SIGTERM));
}

static inline bool proc_alive(proc *p)
{
    int st;
    if (p->reaped)
        return false;
    if (waitpid(p->pid, &st, WNOHANG) == p->pid) {
        proc_note(p, st);
        return false;
    }
    return true;
}

/* Raw status once exited, or -1 on timeout (the process is then killed). */
static inline int proc_wait(proc *p, int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    int st;
    while (now_ms() < end) {
        if (!proc_alive(p))
            return p->status;
        nap_ms(5);
    }
    kill(p->pid, SIGKILL);
    waitpid(p->pid, &st, 0);
    proc_note(p, st);
    CHECK(!"process did not exit in time");
    return -1;
}

static inline void proc_kill9(proc *p)
{
    int st;
    if (p->reaped)
        return;
    kill(p->pid, SIGKILL);
    waitpid(p->pid, &st, 0);
    proc_note(p, st);
}

/* SIGTERM, then the process must exit with `code`. */
static inline void proc_term(proc *p, int code)
{
    if (p->reaped)
        return;
    kill(p->pid, SIGTERM);
    CHECK(exited_with(proc_wait(p, 15000), code));
}

static inline int sanitizer_reports(const env *e)
{
    char path[200];
    size_t n;
    int hits = 0;
    const char *needles[] = { "AddressSanitizer", "LeakSanitizer", "runtime error:" };

    snprintf(path, sizeof path, "%s/proc.err", e->dir);
    if (access(path, F_OK) != 0)
        return 0;
    unsigned char *b = read_file(path, &n);
    char *text = malloc(n + 1);
    memcpy(text, b, n);
    text[n] = '\0';
    free(b);
    for (size_t i = 0; i < sizeof needles / sizeof needles[0]; i++)
        for (const char *q = text; (q = strstr(q, needles[i])) != NULL; q++)
            hits++;
    free(text);
    return hits;
}

/* ---- fake sensor (stands in for pird / scaled) --------------------------- */

typedef struct {
    int      fd;
    int      src;
    uint32_t seq;
} sensor;

static inline int connect_retry(const char *path, int timeout_ms)
{
    struct sockaddr_un addr;
    uint64_t end = now_ms() + (uint64_t)timeout_ms;

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    while (now_ms() < end) {
        int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
            return fd;
        if (fd >= 0)
            close(fd);
        nap_ms(10);
    }
    return -1;
}

static inline bool send_msg(int fd, sm_type t, uint32_t seq, uint64_t mono_ns, int32_t value)
{
    sensor_msg m;
    sm_init(&m, t, seq, mono_ns, value);
    sm_seal(&m);
    return send(fd, &m, sizeof m, MSG_NOSIGNAL) == (ssize_t)sizeof m;
}

static inline void sensor_connect(sensor *s, const char *sock, int src)
{
    s->src = src;
    s->seq = 0;
    s->fd = connect_retry(sock, 10000);
    CHECK(s->fd >= 0);
    if (s->fd >= 0)
        CHECK(send_msg(s->fd, SM_HELLO, 0, now_ns(), src));
}

static inline void sensor_send(sensor *s, sm_type t, int32_t value)
{
    s->seq++;
    if (s->fd >= 0)
        CHECK(send_msg(s->fd, t, s->seq, now_ns(), value));
}

static inline void sensor_close(sensor *s)
{
    if (s->fd >= 0)
        close(s->fd);
    s->fd = -1;
}

/* ---- reading logd's file -------------------------------------------------- */

/* Valid records currently in segment 1 (invalid or partial slots skipped). Caller frees. */
static inline log_record *read_valid(const env *e, size_t *n)
{
    size_t bytes, k = 0;
    log_record *out;

    *n = 0;
    if (access(e->seg1, F_OK) != 0)
        return calloc(1, sizeof *out);
    unsigned char *b = read_file(e->seg1, &bytes);
    out = calloc(bytes / REC_SZ + 1, sizeof *out);
    for (size_t off = 0; off + REC_SZ <= bytes; off += REC_SZ) {
        log_record r;
        memcpy(&r, b + off, sizeof r);
        if (log_rec_valid(&r))
            out[k++] = r;
    }
    free(b);
    *n = k;
    return out;
}

static inline size_t count_type(const env *e, log_type t)
{
    size_t n, c = 0;
    log_record *r = read_valid(e, &n);
    for (size_t i = 0; i < n; i++)
        c += r[i].type == t;
    free(r);
    return c;
}

static inline size_t count_decisions(const env *e)
{
    size_t n, c = 0;
    log_record *r = read_valid(e, &n);
    for (size_t i = 0; i < n; i++)
        c += log_type_is_decision(r[i].type);
    free(r);
    return c;
}

static inline bool wait_decisions(const env *e, size_t want, int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    while (now_ms() < end) {
        if (count_decisions(e) >= want)
            return true;
        nap_ms(20);
    }
    return count_decisions(e) >= want;
}

#endif
