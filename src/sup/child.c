#define _GNU_SOURCE

#include "child.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *const NAMES[CH_COUNT] = { "logd", "logicd", "scaled", "pird", "alarmd" };

const char *child_name(child_id id)
{
    return (unsigned)id < CH_COUNT ? NAMES[id] : "?";
}

bool child_from_name(const char *name, child_id *out)
{
    for (int i = 0; i < CH_COUNT; i++) {
        if (strcmp(name, NAMES[i]) == 0) {
            *out = (child_id)i;
            return true;
        }
    }
    return false;
}

static int add_arg(child_cmd *c, const char *s)
{
    int n;

    if (c->argc >= CHILD_ARGV_MAX)
        return -1;
    n = snprintf(c->strs[c->argc], sizeof c->strs[0], "%s", s);
    if (n < 0 || (size_t)n >= sizeof c->strs[0])
        return -1;
    c->argc++;
    return 0;
}

static int add_path(child_cmd *c, const char *flag, const char *dir, const char *file)
{
    char buf[sizeof c->strs[0]];
    int n = snprintf(buf, sizeof buf, "%s/%s", dir, file);

    if (n < 0 || (size_t)n >= sizeof buf)
        return -1;
    return add_arg(c, flag) == 0 && add_arg(c, buf) == 0 ? 0 : -1;
}

static int add_value(child_cmd *c, const char *flag, const char *value)
{
    return add_arg(c, flag) == 0 && add_arg(c, value) == 0 ? 0 : -1;
}

int child_build_cmd(const sup_paths *p, child_id id, int hb_fd, child_cmd *out)
{
    char bin[sizeof out->strs[0]], num[16];
    int rc = 0;

    if ((unsigned)id >= CH_COUNT)
        return -1;
    memset(out, 0, sizeof *out);
    if (p->bin_override[id][0])
        snprintf(bin, sizeof bin, "%s", p->bin_override[id]);
    else if (snprintf(bin, sizeof bin, "%s/%s", p->bindir, child_name(id)) >= (int)sizeof bin)
        return -1;
    rc |= add_arg(out, bin);

    switch (id) {
    case CH_LOGD:
        rc |= add_value(out, "--dir", p->datadir);
        rc |= add_path(out, "--sock", p->rundir, "logd.sock");
        break;
    case CH_LOGICD:
        rc |= add_path(out, "--sock", p->rundir, "logicd.sock");
        rc |= add_path(out, "--logd-sock", p->rundir, "logd.sock");
        break;
    case CH_SCALED:
    case CH_PIRD:
    case CH_ALARMD:
        /* Placeholder: these daemons do not exist yet. Jordan confirms their flags. */
        rc |= add_path(out, "--sock", p->rundir, "logicd.sock");
        break;
    case CH_COUNT:
        return -1;
    }
    snprintf(num, sizeof num, "%d", hb_fd);
    rc |= add_value(out, "--hb-fd", num);
    return rc == 0 ? 0 : -1;
}

int child_make_pipe(int fds[2])
{
    int fl;

    if (pipe2(fds, O_CLOEXEC) != 0)
        return -1;
    fl = fcntl(fds[0], F_GETFL);
    if (fl < 0 || fcntl(fds[0], F_SETFL, fl | O_NONBLOCK) != 0) {
        int e = errno;
        close(fds[0]);
        close(fds[1]);
        errno = e;
        return -1;
    }
    return 0;
}

/* Runs in the forked child; never returns. Only async-signal-safe calls. */
static void child_exec(const char *const argv[], int hb_wr, int errfd) __attribute__((noreturn));

static void child_exec(const char *const argv[], int hb_wr, int errfd)
{
    sigset_t none;
    int devnull, e;

    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);

    devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0 && devnull != STDIN_FILENO) {
        dup2(devnull, STDIN_FILENO);
        close(devnull);
    }
    /* The one fd this child may keep: its own heartbeat pipe. Everything else is CLOEXEC. */
    fcntl(hb_wr, F_SETFD, 0);

    execv(argv[0], (char *const *)argv);
    e = errno;
    if (write(errfd, &e, sizeof e) < 0)
        e = 0;
    _exit(127);
}

int child_spawn(const child_cmd *cmd, int hb_wr, pid_t *pid_out)
{
    const char *argv[CHILD_ARGV_MAX + 1];
    int ep[2], err = 0;
    ssize_t n;
    pid_t pid;

    if (cmd->argc < 1 || cmd->argc > CHILD_ARGV_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (int i = 0; i < cmd->argc; i++)
        argv[i] = cmd->strs[i];
    argv[cmd->argc] = NULL;
    if (pipe2(ep, O_CLOEXEC) != 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        int e = errno;
        close(ep[0]);
        close(ep[1]);
        errno = e;
        return -1;
    }
    if (pid == 0)
        child_exec(argv, hb_wr, ep[1]);

    close(ep[1]);
    do {
        n = read(ep[0], &err, sizeof err); /* EOF: exec succeeded and closed the pipe */
    } while (n < 0 && errno == EINTR);
    close(ep[0]);

    if (n == (ssize_t)sizeof err || n < 0) {
        int st;
        if (n < 0)
            err = errno;
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        errno = err;
        return -1;
    }
    *pid_out = pid;
    return 0;
}

void child_describe_status(int wait_status, char *buf, size_t n)
{
    if (WIFEXITED(wait_status))
        snprintf(buf, n, "exited with code %d", WEXITSTATUS(wait_status));
    else if (WIFSIGNALED(wait_status))
        snprintf(buf, n, "killed by signal %d (%s)", WTERMSIG(wait_status),
                 strsignal(WTERMSIG(wait_status)));
    else
        snprintf(buf, n, "unknown status 0x%x", (unsigned)wait_status);
}

bool child_status_is_config_error(int wait_status)
{
    return WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == CHILD_EXIT_CONFIG;
}
