/*
 * Socket tests for logd + logclient. Linux only: macOS has no AF_UNIX
 * SOCK_SEQPACKET. Run through `make ipc-test` (or `make linux-test` on a Mac).
 * Usage: test_logipc [path-to-logd]  (a build with -DLOGD_TEST_HOOKS)
 */
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

#include "../src/log/logclient.h"
#include "testutil.h"

#define REC sizeof(log_record)

static const char *logd_bin = "./build/logd_test";

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void nap_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

typedef struct {
    char dir[64];
    char sock[128];
    char uuid[128];
    char seg1[128];
} env;

static void env_make(env *e)
{
    tmpdir_make(e->dir);
    snprintf(e->sock, sizeof e->sock, "%s/logd.sock", e->dir);
    snprintf(e->uuid, sizeof e->uuid, "%s/fake_boot_id", e->dir);
    snprintf(e->seg1, sizeof e->seg1, "%s/seg-00000001.log", e->dir);
    write_file(e->uuid, "boot-uuid-1\n", 12);
}

static pid_t spawn_logd(const env *e, int hb_fd, int close_fd, const char *fail_after)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;

    char err[160], hb[16];
    snprintf(err, sizeof err, "%s/logd.err", e->dir);
    int fd = open(err, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0)
        dup2(fd, 2);
    if (close_fd >= 0)
        close(close_fd);
    if (fail_after)
        setenv("LOGD_FAIL_SYNC_AFTER", fail_after, 1);
    snprintf(hb, sizeof hb, "%d", hb_fd);
    char *argv[12];
    int n = 0;
    argv[n++] = (char *)logd_bin;
    argv[n++] = "--dir";
    argv[n++] = (char *)e->dir;
    argv[n++] = "--sock";
    argv[n++] = (char *)e->sock;
    argv[n++] = "--boot-id-path";
    argv[n++] = (char *)e->uuid;
    if (hb_fd >= 0) {
        argv[n++] = "--hb-fd";
        argv[n++] = hb;
    }
    argv[n] = NULL;
    execv(logd_bin, argv);
    _exit(127);
}

/* Raw wait status, or -1 on timeout (the process is then killed). */
static int wait_exit(pid_t pid, int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    int st;
    while (now_ms() < end) {
        if (waitpid(pid, &st, WNOHANG) == pid)
            return st;
        nap_ms(5);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

static bool exited_with(int status, int code)
{
    return status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

static bool is_ready(const logclient *c) { return c->state == LOGC_READY; }
static bool all_acked(const logclient *c) { return c->n_unacked == 0; }

static bool pump_until(logclient *c, bool (*cond)(const logclient *), int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    while (now_ms() < end) {
        if (cond(c))
            return true;
        logclient_tick(c, now_ms());
        if (logclient_fd(c) >= 0) {
            struct pollfd p = { .fd = logclient_fd(c), .events = POLLIN };
            if (poll(&p, 1, 10) > 0)
                logclient_on_readable(c, now_ms());
        } else {
            nap_ms(5);
        }
    }
    return cond(c);
}

static log_record *read_log(const env *e, size_t *n)
{
    size_t bytes;
    unsigned char *b = read_file(e->seg1, &bytes);
    *n = bytes / REC;
    return (log_record *)b;
}

static size_t count_type(const log_record *r, size_t n, log_type t)
{
    size_t c = 0;
    for (size_t i = 0; i < n; i++)
        c += r[i].type == t;
    return c;
}

static size_t count_fds(pid_t pid)
{
    char p[64];
    size_t n = 0;
    snprintf(p, sizeof p, "/proc/%d/fd", (int)pid);
    DIR *d = opendir(p);
    if (!d)
        return 0;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static void test_basic_session_and_clean_shutdown(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);
    logclient c;
    CHECK(logclient_init(&c, e.sock) == 0);
    CHECK(pump_until(&c, is_ready, 5000));
    CHECK(c.boot_id == 1 && c.last_durable == 0);

    logclient_send_event(&c, now_ms(), LOG_T_DEPOSIT, 111, 1, 0);
    CHECK(logclient_send_decision(&c, now_ms(), LOG_T_PAID, 222, 450, 0) == 0);
    CHECK(pump_until(&c, all_acked, 5000));
    CHECK(c.last_durable == 2);

    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));
    CHECK(access(e.sock, F_OK) != 0); /* socket file cleaned up */

    size_t n;
    log_record *r = read_log(&e, &n);
    CHECK(n == 3);
    CHECK(r[0].type == LOG_T_DEPOSIT && r[0].seq == 1 && r[0].boot_id == 1);
    CHECK(r[1].type == LOG_T_PAID && r[1].seq == 2 && r[1].value == 450);
    CHECK(r[2].type == LOG_T_SHUTDOWN);
    free(r);

    /* A second run after a clean shutdown: no RECOVERY, same boot, seq continues. */
    pid = spawn_logd(&e, -1, -1, NULL);
    logclient c2;
    CHECK(logclient_init(&c2, e.sock) == 0);
    CHECK(pump_until(&c2, is_ready, 5000));
    CHECK(c2.boot_id == 1 && c2.last_durable == 2 && c2.next_seq == 3);
    CHECK(logclient_send_decision(&c2, now_ms(), LOG_T_UNPAID, 333, 450, 0) == 0);
    CHECK(c2.unacked[0].seq == 3);
    CHECK(pump_until(&c2, all_acked, 5000));
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));

    r = read_log(&e, &n);
    CHECK(count_type(r, n, LOG_T_RECOVERY) == 0);
    CHECK(count_type(r, n, LOG_T_SHUTDOWN) == 2 && r[n - 1].type == LOG_T_SHUTDOWN);
    free(r);
    logclient_close(&c);
    logclient_close(&c2);
    tmpdir_remove(e.dir);
}

