#ifndef SUPERVISOR_UTIL_H
#define SUPERVISOR_UTIL_H

/*
 * Helpers for the bouquetd process tests (Linux only): a scratch tree with
 * fakechild symlinked under each daemon's name, a fake systemd notify socket,
 * bouquetd start/stop, and readers for the fake children's events.log and
 * bouquetd's stderr.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

#include "../src/sup/child.h"
#include "testutil.h"

static inline uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static inline void nap_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/*
 * The fake systemd must keep reading: sd_notify() blocks when the socket's queue is full,
 * exactly as it would if systemd stopped reading. env_make() registers the env here and
 * every wait in the tests drains it.
 */
static void *pump_env;
static void pump_all(void);

static inline void nap_pump(long ms)
{
    uint64_t end = now_ms() + (uint64_t)ms;
    while (now_ms() < end) {
        pump_all();
        nap_ms(ms < 5 ? ms : 5);
    }
    pump_all();
}

/* Evaluates expr every 5 ms until it is true or `ms` pass. Yields the last value. */
#define WAIT_FOR(expr, ms)                                  \
    ({                                                      \
        bool ok_ = false;                                   \
        uint64_t end_ = now_ms() + (uint64_t)(ms);          \
        while (!(ok_ = (expr)) && now_ms() < end_)          \
            nap_pump(5);                                    \
        ok_;                                                \
    })

static const char *const kNames[CH_COUNT] = { "logd", "logicd", "scaled", "pird", "alarmd" };

typedef struct {
    char dir[160];     /* absolute */
    char bin[200];
    char run[200];
    char data[200];
    char notify[200];
    char err[200];     /* bouquetd's stderr */
    char events[200];  /* the fakes' events.log */
    char fake[200];    /* realpath of the fakechild binary */
    int  nfd;          /* notify socket */
    pid_t pid;         /* bouquetd, 0 if not running */
    int  n_ready, n_watchdog, n_stopping;
    char status[256];       /* last STATUS= */
    char status_hist[4096]; /* every STATUS=, '|' separated */
} senv;

static inline void env_path(const senv *e, char *out, size_t n, const char *rel)
{
    snprintf(out, n, "%s/%s", e->dir, rel);
}

/* Links every daemon name except `missing` (may be NULL) to fakechild. */
static inline void env_link(senv *e, const char *missing)
{
    for (int i = 0; i < CH_COUNT; i++) {
        char path[260];
        if (missing && strcmp(missing, kNames[i]) == 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", e->bin, kNames[i]);
        if (symlink(e->fake, path) != 0 && errno != EEXIST) {
            perror("symlink");
            exit(2);
        }
    }
}

static inline void env_make(senv *e, const char *fakechild, const char *missing)
{
    char tmp[64], real[PATH_MAX];

    memset(e, 0, sizeof *e);
    tmpdir_make(tmp);
    if (!realpath(tmp, real) || strlen(real) >= sizeof e->dir) {
        perror("realpath dir");
        exit(2);
    }
    snprintf(e->dir, sizeof e->dir, "%.159s", real); /* length checked above */
    if (!realpath(fakechild, real) || strlen(real) >= sizeof e->fake) {
        perror("realpath fakechild");
        exit(2);
    }
    snprintf(e->fake, sizeof e->fake, "%.199s", real);
    snprintf(e->bin, sizeof e->bin, "%s/bin", e->dir);
    snprintf(e->run, sizeof e->run, "%s/run", e->dir);
    snprintf(e->data, sizeof e->data, "%s/data", e->dir);
    snprintf(e->notify, sizeof e->notify, "%s/notify.sock", e->dir);
    snprintf(e->err, sizeof e->err, "%s/sup.err", e->dir);
    snprintf(e->events, sizeof e->events, "%s/events.log", e->dir);
    if (mkdir(e->bin, 0755) != 0 || mkdir(e->data, 0755) != 0) {
        perror("mkdir");
        exit(2);
    }
    env_link(e, missing);

    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(e->notify) >= sizeof a.sun_path) {
        fprintf(stderr, "notify socket path too long: %s\n", e->notify);
        exit(2);
    }
    strcpy(a.sun_path, e->notify);
    e->nfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (e->nfd < 0 || bind(e->nfd, (struct sockaddr *)&a, sizeof a) != 0) {
        perror("notify socket");
        exit(2);
    }
    pump_env = e;
}

