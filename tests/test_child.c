/*
 * child.c: command lines, status text, and what a spawned child inherits.
 * Linux only. Usage: test_child <path-to-fakechild>
 */
#define _XOPEN_SOURCE 700 /* realpath */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#include "../src/sup/child.h"
#include "testutil.h"

static const char *fakechild;
static char fdir[64];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static sup_paths paths(void)
{
    sup_paths p;
    memset(&p, 0, sizeof p);
    snprintf(p.bindir, sizeof p.bindir, "/usr/lib/bouquet");
    snprintf(p.rundir, sizeof p.rundir, "/run/bouquet");
    snprintf(p.datadir, sizeof p.datadir, "/var/lib/bouquet");
    return p;
}

static void test_names(void)
{
    child_id id;
    for (int i = 0; i < CH_COUNT; i++) {
        CHECK(child_from_name(child_name((child_id)i), &id) && id == (child_id)i);
    }
    CHECK(!child_from_name("bouquetd", &id));
    CHECK(!child_from_name("", &id));
    CHECK(strcmp(child_name(CH_LOGD), "logd") == 0);
    CHECK(strcmp(child_name((child_id)99), "?") == 0);
}

static void test_command_lines(void)
{
    sup_paths p = paths();
    child_cmd c;

    CHECK(child_build_cmd(&p, CH_LOGD, 7, &c) == 0);
    CHECK(c.argc == 7);
    CHECK(strcmp(c.strs[0], "/usr/lib/bouquet/logd") == 0);
    CHECK(strcmp(c.strs[1], "--dir") == 0 && strcmp(c.strs[2], "/var/lib/bouquet") == 0);
    CHECK(strcmp(c.strs[3], "--sock") == 0 && strcmp(c.strs[4], "/run/bouquet/logd.sock") == 0);
    CHECK(strcmp(c.strs[5], "--hb-fd") == 0 && strcmp(c.strs[6], "7") == 0);

    CHECK(child_build_cmd(&p, CH_LOGICD, 9, &c) == 0);
    CHECK(strcmp(c.strs[2], "/run/bouquet/logicd.sock") == 0);
    CHECK(strcmp(c.strs[4], "/run/bouquet/logd.sock") == 0);
    CHECK(strcmp(c.strs[c.argc - 1], "9") == 0);

    for (int i = CH_SCALED; i < CH_COUNT; i++) {
        CHECK(child_build_cmd(&p, (child_id)i, 5, &c) == 0);
        CHECK(strcmp(c.strs[c.argc - 2], "--hb-fd") == 0);
    }

    snprintf(p.bin_override[CH_LOGD], sizeof p.bin_override[0], "/tmp/fake-logd");
    CHECK(child_build_cmd(&p, CH_LOGD, 7, &c) == 0 && strcmp(c.strs[0], "/tmp/fake-logd") == 0);
    CHECK(child_build_cmd(&p, CH_COUNT, 7, &c) == -1);
}

static void test_maximum_length_paths_build_intact(void)
{
    sup_paths p = paths();
    child_cmd c;

    memset(p.rundir, 'r', sizeof p.rundir - 1);
    p.rundir[sizeof p.rundir - 1] = '\0';
    CHECK(child_build_cmd(&p, CH_LOGD, 7, &c) == 0);
    CHECK(strlen(c.strs[4]) == sizeof p.rundir - 1 + strlen("/logd.sock")); /* nothing truncated */

    p = paths();
    memset(p.bin_override[CH_LOGICD], 'x', sizeof p.bin_override[0] - 1);
    CHECK(child_build_cmd(&p, CH_LOGICD, 7, &c) == 0);
    CHECK(strlen(c.strs[0]) == sizeof p.bin_override[0] - 1);
}

/* Regression: a child_cmd holds no pointers into itself, so copying it is safe. */
static void test_command_can_be_copied(void)
{
    sup_paths p = paths();
    child_cmd a, b, copy;

    CHECK(child_build_cmd(&p, CH_LOGD, 7, &a) == 0);
    CHECK(child_build_cmd(&p, CH_LOGICD, 9, &b) == 0);
    copy = a;
    memset(&a, 0xFF, sizeof a); /* the original is gone */
    CHECK(copy.argc == 7 && strcmp(copy.strs[0], "/usr/lib/bouquet/logd") == 0);
    CHECK(strcmp(copy.strs[6], "7") == 0 && strcmp(b.strs[b.argc - 1], "9") == 0);
}

