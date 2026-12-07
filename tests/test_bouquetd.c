/*
 * bouquetd: process tests with fakechild standing in for the daemons. Linux only.
 * Usage: test_bouquetd <path-to-bouquetd> <path-to-fakechild>
 *
 * Timings are shortened with flags (see env_start). Each test builds its own
 * scratch tree and notify socket, so a failure leaves nothing for the next one.
 */
#define _GNU_SOURCE

#include "supervisor_util.h"

static const char *bouquetd_bin;
static const char *fakechild_bin;

static bool sanitizer_clean(const senv *e)
{
    char *t = err_text(e);
    bool clean = count_in(t, "AddressSanitizer") == 0 && count_in(t, "LeakSanitizer") == 0 &&
                 count_in(t, "runtime error:") == 0;
    free(t);
    return clean;
}

/* Waits for every fake to be reported up; the pump keeps the notify socket drained. */
static bool wait_all_up(senv *e, int ms)
{
    return WAIT_FOR((notify_pump(e), all_up(e)), ms);
}

static void finish(senv *e)
{
    if (e->pid > 0 && !pid_gone(e->pid))
        env_stop(e);
    CHECK(sanitizer_clean(e));
    env_remove(e);
}

/* ---- usage ---------------------------------------------------------------- */

static int run_args(const char *a1, const char *a2)
{
    pid_t pid = fork();
    int st = -1;

    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0)
            dup2(null, STDERR_FILENO);
        execl(bouquetd_bin, bouquetd_bin, a1, a2, (char *)NULL);
        _exit(127);
    }
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void test_bad_usage_exits_3(void)
{
    CHECK(run_args("--bogus", "1") == 3);
    CHECK(run_args("--only", "nonesuch") == 3);
    CHECK(run_args("--bin", "logd") == 3);
    CHECK(run_args("--bin", "nonesuch=/x") == 3);
    CHECK(run_args("--hb-timeout-ms", "0") == 3);
    CHECK(run_args("--hb-timeout-ms", "abc") == 3);
    CHECK(run_args("--hb-timeout-ms", "-5") == 3);
    CHECK(run_args("--storm-max", "16") == 3);   /* beyond the restart ring */
    CHECK(run_args("--backoff-cap-ms", "10") == 3);  /* cap below the default base */
    CHECK(run_args("--bindir", NULL) == 3);       /* flag without a value */
    CHECK(run_args("--heartbeat-log-ms", "0") == 3);
    CHECK(run_args("--heartbeat-log-ms", "abc") == 3);
}

/* ---- 1. start-up, READY, WATCHDOG, STATUS --------------------------------- */

static void test_startup_ready_watchdog(void)
{
    senv e;
    startopts so = { .watchdog_usec = 400000 };
    uint64_t t0;

    env_make(&e, fakechild_bin, NULL);
    t0 = now_ms();
    env_start(&e, bouquetd_bin, &so);
    CHECK(wait_all_up(&e, 5000));
    CHECK(WAIT_FOR((notify_pump(&e), e.n_ready >= 1), 1500));
    CHECK(now_ms() - t0 < 2400); /* READY came from the children, not from the grace timer */
    CHECK(err_count(&e, "ready grace over") == 0);

    /* started in table order, each exactly once */
    {
        char *t = err_text(&e);
        const char *prev = t;
        for (int i = 0; i < CH_COUNT; i++) {
            char needle[48];
            const char *at;
            snprintf(needle, sizeof needle, "%s pid ", kNames[i]);
            at = strstr(prev, needle);
            CHECK(at != NULL);
            if (at)
                prev = at;
            CHECK(ev_count(&e, kNames[i], "START") == 1);
        }
        free(t);
    }
    CHECK(strcmp(e.status, "logd up, logicd up, scaled up, pird up, alarmd up") == 0);

    /* the watchdog ping comes from the main loop at WatchdogSec/2 = 200 ms */
    {
        int before;
        notify_pump(&e);
        before = e.n_watchdog;
        nap_pump(1300);
        notify_pump(&e);
        CHECK(e.n_watchdog - before >= 5 && e.n_watchdog - before <= 8);
    }
    CHECK(e.n_ready == 1);

    kill(e.pid, SIGTERM);
    CHECK(exited_with(env_wait_exit(&e, 10000), 0));
    notify_pump(&e);
    CHECK(e.n_stopping == 1);
    finish(&e);
}