static inline void rm_files_in(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    char path[512];

    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        unlink(path);
    }
    closedir(d);
}

static inline void env_remove(senv *e)
{
    pump_env = NULL;
    close(e->nfd);
    rm_files_in(e->bin);
    rm_files_in(e->run);
    rm_files_in(e->data);
    rmdir(e->bin);
    rmdir(e->run);
    rmdir(e->data);
    tmpdir_remove(e->dir);
}

/* ---- fake systemd -------------------------------------------------------- */

static inline void notify_pump(senv *e)
{
    char buf[240]; /* longer than any message bouquetd sends; the rest would be cut off */
    ssize_t n;

    while ((n = recv(e->nfd, buf, sizeof buf - 1, 0)) > 0) {
        buf[n] = '\0';
        if (strcmp(buf, "READY=1") == 0) {
            e->n_ready++;
        } else if (strcmp(buf, "WATCHDOG=1") == 0) {
            e->n_watchdog++;
        } else if (strcmp(buf, "STOPPING=1") == 0) {
            e->n_stopping++;
        } else if (strncmp(buf, "STATUS=", 7) == 0) {
            snprintf(e->status, sizeof e->status, "%s", buf + 7);
            size_t used = strlen(e->status_hist);
            snprintf(e->status_hist + used, sizeof e->status_hist - used, "%s|", buf + 7);
        }
    }
}

static void pump_all(void)
{
    if (pump_env)
        notify_pump(pump_env);
}

/* ---- bouquetd ------------------------------------------------------------ */

typedef struct {
    const char *extra[24];  /* appended after the defaults, so they override them */
    long        watchdog_usec;
    long        nproc_soft;   /* 0 = leave alone */
    long        nofile_soft;
} startopts;