static void test_status_text(void)
{
    char buf[80];

    child_describe_status(0, buf, sizeof buf);
    CHECK(strcmp(buf, "exited with code 0") == 0);
    child_describe_status(1 << 8, buf, sizeof buf);
    CHECK(strcmp(buf, "exited with code 1") == 0);
    child_describe_status(SIGKILL, buf, sizeof buf);
    CHECK(strncmp(buf, "killed by signal 9", 18) == 0);
    child_describe_status(SIGSEGV, buf, sizeof buf);
    CHECK(strncmp(buf, "killed by signal 11", 19) == 0);

    CHECK(child_status_is_config_error(CHILD_EXIT_CONFIG << 8));
    CHECK(!child_status_is_config_error(1 << 8));
    CHECK(!child_status_is_config_error(0));
    CHECK(!child_status_is_config_error(SIGKILL));
}

static void set_mode(const char *which, const char *text)
{
    char p[256];
    snprintf(p, sizeof p, "%s/%s.mode", fdir, which);
    write_file(p, text, strlen(text));
}

static child_cmd fake_cmd(const char *as, int hb_wr)
{
    sup_paths p = paths();
    child_cmd c;
    char link[256];

    /* The fake picks its behaviour from its own file name, so run it through a symlink. */
    snprintf(link, sizeof link, "%s/%s", fdir, as);
    unlink(link);
    CHECK(symlink(fakechild, link) == 0);
    snprintf(p.bin_override[CH_LOGD], sizeof p.bin_override[0], "%s", link);
    CHECK(child_build_cmd(&p, CH_LOGD, hb_wr, &c) == 0);
    return c;
}

static int read_beats(int rd, int ms)
{
    uint64_t end = now_ms() + (uint64_t)ms;
    int total = 0;
    char buf[64];

    while (now_ms() < end && total == 0) {
        ssize_t n = read(rd, buf, sizeof buf);
        if (n > 0)
            total += (int)n;
        else
            poll(NULL, 0, 10);
    }
    return total;
}

static void test_spawn_heartbeat_and_kill(void)
{
    int pfd[2], st;
    pid_t pid = 0;
    char buf[80];

    CHECK(child_make_pipe(pfd) == 0);
    child_cmd c = fake_cmd("fake-a", pfd[1]);
    CHECK(child_spawn(&c, pfd[1], &pid) == 0);
    close(pfd[1]);
    if (pid > 0) {
        CHECK(read_beats(pfd[0], 3000) > 0);
        kill(pid, SIGKILL);
        CHECK(waitpid(pid, &st, 0) == pid);
        child_describe_status(st, buf, sizeof buf);
        CHECK(strncmp(buf, "killed by signal 9", 18) == 0);
    }
    close(pfd[0]);
}

static void test_exec_failure_is_reported_and_leaves_no_zombie(void)
{
    int pfd[2];
    pid_t pid = 0;
    sup_paths p = paths();
    child_cmd c;
    char notexec[256];

    CHECK(child_make_pipe(pfd) == 0);
    snprintf(p.bin_override[CH_LOGD], sizeof p.bin_override[0], "/nonexistent/logd");
    CHECK(child_build_cmd(&p, CH_LOGD, pfd[1], &c) == 0);
    CHECK(child_spawn(&c, pfd[1], &pid) == -1 && errno == ENOENT);

    snprintf(notexec, sizeof notexec, "%s/not-executable", fdir);
    write_file(notexec, "#!/bin/sh\n", 10);
    chmod(notexec, 0644);
    snprintf(p.bin_override[CH_LOGD], sizeof p.bin_override[0], "%s", notexec);
    CHECK(child_build_cmd(&p, CH_LOGD, pfd[1], &c) == 0);
    CHECK(child_spawn(&c, pfd[1], &pid) == -1 && errno == EACCES);

    errno = 0;
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD); /* nothing left to reap */
    close(pfd[0]);
    close(pfd[1]);
}

