#include "uisys.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

const char *const UI_DAEMONS[UI_N_DAEMONS] = { "logd", "logicd", "scaled", "pird", "alarmd" };

/* Words bouquetd's state_text() uses (src/sup/bouquetd.c). */
static const char *const CHILD_STATES[] = { "starting", "up", "restarting", "OFFLINE" };

#define SHOW_OUT_MAX 16384
#define SHOW_ERR_MAX 1024

static void copy_value(char *dst, size_t len, const char *v, size_t vlen)
{
    if (vlen >= len)
        vlen = len - 1;
    memcpy(dst, v, vlen);
    dst[vlen] = '\0';
}

void ui_parse_show(const char *text, ui_show *out)
{
    static const struct {
        const char *key;
        size_t      off, len;
    } KEYS[] = {
        { "LoadState", offsetof(ui_show, load), sizeof ((ui_show *)0)->load },
        { "ActiveState", offsetof(ui_show, active), sizeof ((ui_show *)0)->active },
        { "SubState", offsetof(ui_show, sub), sizeof ((ui_show *)0)->sub },
        { "MainPID", offsetof(ui_show, main_pid), sizeof ((ui_show *)0)->main_pid },
        { "NRestarts", offsetof(ui_show, n_restarts), sizeof ((ui_show *)0)->n_restarts },
        { "StatusText", offsetof(ui_show, status_text), sizeof ((ui_show *)0)->status_text },
        { "StateChangeTimestampMonotonic", offsetof(ui_show, since), sizeof ((ui_show *)0)->since },
    };
    const char *p = text;

    memset(out, 0, sizeof *out);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *eq = memchr(p, '=', len);

        if (eq) {
            size_t klen = (size_t)(eq - p);
            for (size_t i = 0; i < sizeof KEYS / sizeof KEYS[0]; i++) {
                if (strlen(KEYS[i].key) == klen && memcmp(KEYS[i].key, p, klen) == 0)
                    copy_value((char *)out + KEYS[i].off, KEYS[i].len, eq + 1, len - klen - 1);
            }
        }
        p += len + (nl ? 1 : 0);
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFD);
    return fl < 0 ? -1 : fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        (void)close(*fd); /* pipes we only read: nothing to lose */
        *fd = -1;
    }
}

/* Appends what is readable to buf (dropping what does not fit). Returns 0 on EOF, 1 if open, -1 on error. */
static int drain(int fd, char *buf, size_t cap, size_t *len)
{
    char tmp[1024];
    ssize_t r = read(fd, tmp, sizeof tmp);

    if (r < 0)
        return errno == EINTR || errno == EAGAIN ? 1 : -1;
    if (r == 0)
        return 0;
    for (ssize_t i = 0; i < r && *len + 1 < cap; i++)
        buf[(*len)++] = tmp[i];
    buf[*len] = '\0';
    return 1;
}

static void kill_and_reap(pid_t pid)
{
    (void)kill(-pid, SIGKILL); /* its process group */
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
        ;
}

static void strip(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    while (s[i] && isspace((unsigned char)s[i]))
        i++;
    memmove(s, s + i, n - i + 1);
}

/*
 * Runs argv (argv[0] is systemctl, argv[1] the systemctl verb) with LC_ALL=C,
 * stdin /dev/null, at most timeout_ms; its stdout goes into obuf. Returns 0, or
 * -1 with err saying why (not found, timed out, failed with its stderr).
 */