static inline void env_start(senv *e, const char *bouquetd, const startopts *so)
{
    pid_t pid = fork();

    if (pid == 0) {
        const char *argv[64];
        int n = 0;
        int fd = open(e->err, O_WRONLY | O_CREAT | O_APPEND, 0644);

        if (fd >= 0 && fd != STDERR_FILENO) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        setenv("BOUQUET_FAKE_DIR", e->dir, 1);
        setenv("NOTIFY_SOCKET", e->notify, 1);
        setenv("ASAN_OPTIONS", "exitcode=99:detect_leaks=1", 1);
        setenv("UBSAN_OPTIONS", "print_stacktrace=1", 1);
        unsetenv("WATCHDOG_PID");
        unsetenv("WATCHDOG_USEC");
        if (so && so->watchdog_usec > 0) {
            char v[24];
            snprintf(v, sizeof v, "%ld", so->watchdog_usec);
            setenv("WATCHDOG_USEC", v, 1);
        }
        if (so && so->nproc_soft > 0) {
            struct rlimit rl;
            getrlimit(RLIMIT_NPROC, &rl);
            rl.rlim_cur = (rlim_t)so->nproc_soft;
            setrlimit(RLIMIT_NPROC, &rl);
        }
        if (so && so->nofile_soft > 0) {
            struct rlimit rl;
            getrlimit(RLIMIT_NOFILE, &rl);
            rl.rlim_cur = (rlim_t)so->nofile_soft;
            setrlimit(RLIMIT_NOFILE, &rl);
        }
        argv[n++] = bouquetd;
        argv[n++] = "--bindir";  argv[n++] = e->bin;
        argv[n++] = "--rundir";  argv[n++] = e->run;
        argv[n++] = "--datadir"; argv[n++] = e->data;
        argv[n++] = "--backoff-base-ms";  argv[n++] = "20";
        argv[n++] = "--backoff-cap-ms";   argv[n++] = "100";
        argv[n++] = "--hb-timeout-ms";    argv[n++] = "400";
        argv[n++] = "--start-grace-ms";   argv[n++] = "1500";
        argv[n++] = "--stable-ms";        argv[n++] = "3000";
        argv[n++] = "--stop-timeout-ms";  argv[n++] = "600";
        argv[n++] = "--ready-grace-ms";   argv[n++] = "2500";
        argv[n++] = "--offline-retry-ms"; argv[n++] = "700";
        argv[n++] = "--storm-window-ms";  argv[n++] = "60000";
        argv[n++] = "--storm-max";        argv[n++] = "5";
        for (int i = 0; so && so->extra[i] && n < 62; i++)
            argv[n++] = so->extra[i];
        argv[n] = NULL;
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    e->pid = pid;
}

/* Raw status once bouquetd has exited, or -1 on timeout (it is then killed). */
static inline int env_wait_exit(senv *e, int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    int st;

    while (now_ms() < end) {
        if (waitpid(e->pid, &st, WNOHANG) == e->pid) {
            e->pid = 0;
            return st;
        }
        nap_pump(5);
    }
    kill(e->pid, SIGKILL);
    waitpid(e->pid, &st, 0);
    e->pid = 0;
    return -1;
}

static inline bool exited_with(int st, int code)
{
    return st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == code;
}

/* SIGTERM and require a clean exit. */
static inline void env_stop(senv *e)
{
    if (e->pid <= 0)
        return;
    kill(e->pid, SIGTERM);
    CHECK(exited_with(env_wait_exit(e, 15000), 0));
}

/* ---- fake child control -------------------------------------------------- */

static inline void set_mode(const senv *e, const char *name, const char *text)
{
    char path[260];
    snprintf(path, sizeof path, "%s/%s.mode", e->dir, name);
    write_file(path, text, strlen(text));
}

static inline void clear_mode(const senv *e, const char *name)
{
    char path[260];
    snprintf(path, sizeof path, "%s/%s.mode", e->dir, name);
    unlink(path);
}

/* ---- reading what happened ----------------------------------------------- */

#define EV_MAX 8192

typedef struct {
    char     name[16];
    int      pid;
    char     kind[8];
    uint64_t ms;
} event;

static event ev_buf[EV_MAX];

/* Loads events.log into ev_buf; returns the number of events. */
static inline int ev_load(const senv *e)
{
    FILE *f = fopen(e->events, "r");
    int n = 0;

    if (!f)
        return 0;
    while (n < EV_MAX) {
        unsigned long long ms;
        if (fscanf(f, "%15s %d %7s %llu", ev_buf[n].name, &ev_buf[n].pid, ev_buf[n].kind, &ms) != 4)
            break;
        ev_buf[n].ms = ms;
        n++;
    }
    fclose(f);
    return n;
}

static inline int ev_count(const senv *e, const char *name, const char *kind)
{
    int n = ev_load(e), c = 0;
    for (int i = 0; i < n; i++)
        c += strcmp(ev_buf[i].name, name) == 0 && strcmp(ev_buf[i].kind, kind) == 0;
    return c;
}

/* Pid of the latest START of `name`, 0 if none. */
static inline int ev_last_pid(const senv *e, const char *name)
{
    int n = ev_load(e), pid = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(ev_buf[i].name, name) == 0 && strcmp(ev_buf[i].kind, "START") == 0)
            pid = ev_buf[i].pid;
    return pid;
}

/* ms of the first event of this kind, 0 if none. */
static inline uint64_t ev_first_ms(const senv *e, const char *name, const char *kind)
{
    int n = ev_load(e);
    for (int i = 0; i < n; i++)
        if (strcmp(ev_buf[i].name, name) == 0 && strcmp(ev_buf[i].kind, kind) == 0)
            return ev_buf[i].ms;
    return 0;
}