/* ---- 1b. timestamped startup line and the heartbeat log ------------------ */

/* Lines of t containing every needle (NULL-terminated), counted. */
static int lines_with(const char *t, const char *const needles[])
{
    int n = 0;

    for (const char *line = t; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char buf[1024];
        bool all = true;

        if (len >= sizeof buf)
            len = sizeof buf - 1;
        memcpy(buf, line, len);
        buf[len] = '\0';
        for (int i = 0; needles[i]; i++)
            if (!strstr(buf, needles[i]))
                all = false;
        n += all;
        line = end ? end + 1 : NULL;
    }
    return n;
}

static int err_lines_with(const senv *e, const char *const needles[])
{
    char *t = err_text(e);
    int n = t ? lines_with(t, needles) : 0;

    free(t);
    return n;
}

static void test_startup_line_and_heartbeat_log(void)
{
    senv e;
    startopts so = { .extra = { "--heartbeat-log-ms", "200" } };
    int old, now_pid;
    char who[64];

    env_make(&e, fakechild_bin, NULL);
    env_start(&e, bouquetd_bin, &so);
    CHECK(wait_all_up(&e, 5000));
    CHECK(WAIT_FOR(err_count(&e, "INFO supervisor: startup: ready ") == 1, 3000));
    {
        const char *const want[] = { "startup: ready ", " s after start, wall ", "logd pid ",
                                     "logicd pid ", NULL };
        CHECK(err_lines_with(&e, want) == 1);
    }

    /* every process, every beat: liveness and an RSS read from /proc */
    nap_pump(900);
    {
        const char *const self[] = { "heartbeat: bouquetd pid ", " up for ", " kB", NULL };
        CHECK(err_lines_with(&e, self) >= 3);
        for (int i = 0; i < CH_COUNT; i++) {
            char name[48];
            snprintf(name, sizeof name, "heartbeat: %s pid ", kNames[i]);
            const char *const want[] = { name, " last beat ", ", rss ", " kB, restarts 0", NULL };
            CHECK(err_lines_with(&e, want) >= 3);
        }
        CHECK(err_count(&e, "rss ?") == 0);
    }

    /* a restart shows in the next heartbeat of the new pid */
    old = ev_last_pid(&e, "scaled");
    kill(old, SIGKILL);
    CHECK(WAIT_FOR(ev_last_pid(&e, "scaled") != old && up_now(&e, "scaled"), 5000));
    now_pid = ev_last_pid(&e, "scaled");
    snprintf(who, sizeof who, "heartbeat: scaled pid %d up for ", now_pid);
    {
        const char *const want[] = { who, "restarts 1", NULL };
        CHECK(WAIT_FOR(err_lines_with(&e, want) >= 1, 2000));
    }
    CHECK(err_count(&e, "startup: ready ") == 1); /* once, not per restart */

    kill(e.pid, SIGTERM);
    CHECK(exited_with(env_wait_exit(&e, 10000), 0));
    finish(&e);
}

static void test_ready_after_grace_when_logicd_never_comes_up(void)
{
    senv e;
    startopts so = { .extra = { "--ready-grace-ms", "1000" } };
    uint64_t t0;

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "logicd", "exit 1\n");
    t0 = now_ms();
    env_start(&e, bouquetd_bin, &so);
    nap_pump(700);
    notify_pump(&e);
    CHECK(e.n_ready == 0);
    CHECK(WAIT_FOR((notify_pump(&e), e.n_ready == 1), 3000));
    CHECK(now_ms() - t0 >= 950);
    CHECK(err_count(&e, "ready grace over") == 1);
    finish(&e);
}