/* kill -9 with decisions in flight: after restart every decision is in the log exactly once. */
static void test_kill_nine_loses_no_decision(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);
    logclient c;
    CHECK(logclient_init(&c, e.sock) == 0);
    CHECK(pump_until(&c, is_ready, 5000));

    /* One acknowledged decision first, so the log is not empty when logd dies. */
    CHECK(logclient_send_decision(&c, now_ms(), LOG_T_PAID, 999, 0, 0) == 0);
    CHECK(pump_until(&c, all_acked, 5000));

    enum { N = 13 }; /* seq 1 above, then a burst of 12 */
    for (int i = 1; i < N; i++)
        CHECK(logclient_send_decision(&c, now_ms(), LOG_T_PAID, 1000u + (uint64_t)i, i, 0) == 0);
    kill(pid, SIGKILL);
    wait_exit(pid, 5000);

    pid = spawn_logd(&e, -1, -1, NULL);
    CHECK(pump_until(&c, all_acked, 10000));
    CHECK(c.reconnects >= 2);
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));

    size_t n;
    log_record *r = read_log(&e, &n);
    for (uint32_t s = 1; s <= N; s++) {
        size_t hits = 0;
        for (size_t i = 0; i < n; i++)
            hits += r[i].type == LOG_T_PAID && r[i].seq == s;
        CHECK(hits == 1);
    }
    CHECK(count_type(r, n, LOG_T_PAID) == N);
    CHECK(count_type(r, n, LOG_T_RECOVERY) == 1); /* the abrupt end was noticed */
    free(r);
    logclient_close(&c);
    tmpdir_remove(e.dir);
}

/*
 * A fresh client (logicd just restarted) queues decisions before logd answers its
 * first HELLO. logd already holds higher seqs from the previous client, so the
 * queued decisions must be renumbered after them, not discarded as acknowledged.
 */