/* bouquetd's stderr so far. Caller frees. */
static inline char *err_text(const senv *e)
{
    size_t n = 0;
    unsigned char *b;
    char *t;

    if (access(e->err, F_OK) != 0)
        return calloc(1, 1);
    b = read_file(e->err, &n);
    t = malloc(n + 1);
    if (!t) {
        exit(2);
    }
    memcpy(t, b, n);
    t[n] = '\0';
    free(b);
    return t;
}

static inline int count_in(const char *text, const char *needle)
{
    int c = 0;
    for (const char *q = text; (q = strstr(q, needle)) != NULL; q++)
        c++;
    return c;
}

static inline int err_count(const senv *e, const char *needle)
{
    char *t = err_text(e);
    int c = count_in(t, needle);
    free(t);
    return c;
}

/* Pid from the last "<name> pid <pid> started" line of bouquetd's log, 0 if none. Unlike
 * events.log this does not depend on the fake having run far enough to write its START. */
static inline int started_pid(const senv *e, const char *name)
{
    char *t = err_text(e);
    char needle[48];
    int pid = 0;

    snprintf(needle, sizeof needle, "%s pid ", name);
    for (const char *q = t; (q = strstr(q, needle)) != NULL; q++) {
        int p;
        char word[16];
        if (sscanf(q + strlen(needle), "%d %15s", &p, word) == 2 && strcmp(word, "started") == 0)
            pid = p;
    }
    free(t);
    return pid;
}

/* "<name> pid <pid> up" is in bouquetd's log. */
static inline bool pid_reported_up(const senv *e, const char *name, int pid)
{
    char needle[64];
    snprintf(needle, sizeof needle, "%s pid %d up", name, pid);
    return pid > 0 && err_count(e, needle) > 0;
}

static inline bool up_now(const senv *e, const char *name)
{
    return pid_reported_up(e, name, ev_last_pid(e, name));
}

static inline bool all_up(const senv *e)
{
    for (int i = 0; i < CH_COUNT; i++)
        if (!up_now(e, kNames[i]))
            return false;
    return true;
}

/* ---- /proc ---------------------------------------------------------------- */

/* State letter from /proc/<pid>/stat, 0 if the process does not exist. */
static inline char proc_state(int pid)
{
    char path[48], line[512];
    FILE *f;
    char *p;

    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    f = fopen(path, "r");
    if (!f)
        return 0;
    p = fgets(line, sizeof line, f) ? strrchr(line, ')') : NULL;
    fclose(f);
    return (p && p[1] == ' ') ? p[2] : 0;
}

/* Gone, or only a zombie someone else has yet to reap. */
static inline bool pid_gone(int pid)
{
    char s = proc_state(pid);
    return s == 0 || s == 'Z';
}

static inline int fd_count(int pid)
{
    char path[48];
    DIR *d;
    struct dirent *de;
    int n = 0;

    snprintf(path, sizeof path, "/proc/%d/fd", pid);
    d = opendir(path);
    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL)
        n += de->d_name[0] != '.';
    closedir(d);
    return n;
}

/* Zombie children of `parent`. */
static inline int zombie_children(int parent)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    int z = 0;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL) {
        char path[320], line[512];
        FILE *f;
        char *p;
        int ppid;
        char st;

        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        snprintf(path, sizeof path, "/proc/%s/stat", de->d_name);
        f = fopen(path, "r");
        if (!f)
            continue;
        p = fgets(line, sizeof line, f) ? strrchr(line, ')') : NULL;
        fclose(f);
        if (p && sscanf(p + 2, "%c %d", &st, &ppid) == 2 && ppid == parent && st == 'Z')
            z++;
    }
    closedir(d);
    return z;
}

#endif