static int run_systemctl(char *const argv[], int timeout_ms, char *obuf, size_t ocap, char *err, size_t errlen)
{
    const char *systemctl = argv[0], *what = argv[1];
    char *envp[] = { "LC_ALL=C", "PATH=/usr/bin:/bin", NULL };
    int po[2] = { -1, -1 }, pe[2] = { -1, -1 }, px[2] = { -1, -1 };
    char ebuf[SHOW_ERR_MAX] = "";
    size_t olen = 0, elen = 0;
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    int child_errno = 0, status = 0, rc = -1;
    pid_t pid;
    ssize_t r;

    obuf[0] = '\0';
    if (pipe(po) != 0 || pipe(pe) != 0 || pipe(px) != 0 ||
        cloexec(po[0]) || cloexec(po[1]) || cloexec(pe[0]) || cloexec(pe[1]) ||
        cloexec(px[0]) || cloexec(px[1])) {
        snprintf(err, errlen, "systemctl: pipe: %s", strerror(errno));
        goto out;
    }
    pid = fork();
    if (pid < 0) {
        snprintf(err, errlen, "systemctl: fork: %s", strerror(errno));
        goto out;
    }
    if (pid == 0) {
        int e, nul = open("/dev/null", O_RDONLY);
        (void)setpgid(0, 0);
        if (nul < 0 || dup2(nul, 0) < 0 || dup2(po[1], 1) < 0 || dup2(pe[1], 2) < 0)
            _exit(127);
        execve(systemctl, argv, envp);
        e = errno;
        (void)!write(px[1], &e, sizeof e); /* px is close-on-exec: EOF means exec worked */
        _exit(127);
    }
    close_fd(&po[1]);
    close_fd(&pe[1]);
    close_fd(&px[1]);
    do
        r = read(px[0], &child_errno, sizeof child_errno);
    while (r < 0 && errno == EINTR);
    if (r == (ssize_t)sizeof child_errno) {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
        if (child_errno == ENOENT)
            snprintf(err, errlen, "systemctl not found (%s)", systemctl);
        else
            snprintf(err, errlen, "systemctl: %s", strerror(child_errno));
        goto out;
    }

    while (po[0] >= 0 || pe[0] >= 0) {
        struct pollfd pf[2];
        int n = 0, left = (int)(deadline > now_ms() ? deadline - now_ms() : 0), pr;

        if (left == 0) {
            kill_and_reap(pid);
            snprintf(err, errlen, "systemctl %s timed out after %d s", what, timeout_ms / 1000);
            goto out;
        }
        if (po[0] >= 0)
            pf[n++] = (struct pollfd){ .fd = po[0], .events = POLLIN };
        if (pe[0] >= 0)
            pf[n++] = (struct pollfd){ .fd = pe[0], .events = POLLIN };
        pr = poll(pf, (nfds_t)n, left);
        if (pr < 0 && errno != EINTR) {
            kill_and_reap(pid);
            snprintf(err, errlen, "systemctl: poll: %s", strerror(errno));
            goto out;
        }
        for (int i = 0; pr > 0 && i < n; i++) {
            int *fd, d;
            if (!pf[i].revents)
                continue;
            fd = pf[i].fd == po[0] ? &po[0] : &pe[0];
            d = fd == &po[0] ? drain(*fd, obuf, ocap, &olen) : drain(*fd, ebuf, sizeof ebuf, &elen);
            if (d <= 0)
                close_fd(fd);
        }
    }
    for (;;) { /* both pipes closed: it is exiting; reap it within the deadline */
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            break;
        if (w < 0 && errno != EINTR) {
            snprintf(err, errlen, "systemctl: waitpid: %s", strerror(errno));
            goto out;
        }
        if (now_ms() >= deadline) {
            kill_and_reap(pid);
            snprintf(err, errlen, "systemctl %s timed out after %d s", what, timeout_ms / 1000);
            goto out;
        }
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        strip(ebuf);
        if (ebuf[0])
            snprintf(err, errlen, "systemctl %s failed: %s", what, ebuf);
        else if (WIFEXITED(status))
            snprintf(err, errlen, "systemctl %s failed: %d", what, WEXITSTATUS(status));
        else
            snprintf(err, errlen, "systemctl %s failed: signal %d", what, WTERMSIG(status));
        goto out;
    }
    rc = 0;
out:
    close_fd(&po[0]);
    close_fd(&po[1]);
    close_fd(&pe[0]);
    close_fd(&pe[1]);
    close_fd(&px[0]);
    close_fd(&px[1]);
    return rc;
}

int ui_systemctl_show(const char *systemctl, const char *unit, ui_show *out, char *err, size_t errlen)
{
    char *const argv[] = { (char *)systemctl, "show", (char *)unit, "--no-pager",
                           "--property=" UI_SHOW_PROPERTIES, NULL };
    char *obuf;
    int rc;

    memset(out, 0, sizeof *out);
    obuf = malloc(SHOW_OUT_MAX);
    if (!obuf) {
        snprintf(err, errlen, "systemctl: out of memory");
        return -1;
    }
    rc = run_systemctl(argv, UI_SHOW_TIMEOUT_MS, obuf, SHOW_OUT_MAX, err, errlen);
    if (rc == 0)
        ui_parse_show(obuf, out);
    free(obuf);
    return rc;
}

bool ui_control_action_valid(const char *action)
{
    return action && (strcmp(action, "start") == 0 || strcmp(action, "stop") == 0 ||
                      strcmp(action, "restart") == 0);
}

int ui_systemctl_control(const char *systemctl, const char *action, const char *unit, char *err, size_t errlen)
{
    char *const argv[] = { (char *)systemctl, (char *)action, "--no-ask-password", (char *)unit, NULL };
    char obuf[SHOW_ERR_MAX];

    if (!ui_control_action_valid(action)) {
        snprintf(err, errlen, "systemctl: refusing action '%s' (only start, stop, restart)",
                 action ? action : "(none)");
        return -1;
    }
    return run_systemctl(argv, UI_CONTROL_TIMEOUT_MS, obuf, sizeof obuf, err, errlen);
}