/* Parse the hex mask after "SigBlk:" / "SigIgn:" in a dump file. */
static unsigned long long mask_of(const char *dump, const char *key)
{
    char *line = strstr(dump, key);
    return line ? strtoull(line + strlen(key), NULL, 16) : ~0ULL;
}

static bool wait_for_file(const char *path, int ms)
{
    uint64_t end = now_ms() + (uint64_t)ms;
    while (now_ms() < end) {
        struct stat sb;
        if (stat(path, &sb) == 0 && sb.st_size > 0)
            return true;
        poll(NULL, 0, 10);
    }
    return false;
}

static void test_child_inherits_only_its_pipe(void)
{
    int a[2], b[2];
    pid_t pa = 0, pb = 0;
    sigset_t blk;
    char dump[256];

    /* A parent like bouquetd: SIGTERM blocked, SIGPIPE ignored, extra CLOEXEC fds open. */
    sigemptyset(&blk);
    sigaddset(&blk, SIGTERM);
    sigaddset(&blk, SIGCHLD);
    sigprocmask(SIG_BLOCK, &blk, NULL);
    signal(SIGPIPE, SIG_IGN);
    int extra = open("/dev/null", O_RDONLY | O_CLOEXEC);

    CHECK(child_make_pipe(a) == 0);
    CHECK(child_make_pipe(b) == 0);
    set_mode("fake-b", "dump\n");
    child_cmd ca = fake_cmd("fake-a", a[1]);
    child_cmd cb = fake_cmd("fake-b", b[1]);
    CHECK(child_spawn(&ca, a[1], &pa) == 0);
    CHECK(child_spawn(&cb, b[1], &pb) == 0);

    snprintf(dump, sizeof dump, "%s/fake-b.dump", fdir);
    CHECK(wait_for_file(dump, 3000));
    size_t n;
    char *text = (char *)read_file(dump, &n);
    text[n] = '\0';

    /* exactly stdin/stdout/stderr and its own heartbeat pipe: not a's pipe, not `extra` */
    int count = 0, saw_own = 0, saw_other = 0;
    for (char *p = text; (p = strstr(p, "fd ")) != NULL; p += 3) {
        int fd = atoi(p + 3);
        count++;
        saw_own += fd == b[1];
        saw_other += fd == a[0] || fd == a[1] || fd == b[0] || fd == extra;
    }
    if (!(count == 4 && saw_own == 1 && saw_other == 0))
        fprintf(stderr, "child saw:\n%sparent: a=(%d,%d) b=(%d,%d) extra=%d\n", text,
                a[0], a[1], b[0], b[1], extra);
    CHECK(count == 4 && saw_own == 1 && saw_other == 0);
    CHECK(mask_of(text, "SigBlk:") == 0);                         /* mask reset */
    CHECK((mask_of(text, "SigIgn:") & (1ULL << (SIGPIPE - 1))) == 0); /* SIGPIPE back to default */
    free(text);

    if (pa > 0) {
        kill(pa, SIGKILL);
        waitpid(pa, NULL, 0);
    }
    if (pb > 0) {
        kill(pb, SIGKILL);
        waitpid(pb, NULL, 0);
    }
    close(a[0]); close(a[1]); close(b[0]); close(b[1]); close(extra);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fputs("usage: test_child <fakechild>\n", stderr);
        return 2;
    }
    fakechild = realpath(argv[1], NULL); /* symlink targets resolve relative to the link */
    if (!fakechild) {
        perror("realpath");
        return 2;
    }
    tmpdir_make(fdir);
    setenv("BOUQUET_FAKE_DIR", fdir, 1);

    test_names();
    test_command_lines();
    test_maximum_length_paths_build_intact();
    test_command_can_be_copied();
    test_status_text();
    test_spawn_heartbeat_and_kill();
    test_exec_failure_is_reported_and_leaves_no_zombie();
    test_child_inherits_only_its_pipe();

    if (failures == 0)
        tmpdir_remove(fdir);
    if (failures) {
        fprintf(stderr, "%d check(s) failed (kept %s)\n", failures, fdir);
        return 1;
    }
    puts("all child tests passed");
    return 0;
}