/* ---- 2. kill -9 every child, over and over -------------------------------- */

static void test_kill9_each_child_recovers_without_leaks(void)
{
    enum { ROUNDS = 30 };
    senv e;
    startopts so = { .extra = { "--storm-window-ms", "5", "--stable-ms", "30" } };
    int fds0, worst_ms = 0;

    env_make(&e, fakechild_bin, NULL);
    env_start(&e, bouquetd_bin, &so);
    CHECK(wait_all_up(&e, 5000));
    fds0 = fd_count(e.pid);
    CHECK(fds0 > 0);

    for (int i = 0; i < CH_COUNT; i++) {
        for (int r = 0; r < ROUNDS; r++) {
            int old = ev_last_pid(&e, kNames[i]);
            uint64_t t0;
            bool ok;

            CHECK(WAIT_FOR(pid_reported_up(&e, kNames[i], old), 3000));
            t0 = now_ms();
            kill(old, SIGKILL);
            ok = WAIT_FOR(ev_last_pid(&e, kNames[i]) != old &&
                              up_now(&e, kNames[i]), 5000);
            CHECK(ok);
            if ((int)(now_ms() - t0) > worst_ms)
                worst_ms = (int)(now_ms() - t0);
            CHECK(zombie_children(e.pid) == 0 || WAIT_FOR(zombie_children(e.pid) == 0, 200));
            if (!ok)
                break;
        }
    }
    CHECK(worst_ms < 5000);
    CHECK(wait_all_up(&e, 3000));
    CHECK(fd_count(e.pid) == fds0);          /* nothing leaked across 150 restarts */
    CHECK(zombie_children(e.pid) == 0);
    CHECK(err_count(&e, "OFFLINE") == 0);
    for (int i = 0; i < CH_COUNT; i++)
        CHECK(ev_count(&e, kNames[i], "START") == 1 + ROUNDS);
    printf("  kill -9: worst recovery %d ms\n", worst_ms);
    finish(&e);
}

/* ---- 3. a hung child is found by its silence ------------------------------ */

static void test_sigstop_each_child_is_replaced(void)
{
    senv e;
    int old[CH_COUNT];

    env_make(&e, fakechild_bin, NULL);
    env_start(&e, bouquetd_bin, NULL);
    CHECK(wait_all_up(&e, 5000));

    for (int i = 0; i < CH_COUNT; i++) {
        uint64_t t0;
        char needle[64];

        old[i] = ev_last_pid(&e, kNames[i]);
        t0 = now_ms();
        kill(old[i], SIGSTOP);
        CHECK(WAIT_FOR(ev_last_pid(&e, kNames[i]) != old[i] && up_now(&e, kNames[i]), 4000));
        CHECK(now_ms() - t0 < 3000); /* 400 ms timeout + backoff + start, well inside row 10's 15 s */
        CHECK(WAIT_FOR(pid_gone(old[i]), 1000));
        snprintf(needle, sizeof needle, "%s pid %d silent", kNames[i], old[i]);
        CHECK(err_count(&e, needle) == 1);
    }
    for (int i = 0; i < CH_COUNT; i++)
        CHECK(ev_count(&e, kNames[i], "START") == 2); /* only the stopped one restarted, once */
    CHECK(zombie_children(e.pid) == 0);
    finish(&e);
}

/* A child that never sends its first heartbeat is killed after the start grace. */
static void test_child_that_never_beats_is_killed_and_restarted(void)
{
    senv e;
    startopts so = { .extra = { "--start-grace-ms", "600" } };

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "scaled", "silent\n");
    env_start(&e, bouquetd_bin, &so);
    CHECK(WAIT_FOR(err_count(&e, "scaled pid") >= 1 && err_count(&e, "no first heartbeat in") >= 1, 3000));
    CHECK(WAIT_FOR(ev_count(&e, "scaled", "START") >= 2, 3000));
    CHECK(err_count(&e, "scaled pid") >= 2);
    CHECK(WAIT_FOR(up_now(&e, "logd") && up_now(&e, "pird"), 3000));
    CHECK(ev_count(&e, "logd", "START") == 1);
    finish(&e);
}