static void test_decisions_queued_before_first_connect_survive(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);
    logclient a;
    CHECK(logclient_init(&a, e.sock) == 0);
    CHECK(pump_until(&a, is_ready, 5000));
    for (int i = 0; i < 5; i++)
        CHECK(logclient_send_decision(&a, now_ms(), LOG_T_PAID, 100u + (uint64_t)i, i, 0) == 0);
    CHECK(pump_until(&a, all_acked, 5000));
    CHECK(a.last_durable == 5);
    logclient_close(&a);
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));

    logclient b;
    CHECK(logclient_init(&b, e.sock) == 0);
    for (int i = 0; i < 3; i++) /* logd is down: queued as seq 1..3 */
        CHECK(logclient_send_decision(&b, now_ms(), LOG_T_UNPAID, 200u + (uint64_t)i,
                                      1000 + i, 0) == 0);
    pid = spawn_logd(&e, -1, -1, NULL);
    CHECK(pump_until(&b, all_acked, 5000));
    CHECK(b.last_durable == 8 && b.next_seq == 9);
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));

    size_t n;
    log_record *r = read_log(&e, &n);
    CHECK(count_type(r, n, LOG_T_PAID) == 5);
    CHECK(count_type(r, n, LOG_T_UNPAID) == 3);
    for (int i = 0; i < 3; i++) {
        size_t hits = 0;
        for (size_t k = 0; k < n; k++)
            hits += r[k].type == LOG_T_UNPAID && r[k].seq == 6u + (uint32_t)i &&
                    r[k].value == 1000 + i && r[k].mono_ns == 200u + (uint64_t)i;
        CHECK(hits == 1);
    }
    CHECK(count_type(r, n, LOG_T_GAP) == 0);
    free(r);
    logclient_close(&b);
    tmpdir_remove(e.dir);
}

static void test_new_connection_replaces_the_old_one(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);
    logclient a, b;
    CHECK(logclient_init(&a, e.sock) == 0 && logclient_init(&b, e.sock) == 0);
    CHECK(pump_until(&a, is_ready, 5000));
    CHECK(pump_until(&b, is_ready, 5000));

    struct pollfd p = { .fd = logclient_fd(&a), .events = POLLIN };
    CHECK(poll(&p, 1, 2000) > 0);
    logclient_on_readable(&a, now_ms());
    CHECK(a.state == LOGC_DISCONNECTED);

    CHECK(logclient_send_decision(&b, now_ms(), LOG_T_PAID, 1, 1, 0) == 0);
    CHECK(pump_until(&b, all_acked, 5000));
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));
    logclient_close(&a);
    logclient_close(&b);
    tmpdir_remove(e.dir);
}

static void test_garbage_datagrams_do_not_hurt_logd(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, e.sock);
    int fd = -1;
    for (int i = 0; i < 500 && fd < 0; i++) {
        int s = socket(AF_UNIX, SOCK_SEQPACKET, 0);
        if (connect(s, (struct sockaddr *)&addr, sizeof addr) == 0) {
            fd = s;
        } else {
            close(s);
            nap_ms(10);
        }
    }
    CHECK(fd >= 0);
    unsigned char junk[64] = {0};
    CHECK(send(fd, junk, 10, 0) == 10);
    CHECK(send(fd, junk, 64, 0) == 64);
    CHECK(send(fd, junk, 32, 0) == 32); /* right size, bad magic and CRC */
    close(fd);
    nap_ms(100);
    CHECK(kill(pid, 0) == 0);

    logclient c;
    CHECK(logclient_init(&c, e.sock) == 0);
    CHECK(pump_until(&c, is_ready, 5000));
    CHECK(logclient_send_decision(&c, now_ms(), LOG_T_PAID, 1, 1, 0) == 0);
    CHECK(pump_until(&c, all_acked, 5000));
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));

    size_t n;
    log_record *r = read_log(&e, &n);
    CHECK(n == 2 && r[0].type == LOG_T_PAID && r[1].type == LOG_T_SHUTDOWN);
    free(r);
    logclient_close(&c);
    tmpdir_remove(e.dir);
}

static void test_no_fd_leak_across_reconnects(void)
{
    env e;
    env_make(&e);
    pid_t pid = spawn_logd(&e, -1, -1, NULL);
    logclient c;

    CHECK(logclient_init(&c, e.sock) == 0);
    CHECK(pump_until(&c, is_ready, 5000));
    logclient_close(&c);
    nap_ms(200);
    size_t baseline = count_fds(pid);
    CHECK(baseline > 0);

    for (int i = 0; i < 200; i++) {
        CHECK(logclient_init(&c, e.sock) == 0);
        CHECK(pump_until(&c, is_ready, 5000));
        logclient_close(&c);
    }
    size_t after = 0;
    for (int i = 0; i < 200; i++) { /* logd notices the last EOF asynchronously */
        after = count_fds(pid);
        if (after == baseline)
            break;
        nap_ms(10);
    }
    CHECK(after == baseline);
    kill(pid, SIGTERM);
    CHECK(exited_with(wait_exit(pid, 5000), 0));
    tmpdir_remove(e.dir);
}