int ui_run_tool(char *const argv[], char *err, size_t errlen)
{
    struct sigaction ign, old_int, old_quit;
    int px[2] = { -1, -1 }, child_errno = 0, status = 0, rc = -1;
    pid_t pid;
    ssize_t r;

    if (pipe(px) != 0 || cloexec(px[0]) || cloexec(px[1])) {
        snprintf(err, errlen, "%s: pipe: %s", argv[0], strerror(errno));
        close_fd(&px[0]);
        close_fd(&px[1]);
        return -1;
    }
    /* Like system(): the terminal's Ctrl-C is for the tool, not for us. */
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    if (sigaction(SIGINT, &ign, &old_int) != 0) {
        snprintf(err, errlen, "%s: sigaction: %s", argv[0], strerror(errno));
        close_fd(&px[0]);
        close_fd(&px[1]);
        return -1;
    }
    if (sigaction(SIGQUIT, &ign, &old_quit) != 0) {
        snprintf(err, errlen, "%s: sigaction: %s", argv[0], strerror(errno));
        (void)sigaction(SIGINT, &old_int, NULL);
        close_fd(&px[0]);
        close_fd(&px[1]);
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        snprintf(err, errlen, "%s: fork: %s", argv[0], strerror(errno));
        goto out;
    }
    if (pid == 0) {
        int e;
        (void)sigaction(SIGINT, &old_int, NULL);
        (void)sigaction(SIGQUIT, &old_quit, NULL);
        execv(argv[0], argv);
        e = errno;
        (void)!write(px[1], &e, sizeof e); /* px is close-on-exec: EOF means exec worked */
        _exit(127);
    }
    close_fd(&px[1]);
    do
        r = read(px[0], &child_errno, sizeof child_errno);
    while (r < 0 && errno == EINTR);
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            snprintf(err, errlen, "%s: waitpid: %s", argv[0], strerror(errno));
            goto out;
        }
    }
    if (r == (ssize_t)sizeof child_errno) {
        if (child_errno == ENOENT)
            snprintf(err, errlen, "%s not found (install it, or point --bin-dir at it)", argv[0]);
        else
            snprintf(err, errlen, "%s: %s", argv[0], strerror(child_errno));
        goto out;
    }
    rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
out:
    (void)sigaction(SIGINT, &old_int, NULL);
    (void)sigaction(SIGQUIT, &old_quit, NULL);
    close_fd(&px[0]);
    close_fd(&px[1]);
    return rc;
}

bool ui_parse_status_text(const char *text, const char *states[UI_N_DAEMONS])
{
    char buf[1024], *item, *save = NULL;

    for (int i = 0; i < UI_N_DAEMONS; i++)
        states[i] = NULL;
    snprintf(buf, sizeof buf, "%s", text);
    strip(buf);
    if (buf[0] == '\0')
        return false;
    if (strcmp(buf, "no children") == 0)
        return true;
    for (item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        char *state;
        strip(item);
        state = strchr(item, ' ');
        if (state)
            *state++ = '\0';
        else
            state = "";
        for (int i = 0; i < UI_N_DAEMONS; i++) {
            if (strcmp(item, UI_DAEMONS[i]) != 0)
                continue;
            states[i] = "unknown";
            for (size_t k = 0; k < sizeof CHILD_STATES / sizeof CHILD_STATES[0]; k++)
                if (strcmp(state, CHILD_STATES[k]) == 0)
                    states[i] = CHILD_STATES[k];
        }
    }
    return true;
}