/* If the child dies but something it forked still holds the pipe, the pipe must not leak. */
static void test_heartbeat_pipe_is_closed_even_if_a_helper_holds_it(void)
{
    senv e;
    startopts so = { .extra = { "--storm-window-ms", "5" } };
    int fds0;

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "logd", "holdpipe\n");
    env_start(&e, bouquetd_bin, &so);
    CHECK(wait_all_up(&e, 5000));
    fds0 = fd_count(e.pid);
    for (int r = 0; r < 6; r++) {
        int old = ev_last_pid(&e, "logd");
        CHECK(WAIT_FOR(pid_reported_up(&e, "logd", old), 3000));
        kill(old, SIGKILL);
        CHECK(WAIT_FOR(ev_last_pid(&e, "logd") != old && up_now(&e, "logd"), 3000));
    }
    CHECK(fd_count(e.pid) == fds0);
    finish(&e);
}

/* ---- 4. crash loop -> OFFLINE -> recovery --------------------------------- */

static void test_crash_loop_goes_offline_and_recovers(void)
{
    senv e;
    startopts so = { .extra = { "--storm-max", "3" } };

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "logicd", "exit 1\n");
    env_start(&e, bouquetd_bin, &so);

    CHECK(WAIT_FOR(err_count(&e, "logicd: 4 restarts in 60000 ms -> OFFLINE") == 1, 5000));
    CHECK(err_count(&e, "logicd: restart 1/3 in 20 ms") == 1);
    CHECK(err_count(&e, "logicd: restart 2/3 in 40 ms") == 1);
    CHECK(err_count(&e, "logicd: restart 3/3 in 80 ms") == 1);
    CHECK(ev_count(&e, "logicd", "START") == 4);

    nap_pump(350); /* inside the 700 ms retry interval: silence */
    CHECK(ev_count(&e, "logicd", "START") == 4);

    /* the retry fails again and goes straight back OFFLINE */
    CHECK(WAIT_FOR(ev_count(&e, "logicd", "START") == 5, 2000));
    CHECK(WAIT_FOR(err_count(&e, "-> OFFLINE") >= 2, 2000));

    /* fix it: the next retry succeeds and it is RUNNING again */
    clear_mode(&e, "logicd");
    CHECK(wait_all_up(&e, 4000));
    CHECK(WAIT_FOR((notify_pump(&e), strstr(e.status, "logicd up") != NULL), 1000));
    CHECK(strstr(e.status_hist, "logicd OFFLINE") != NULL);

    /* the others never noticed */
    CHECK(ev_count(&e, "logd", "START") == 1);
    CHECK(ev_count(&e, "pird", "START") == 1);
    finish(&e);
}

static void test_config_error_and_missing_binary_go_offline_at_once(void)
{
    senv e;
    char link[260];

    env_make(&e, fakechild_bin, "pird");
    set_mode(&e, "scaled", "exit 3\n");
    env_start(&e, bouquetd_bin, NULL);

    CHECK(WAIT_FOR(err_count(&e, "scaled: bad usage or configuration, OFFLINE") == 1, 3000));
    CHECK(WAIT_FOR(err_count(&e, "pird: cannot start") == 1, 3000));
    CHECK(err_count(&e, "pird: bad usage or configuration, OFFLINE") == 1);
    nap_pump(450); /* no fast retries: restarting cannot help */
    CHECK(ev_count(&e, "scaled", "START") == 1);
    CHECK(err_count(&e, "restart 1/") == 0);

    /* the rest of the box is up and the failures are visible in STATUS */
    CHECK(WAIT_FOR(up_now(&e, "logd") && up_now(&e, "logicd") && up_now(&e, "alarmd"), 3000));
    CHECK(WAIT_FOR((notify_pump(&e), strstr(e.status, "scaled OFFLINE") != NULL &&
                                         strstr(e.status, "pird OFFLINE") != NULL), 1000));

    /* repair both: the slow retry brings them back */
    clear_mode(&e, "scaled");
    snprintf(link, sizeof link, "%s/pird", e.bin);
    CHECK(symlink(e.fake, link) == 0);
    CHECK(wait_all_up(&e, 4000));
    finish(&e);
}