static void test_sync_failure_exits_2_and_sends_no_ack(void)
{
    env e;
    env_make(&e);
    /* Startup uses 3 syncs (segment dir, boot.state file, boot.state dir). */
    pid_t pid = spawn_logd(&e, -1, -1, "3");
    logclient c;
    CHECK(logclient_init(&c, e.sock) == 0);
    CHECK(pump_until(&c, is_ready, 5000));
    CHECK(logclient_send_decision(&c, now_ms(), LOG_T_PAID, 1, 1, 0) == 0);
    CHECK(!pump_until(&c, all_acked, 1000));
    CHECK(c.n_unacked == 1);
    CHECK(exited_with(wait_exit(pid, 5000), 2));
    logclient_close(&c);
    tmpdir_remove(e.dir);
}

static void test_heartbeat_pipe(void)
{
    env e;
    env_make(&e);
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t pid = spawn_logd(&e, p[1], p[0], NULL);
    close(p[1]);

    int beats = 0;
    uint64_t end = now_ms() + 3500;
    while (beats < 2 && now_ms() < end) {
        struct pollfd pf = { .fd = p[0], .events = POLLIN };
        char ch;
        if (poll(&pf, 1, 200) > 0 && read(p[0], &ch, 1) == 1)
            beats++;
    }
    CHECK(beats >= 2); /* one at startup, then roughly one per second */

    close(p[0]); /* supervisor gone: logd must exit, not run orphaned */
    CHECK(exited_with(wait_exit(pid, 4000), 1));
    tmpdir_remove(e.dir);
}

static void test_usage_error_exits_3(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl(logd_bin, logd_bin, "--bogus", "x", (char *)NULL);
        _exit(127);
    }
    CHECK(exited_with(wait_exit(pid, 5000), 3));
}

static void test_client_backs_off_while_server_is_down(void)
{
    logclient c;
    CHECK(logclient_init(&c, "build/no-such-logd.sock") == 0);
    logclient_tick(&c, 0);
    CHECK(c.state == LOGC_DISCONNECTED && c.next_retry_ms == 100);
    logclient_tick(&c, 50); /* too early: no attempt */
    CHECK(c.next_retry_ms == 100);
    logclient_tick(&c, 100);
    CHECK(c.next_retry_ms == 300);
    logclient_tick(&c, 300);
    CHECK(c.next_retry_ms == 700);
    logclient_tick(&c, 700);
    CHECK(c.next_retry_ms == 1500);
    logclient_tick(&c, 1500);
    CHECK(c.next_retry_ms == 2500); /* capped at 1000 ms */
    CHECK(logclient_next_wakeup_ms(&c) == 2500);
    CHECK(logclient_fd(&c) == -1);
}

static void test_decision_ring_is_bounded(void)
{
    logclient c;
    CHECK(logclient_init(&c, "build/no-such-logd.sock") == 0);
    for (int i = 0; i < LOG_MAX_UNACKED; i++)
        CHECK(logclient_send_decision(&c, 0, LOG_T_PAID, 1, 1, 0) == 0);
    uint32_t seq_before = c.next_seq;
    CHECK(logclient_send_decision(&c, 0, LOG_T_PAID, 1, 1, 0) == -1);
    CHECK(c.next_seq == seq_before); /* a refused decision consumes no seq */
    logclient_send_event(&c, 0, LOG_T_DEPOSIT, 1, 1, 0);
    CHECK(c.dropped_events == 1 && c.next_seq == seq_before + 1);
}

int main(int argc, char **argv)
{
    if (argc > 1)
        logd_bin = argv[1];

    test_client_backs_off_while_server_is_down();
    test_decision_ring_is_bounded();
    test_usage_error_exits_3();
    test_basic_session_and_clean_shutdown();
    test_kill_nine_loses_no_decision();
    test_decisions_queued_before_first_connect_survive();
    test_new_connection_replaces_the_old_one();
    test_garbage_datagrams_do_not_hurt_logd();
    test_no_fd_leak_across_reconnects();
    test_sync_failure_exits_2_and_sends_no_ack();
    test_heartbeat_pipe();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logipc tests passed");
    return 0;
}