/* Reads a small text file whole. Returns length, or -1. */
static long read_small(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t got = 0;

    if (fd < 0)
        return -1;
    while (got + 1 < cap) {
        ssize_t r = read(fd, buf + got, cap - 1 - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            (void)close(fd);
            return -1;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    (void)close(fd); /* read-only */
    buf[got] = '\0';
    return (long)got;
}

int ui_boot_seconds(const char *proc_root, double *out)
{
    char path[512], buf[128], *end;

    snprintf(path, sizeof path, "%s/uptime", proc_root);
    if (read_small(path, buf, sizeof buf) < 0)
        return -1;
    errno = 0;
    *out = strtod(buf, &end);
    return end == buf || errno ? -1 : 0;
}

static long count_entries(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    long n = 0;

    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            n++;
    closedir(d);
    return n;
}

bool ui_read_proc(const char *proc_root, int pid, long clk_tck, ui_proc *out)
{
    char path[512], stat[4096], status[4096];
    char *open_paren, *close_paren, *tok, *save = NULL, *line;
    unsigned long long f[20];
    int nf = 0;
    size_t clen;

    memset(out, 0, sizeof *out);
    snprintf(path, sizeof path, "%s/%d/stat", proc_root, pid);
    if (read_small(path, stat, sizeof stat) < 0)
        return false;
    snprintf(path, sizeof path, "%s/%d/status", proc_root, pid);
    if (read_small(path, status, sizeof status) < 0)
        return false;

    /* "pid (comm) state ppid ..."; comm may hold spaces and parens: split at the last ')' */
    open_paren = strchr(stat, '(');
    close_paren = strrchr(stat, ')');
    if (!open_paren || !close_paren || close_paren < open_paren || clk_tck <= 0)
        return false;
    clen = (size_t)(close_paren - open_paren - 1);
    copy_value(out->comm, sizeof out->comm, open_paren + 1, clen);
    for (tok = strtok_r(close_paren + 1, " \n", &save); tok && nf < 20; tok = strtok_r(NULL, " \n", &save)) {
        if (nf == 0) {
            out->state = tok[0];
            f[nf] = 0;
        } else {
            f[nf] = strtoull(tok, NULL, 10);
        }
        nf++;
    }
    if (nf < 20)
        return false;
    out->pid = pid;
    out->ppid = (int)f[1];
    out->cpu_s = (double)(f[11] + f[12]) / (double)clk_tck; /* utime + stime (fields 14, 15) */
    out->start_s = (double)f[19] / (double)clk_tck;         /* starttime (field 22), since boot */
    out->rss_kb = -1;
    for (line = status; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            out->rss_kb = strtol(line + 6, NULL, 10);
            break;
        }
    }
    snprintf(path, sizeof path, "%s/%d/fd", proc_root, pid);
    out->fds = count_entries(path);
    return true;
}

int ui_children(const char *proc_root, int ppid, long clk_tck, ui_proc *out, int max)
{
    DIR *d = opendir(proc_root);
    struct dirent *e;
    int n = 0;

    if (!d)
        return 0;
    while (n < max && (e = readdir(d)) != NULL) {
        const char *s = e->d_name;
        bool digits = *s != '\0';
        for (; *s; s++)
            if (!isdigit((unsigned char)*s))
                digits = false;
        if (digits && ui_read_proc(proc_root, atoi(e->d_name), clk_tck, &out[n]) && out[n].ppid == ppid)
            n++;
    }
    closedir(d);
    return n;
}

int ui_find_by_comm(const char *proc_root, const char *comm, long clk_tck, ui_proc *out)
{
    DIR *d = opendir(proc_root);
    struct dirent *e;
    ui_proc p;
    int n = 0;

    memset(out, 0, sizeof *out);
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        const char *s = e->d_name;
        bool digits = *s != '\0';
        for (; *s; s++)
            if (!isdigit((unsigned char)*s))
                digits = false;
        if (!digits || !ui_read_proc(proc_root, atoi(e->d_name), clk_tck, &p))
            continue;
        if (strcmp(p.comm, comm) != 0 || p.state == 'Z')
            continue;
        if (n == 0)
            *out = p;
        n++;
    }
    closedir(d);
    return n;
}

static int real_show(ui_machine *m, const char *unit, ui_show *out, char *err, size_t errlen)
{
    return ui_systemctl_show(m->systemctl, unit, out, err, errlen);
}

static int real_control(ui_machine *m, const char *action, const char *unit, char *err, size_t errlen)
{
    return ui_systemctl_control(m->systemctl, action, unit, err, errlen);
}

static int real_run_tool(ui_machine *m, char *const argv[], char *err, size_t errlen)
{
    (void)m;
    return ui_run_tool(argv, err, errlen);
}

static uint64_t real_mono_ns(ui_machine *m)
{
    struct timespec ts;
    (void)m;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static double real_wall_s(ui_machine *m)
{
    struct timespec ts;
    (void)m;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void ui_machine_real(ui_machine *m)
{
    long tck = sysconf(_SC_CLK_TCK);

    memset(m, 0, sizeof *m);
    m->proc_root = "/proc";
    m->boot_id_path = "/proc/sys/kernel/random/boot_id";
    m->systemctl = UI_SYSTEMCTL;
    m->clk_tck = tck > 0 ? tck : 100;
    m->systemd_show = real_show;
    m->systemd_control = real_control;
    m->run_tool = real_run_tool;
    m->mono_ns = real_mono_ns;
    m->wall_s = real_wall_s;
}