/* ---- 6. shutdown ---------------------------------------------------------- */

static int pos_of(const char *text, const char *needle)
{
    const char *p = strstr(text, needle);
    return p ? (int)(p - text) : -1;
}

static void test_sigterm_stops_in_reverse_order_and_escalates(void)
{
    senv e;
    int pids[CH_COUNT];
    int st;
    uint64_t t0;

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "pird", "ignore-term\n");
    set_mode(&e, "logicd", "term-delay 300\n");
    env_start(&e, bouquetd_bin, NULL);
    CHECK(wait_all_up(&e, 5000));
    for (int i = 0; i < CH_COUNT; i++)
        pids[i] = ev_last_pid(&e, kNames[i]);

    t0 = now_ms();
    kill(e.pid, SIGTERM);
    st = env_wait_exit(&e, 10000);
    CHECK(exited_with(st, 0));
    CHECK(now_ms() - t0 < 4000);
    notify_pump(&e);
    CHECK(e.n_stopping == 1);

    {
        char *t = err_text(&e);
        int last = -1;
        for (int i = CH_COUNT - 1; i >= 0; i--) { /* alarmd, pird, scaled, logicd, logd */
            char needle[48];
            int at;
            snprintf(needle, sizeof needle, "stopping %s pid", kNames[i]);
            at = pos_of(t, needle);
            CHECK(at > last);
            last = at;
        }
        CHECK(strstr(t, "pird pid") != NULL && strstr(t, "ignored SIGTERM") != NULL);
        free(t);
    }
    /* logd is not stopped until logicd has gone, even though logicd takes 300 ms */
    {
        uint64_t logicd_term = ev_first_ms(&e, "logicd", "TERM");
        uint64_t logd_term = ev_first_ms(&e, "logd", "TERM");
        CHECK(logicd_term > 0 && logd_term >= logicd_term + 290);
        CHECK(ev_first_ms(&e, "alarmd", "TERM") <= ev_first_ms(&e, "scaled", "TERM"));
        CHECK(ev_first_ms(&e, "scaled", "TERM") <= logicd_term);
    }
    for (int i = 0; i < CH_COUNT; i++)
        CHECK(pid_gone(pids[i]) && proc_state(pids[i]) == 0); /* none left, none unreaped */
    finish(&e);
}

static void test_sigterm_during_startup_leaves_nothing(void)
{
    senv e;
    int pids[CH_COUNT];

    env_make(&e, fakechild_bin, NULL);
    for (int i = 0; i < CH_COUNT; i++)
        set_mode(&e, kNames[i], "hb-ms 50\nterm-delay 50\n");
    env_start(&e, bouquetd_bin, NULL);
    CHECK(WAIT_FOR(err_count(&e, "alarmd pid") >= 1, 3000));
    kill(e.pid, SIGTERM);
    CHECK(exited_with(env_wait_exit(&e, 10000), 0));
    for (int i = 0; i < CH_COUNT; i++) {
        pids[i] = started_pid(&e, kNames[i]);
        CHECK(pids[i] > 0 && proc_state(pids[i]) == 0);
    }
    finish(&e);
}

/* ---- 7. bouquetd itself dies ---------------------------------------------- */

static void test_children_exit_when_bouquetd_is_killed(void)
{
    senv e;
    int pids[CH_COUNT];
    int st;

    env_make(&e, fakechild_bin, NULL);
    env_start(&e, bouquetd_bin, NULL);
    CHECK(wait_all_up(&e, 5000));
    for (int i = 0; i < CH_COUNT; i++)
        pids[i] = ev_last_pid(&e, kNames[i]);

    kill(e.pid, SIGKILL);
    waitpid(e.pid, &st, 0);
    e.pid = 0;
    for (int i = 0; i < CH_COUNT; i++)
        CHECK(WAIT_FOR(pid_gone(pids[i]), 2000)); /* the next heartbeat hits EPIPE */
    finish(&e);
}

/* ---- 8. resource exhaustion ----------------------------------------------- */

#define ORDINARY_UID 65534

/* True if RLIMIT_NPROC stops this (already unprivileged) process from forking. */
static bool nproc_limit_is_enforced(void)
{
    pid_t pid = fork();
    int st = 0;

    if (pid == 0) {
        struct rlimit rl;
        pid_t kid;
        getrlimit(RLIMIT_NPROC, &rl);
        rl.rlim_cur = 1;
        setrlimit(RLIMIT_NPROC, &rl);
        kid = fork();
        if (kid == 0)
            _exit(0);
        if (kid > 0)
            waitpid(kid, NULL, 0);
        _exit(kid < 0 ? 42 : 0);
    }
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 42;
}

static void raise_limit(pid_t pid, int resource, rlim_t soft)
{
    struct rlimit rl;
    CHECK(prlimit(pid, resource, NULL, &rl) == 0);
    rl.rlim_cur = soft < rl.rlim_max ? soft : rl.rlim_max;
    CHECK(prlimit(pid, resource, &rl, NULL) == 0);
}

static void run_limit_case(const char *label, int resource, startopts so, rlim_t lifted,
                           const char *expect_text)
{
    senv e;
    int fds_a, fds_b;

    env_make(&e, fakechild_bin, NULL);
    env_start(&e, bouquetd_bin, &so);

    /* every child fails to start, then goes OFFLINE; bouquetd itself carries on */
    CHECK(WAIT_FOR(err_count(&e, "-> OFFLINE") >= CH_COUNT, 6000));
    CHECK(err_count(&e, expect_text) >= CH_COUNT);
    CHECK(pid_gone(e.pid) == false);
    fds_a = fd_count(e.pid);
    nap_pump(2200); /* three more rounds of retries */
    fds_b = fd_count(e.pid);
    CHECK(fds_a > 0 && fds_a == fds_b);       /* failed starts leak nothing */
    CHECK(zombie_children(e.pid) == 0);
    CHECK(ev_count(&e, "logd", "START") == 0);
    CHECK(pid_gone(e.pid) == false);

    /* lift the limit: the next retry of every child succeeds */
    raise_limit(e.pid, resource, lifted);
    CHECK(wait_all_up(&e, 6000));
    printf("  %s: recovered\n", label);
    finish(&e);
}

static void nproc_case(void)
{
    startopts so = { .nproc_soft = 1 };

    if (nproc_limit_is_enforced())
        run_limit_case("RLIMIT_NPROC", RLIMIT_NPROC, so, 100000, "cannot start");
    else
        /* The kernel exempts this environment from RLIMIT_NPROC; nothing to inject. */
        printf("  SKIPPED RLIMIT_NPROC case: limit is not enforced in this environment\n");
}

/*
 * root is exempt from RLIMIT_NPROC (and prlimit() on another user's process needs
 * privileges the container lacks), so as root the whole case runs in a child that has
 * become an ordinary user, in a scratch directory handed to that user.
 */
static void nproc_case_unprivileged(void)
{
    char dir[64];
    pid_t pid;
    int st = 0;

    if (geteuid() != 0) {
        nproc_case();
        return;
    }
    tmpdir_make(dir);
    CHECK(chown(dir, ORDINARY_UID, ORDINARY_UID) == 0 && chmod(dir, 0755) == 0);
    pid = fork();
    if (pid == 0) {
        if (chdir(dir) != 0 || setgid(ORDINARY_UID) != 0 || setuid(ORDINARY_UID) != 0)
            _exit(125);
        failures = 0;
        nproc_case();
        fflush(stdout);
        _exit(failures ? 1 : 0);
    }
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    {
        char sub[96];
        snprintf(sub, sizeof sub, "%s/build", dir);
        rmdir(sub);
        rmdir(dir);
    }
}

static void test_resource_exhaustion(void)
{
    nproc_case_unprivileged();
    {
        startopts so5 = { .nofile_soft = 5 }; /* heartbeat pipe cannot be created */
        run_limit_case("RLIMIT_NOFILE=5", RLIMIT_NOFILE, so5, 1024, "cannot create heartbeat pipe");
    }
    {
        startopts so6 = { .nofile_soft = 6 }; /* pipe works, exec-status pipe in child_spawn fails */
        run_limit_case("RLIMIT_NOFILE=6", RLIMIT_NOFILE, so6, 1024, "cannot start");
    }
}

/* ---- 9. noisy heartbeat pipes --------------------------------------------- */

static void test_heartbeat_flood_and_garbage_are_contained(void)
{
    senv e;
    int old;

    env_make(&e, fakechild_bin, NULL);
    set_mode(&e, "logicd", "hb-ms 1\nflood\n");
    set_mode(&e, "scaled", "garbage\n");
    env_start(&e, bouquetd_bin, NULL);
    CHECK(wait_all_up(&e, 5000));
    nap_pump(1500);
    for (int i = 0; i < CH_COUNT; i++)
        CHECK(ev_count(&e, kNames[i], "START") == 1);
    CHECK(err_count(&e, "silent") == 0);

    /* hang detection still works for a quiet neighbour while a pipe is being flooded */
    old = ev_last_pid(&e, "pird");
    kill(old, SIGSTOP);
    CHECK(WAIT_FOR(ev_last_pid(&e, "pird") != old && up_now(&e, "pird"), 4000));
    CHECK(ev_count(&e, "logicd", "START") == 1);
    CHECK(pid_gone(e.pid) == false);
    finish(&e);
}

#define RUN(t)                          \
    do {                                \
        printf("== %s\n", #t);          \
        fflush(stdout);                 \
        t();                            \
    } while (0)

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <bouquetd> <fakechild>\n", argv[0]);
        return 2;
    }
    {
        static char b[PATH_MAX], f[PATH_MAX];
        if (!realpath(argv[1], b) || !realpath(argv[2], f)) {
            perror("realpath");
            return 2;
        }
        bouquetd_bin = b;
        fakechild_bin = f;
    }
    signal(SIGPIPE, SIG_IGN);

    RUN(test_bad_usage_exits_3);
    RUN(test_startup_ready_watchdog);
    RUN(test_startup_line_and_heartbeat_log);
    RUN(test_ready_after_grace_when_logicd_never_comes_up);
    RUN(test_kill9_each_child_recovers_without_leaks);
    RUN(test_sigstop_each_child_is_replaced);
    RUN(test_child_that_never_beats_is_killed_and_restarted);
    RUN(test_heartbeat_pipe_is_closed_even_if_a_helper_holds_it);
    RUN(test_crash_loop_goes_offline_and_recovers);
    RUN(test_config_error_and_missing_binary_go_offline_at_once);
    RUN(test_sigterm_stops_in_reverse_order_and_escalates);
    RUN(test_sigterm_during_startup_leaves_nothing);
    RUN(test_children_exit_when_bouquetd_is_killed);
    RUN(test_resource_exhaustion);
    RUN(test_heartbeat_flood_and_garbage_are_contained);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all bouquetd tests passed");
    return 0;
}
