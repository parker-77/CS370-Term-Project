/*
 * Process-level test for logicd: fork+exec the real logd and the real logicd
 * with heartbeat pipes (the way the supervisor will), drive them with fake
 * pird/scaled clients speaking msg.h, and read the verdicts back out of logd's
 * log. Linux only; run through `make logicd-test` or `make linux-test`.
 *
 * Usage: test_logicd [path-to-logd] [path-to-logicd]
 */
#include <stdint.h>

#include "../src/logic/logic.h"
#include "../config/logicd_config.h"
#include "procutil.h"

static const char *logd_bin = "./build/logd_test";
static const char *logicd_bin = "./build/logicd";

typedef struct {
    env  e;
    proc logd;
    proc logicd;
    int  before;
} rig;

static void start_logd(rig *r)
{
    char err[200];
    snprintf(err, sizeof err, "%s/proc.err", r->e.dir);
    const char *argv[] = { logd_bin, "--dir", r->e.dir, "--sock", r->e.logd_sock,
                           "--boot-id-path", r->e.uuid, NULL };
    proc_spawn(&r->logd, err, argv);
}

static void start_logicd(rig *r, const char *window_ms)
{
    char err[200];
    snprintf(err, sizeof err, "%s/proc.err", r->e.dir);
    const char *argv[] = { logicd_bin, "--sock", r->e.logicd_sock, "--logd-sock",
                           r->e.logd_sock, "--window-ms", window_ms, "--pre-window-ms", "300",
                           NULL };
    proc_spawn(&r->logicd, err, argv);
}

/* Both daemons up, and logicd has had time to connect to logd. */
static void rig_up(rig *r, const char *window_ms)
{
    r->before = failures;
    env_make(&r->e);
    start_logd(r);
    start_logicd(r, window_ms);
    nap_ms(500);
}

/* Decision types in the log, in order, must equal want[0..n). */
static void expect_decisions(const rig *r, const log_type *want, size_t n)
{
    size_t total, k = 0;
    log_record *recs = read_valid(&r->e, &total);

    for (size_t i = 0; i < total; i++) {
        if (!log_type_is_decision(recs[i].type))
            continue;
        CHECK(k < n);
        if (k < n)
            CHECK(recs[i].type == want[k]);
        k++;
    }
    CHECK(k == n);
    free(recs);
}

/* A real sensor says so once it has checked itself. */
static void ready(sensor *s)
{
    sensor_send(s, SM_SENSOR_OK, 0);
}

static void take(sensor *scaled, int grams)
{
    sensor_send(scaled, SM_WEIGHT_DELTA, -grams);
}

/* ---- scenarios ------------------------------------------------------------ */

static void scenario_full_flow(void)
{
    rig r;
    sensor pird, scaled;

    rig_up(&r, "400");
    int beats_d = 0, beats_c = 0;
    uint64_t end = now_ms() + 4000;
    while (now_ms() < end && (beats_d < 2 || beats_c < 2)) {
        beats_d += proc_heartbeats(&r.logd);
        beats_c += proc_heartbeats(&r.logicd);
        nap_ms(50);
    }
    CHECK(beats_d >= 2 && beats_c >= 2); /* both supervisable: a beat at start, then every second */

    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);

    take(&scaled, 450); /* take, then pay: PAID */
    nap_ms(50);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 1, 5000));

    take(&scaled, 450); /* take, never pay: UNPAID once the window closes */
    CHECK(wait_decisions(&r.e, 2, 5000));

    take(&scaled, 300); /* take while the deposit sensor drops out: UNKNOWN, never UNPAID */
    nap_ms(50);
    sensor_close(&pird);
    CHECK(wait_decisions(&r.e, 3, 5000));

    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD); /* back: a lone deposit is a DONATION */
    ready(&pird);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 4, 5000));

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);

    const log_type want[] = { LOG_T_PAID, LOG_T_UNPAID, LOG_T_UNKNOWN, LOG_T_DONATION };
    expect_decisions(&r, want, 4);
    CHECK(count_type(&r.e, LOG_T_WEIGHT_DELTA) == 3);
    CHECK(count_type(&r.e, LOG_T_DEPOSIT) == 2);
    CHECK(count_type(&r.e, LOG_T_SENSOR_FAULT) >= 1);
    CHECK(count_type(&r.e, LOG_T_SENSOR_OK) >= 3);
    CHECK(count_type(&r.e, LOG_T_SHUTDOWN) == 1);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: sensors -> logicd -> logd: PAID, UNPAID, UNKNOWN, DONATION; heartbeats; clean exits");
    } else {
        printf("  FAILED: full flow (kept %s)\n", r.e.dir);
    }
}

/* The newest "logicd: heartbeat:" line in proc.err, or "" if there is none. */
static void last_heartbeat(const env *e, char *out, size_t n)
{
    char path[200];
    size_t len;
    unsigned char *b;
    char *text;
    const char *last = NULL;

    out[0] = '\0';
    snprintf(path, sizeof path, "%s/proc.err", e->dir);
    b = read_file(path, &len);
    text = malloc(len + 1);
    CHECK(text != NULL);
    if (!text) {
        free(b);
        return;
    }
    memcpy(text, b, len);
    text[len] = '\0';
    free(b);
    for (const char *q = text; (q = strstr(q, "logicd: heartbeat: ")) != NULL; q++)
        last = q;
    if (last) {
        size_t k = strcspn(last, "\n");
        if (k >= n)
            k = n - 1;
        memcpy(out, last, k);
        out[k] = '\0';
    }
    free(text);
}

/* The hourly heartbeat log line, shortened: liveness and cumulative counts. */
static void scenario_heartbeat_counts(void)
{
    rig r;
    sensor pird, scaled;
    char err[200], hb[1024];

    r.before = failures;
    env_make(&r.e);
    start_logd(&r);
    snprintf(err, sizeof err, "%s/proc.err", r.e.dir);
    const char *argv[] = { logicd_bin, "--sock", r.e.logicd_sock, "--logd-sock", r.e.logd_sock,
                           "--window-ms", "400", "--pre-window-ms", "300",
                           "--heartbeat-log-ms", "200", NULL };
    proc_spawn(&r.logicd, err, argv);
    nap_ms(500);

    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);
    take(&scaled, 450);
    nap_ms(50);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 1, 5000));
    nap_ms(600); /* at least two more beats */

    last_heartbeat(&r.e, hb, sizeof hb);
    CHECK(strstr(hb, "logd connected, 0 unacked") != NULL);
    CHECK(strstr(hb, "pird OK, scaled OK") != NULL);
    CHECK(strstr(hb, "deposits 1,") != NULL);
    CHECK(strstr(hb, "weight removed 1 (-450 g)") != NULL);
    CHECK(strstr(hb, "weight added 0 (+0 g)") != NULL);
    CHECK(strstr(hb, "PAID 1, UNPAID 0, UNKNOWN 0, DONATION 0") != NULL);
    CHECK(strstr(hb, "sensor OK 2;") != NULL);

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: heartbeat log line: logd and sensor liveness, cumulative counts");
    } else {
        printf("  FAILED: heartbeat counts, last line \"%s\" (kept %s)\n", hb, r.e.dir);
    }
}

/*
 * Lines in proc.err that contain tag, each followed by a number of ms >= 0
 * after " ms" is stripped (e.g. "event->logicd 63.412 ms"). Returns the count;
 * *bad counts lines whose value is missing or negative.
 */
static int latency_lines(const env *e, const char *tag, int *bad)
{
    char path[200];
    size_t len;
    unsigned char *b;
    char *text;
    int n = 0;

    snprintf(path, sizeof path, "%s/proc.err", e->dir);
    b = read_file(path, &len);
    text = malloc(len + 1);
    CHECK(text != NULL);
    if (!text) {
        free(b);
        return 0;
    }
    memcpy(text, b, len);
    text[len] = '\0';
    free(b);
    for (char *q = text; (q = strstr(q, tag)) != NULL; q++) {
        char *eol = strchr(q, '\n');
        char *ms;
        double v;

        if (eol)
            *eol = '\0';
        n++;
        ms = strstr(q, " ms");
        while (ms && strstr(ms + 1, " ms"))
            ms = strstr(ms + 1, " ms");
        if (!ms || ms == q) {
            (*bad)++;
        } else {
            char *num = ms;
            while (num > q && num[-1] != ' ')
                num--;
            if (sscanf(num, "%lf", &v) != 1 || v < 0)
                (*bad)++;
        }
        if (eol)
            *eol = '\n';
    }
    free(text);
    return n;
}

/* Evaluation latency lines: detect in logicd, store and durable in logd. */
static void scenario_latency_lines(void)
{
    rig r;
    sensor pird, scaled;
    int bad = 0, unused = 0;

    rig_up(&r, "400");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);
    take(&scaled, 450);
    nap_ms(50);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 1, 5000));
    nap_ms(500); /* past LOG_FLUSH_MS: every record has been written */

    CHECK(latency_lines(&r.e, "logicd: latency: detect DEPOSIT pird ", &bad) == 1);
    CHECK(latency_lines(&r.e, "logicd: latency: detect WEIGHT_DELTA scaled ", &bad) == 1);
    CHECK(latency_lines(&r.e, "logd: latency: store DEPOSIT ", &bad) == 1);
    CHECK(latency_lines(&r.e, "logd: latency: store WEIGHT_DELTA ", &bad) == 1);
    CHECK(latency_lines(&r.e, "logd: latency: store SENSOR_OK ", &bad) == 2);
    CHECK(latency_lines(&r.e, "logd: latency: durable PAID ", &bad) == 1);
    CHECK(bad == 0);
    CHECK(latency_lines(&r.e, "samples not timed", &unused) == 0);

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: latency lines: detect (logicd), store and durable (logd), all >= 0 ms");
    } else {
        printf("  FAILED: latency lines (kept %s)\n", r.e.dir);
    }
}

/* Connected is not the same as healthy: until a sensor says so, its takes are UNKNOWN. */
static void scenario_silent_sensor(void)
{
    rig r;
    sensor pird, scaled;

    rig_up(&r, "300");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&scaled); /* pird says nothing */
    nap_ms(100);

    take(&scaled, 450);
    CHECK(wait_decisions(&r.e, 1, 5000)); /* UNKNOWN: the deposit sensor is in doubt */

    ready(&pird);
    nap_ms(100);
    take(&scaled, 450);
    CHECK(wait_decisions(&r.e, 2, 5000)); /* UNPAID: now both sensors vouch for themselves */

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    const log_type want[] = { LOG_T_UNKNOWN, LOG_T_UNPAID };
    expect_decisions(&r, want, 2);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: silent sensor => UNKNOWN, never UNPAID; SENSOR_OK restores normal verdicts");
    } else {
        printf("  FAILED: silent sensor (kept %s)\n", r.e.dir);
    }
}

static void scenario_logd_killed(void)
{
    rig r;
    sensor pird, scaled;

    rig_up(&r, "400");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);

    take(&scaled, 450);
    CHECK(wait_decisions(&r.e, 1, 5000)); /* UNPAID */

    proc_kill9(&r.logd);
    take(&scaled, 450); /* verdict is produced while logd is down */
    nap_ms(900);
    CHECK(proc_alive(&r.logicd)); /* logicd must outlive logd */

    start_logd(&r);
    CHECK(wait_decisions(&r.e, 2, 15000)); /* held, then delivered after reconnecting */
    nap_ms(300);
    CHECK(count_decisions(&r.e) == 2); /* exactly once */

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    const log_type want[] = { LOG_T_UNPAID, LOG_T_UNPAID };
    expect_decisions(&r, want, 2);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: logd kill -9: logicd stays up, holds the verdict, delivers it exactly once");
    } else {
        printf("  FAILED: logd killed (kept %s)\n", r.e.dir);
    }
}

static void scenario_logicd_killed(void)
{
    rig r;
    sensor pird, scaled;

    rig_up(&r, "400");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);
    take(&scaled, 450);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 1, 5000)); /* PAID */

    proc_kill9(&r.logicd);
    CHECK(proc_alive(&r.logd)); /* logd must outlive logicd */
    sensor_close(&pird);
    sensor_close(&scaled);

    start_logicd(&r, "400");
    nap_ms(500);
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);
    take(&scaled, 300);
    sensor_send(&pird, SM_DEPOSIT, 85);
    CHECK(wait_decisions(&r.e, 2, 10000)); /* PAID again, numbering continued */

    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    const log_type want[] = { LOG_T_PAID, LOG_T_PAID };
    expect_decisions(&r, want, 2);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: logicd kill -9: logd stays up, earlier verdict kept, restarted logicd carries on");
    } else {
        printf("  FAILED: logicd killed (kept %s)\n", r.e.dir);
    }
}

static void scenario_garbage_and_stale(void)
{
    rig r;
    sensor pird;

    rig_up(&r, "400");
    int raw = connect_retry(r.e.logicd_sock, 5000);
    CHECK(raw >= 0);
    unsigned char junk[64] = {0};
    CHECK(send(raw, junk, 5, MSG_NOSIGNAL) == 5);        /* short */
    CHECK(send(raw, junk, 64, MSG_NOSIGNAL) == 64);      /* long */
    close(raw);
    raw = connect_retry(r.e.logicd_sock, 5000);
    CHECK(raw >= 0);
    CHECK(send_msg(raw, SM_DEPOSIT, 1, now_ns(), 85));   /* reading before HELLO */
    close(raw);
    raw = connect_retry(r.e.logicd_sock, 5000);
    CHECK(raw >= 0);
    CHECK(send_msg(raw, SM_HELLO, 0, now_ns(), 7));      /* a sensor that does not exist */
    close(raw);
    nap_ms(200);
    CHECK(proc_alive(&r.logicd));

    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    CHECK(send(pird.fd, junk, 32, MSG_NOSIGNAL) == 32);  /* garbage from a known sensor */
    CHECK(send_msg(pird.fd, SM_DEPOSIT, 5, now_ns(), 85));
    CHECK(send_msg(pird.fd, SM_DEPOSIT, 3, now_ns(), 85)); /* backwards seq: dropped */
    CHECK(send_msg(pird.fd, SM_DEPOSIT, 5, now_ns(), 85)); /* duplicate: dropped */
    CHECK(wait_decisions(&r.e, 1, 5000));                /* the one real deposit: DONATION */
    nap_ms(500);
    CHECK(count_decisions(&r.e) == 1);
    CHECK(proc_alive(&r.logicd));

    sensor_close(&pird);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    const log_type want[] = { LOG_T_DONATION };
    expect_decisions(&r, want, 1);
    CHECK(count_type(&r.e, LOG_T_DEPOSIT) == 1);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: garbage, unknown sensors, stale and duplicate seq are ignored; real input still works");
    } else {
        printf("  FAILED: garbage (kept %s)\n", r.e.dir);
    }
}

/* logd frozen: logicd must not die or lose verdicts, and delivers everything when logd wakes. */
static void scenario_logd_frozen(void)
{
    rig r;
    sensor pird, scaled;
    enum { N = 20 };

    rig_up(&r, "150");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);

    kill(r.logd.pid, SIGSTOP);
    for (int i = 0; i < N; i++) {
        take(&scaled, 200 + i);
        nap_ms(170);
    }
    nap_ms(400);
    CHECK(proc_alive(&r.logicd)); /* more verdicts than the client can hold unacknowledged */
    kill(r.logd.pid, SIGCONT);

    CHECK(wait_decisions(&r.e, N, 20000));
    nap_ms(400);
    CHECK(count_decisions(&r.e) == N);
    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    const log_type want[N] = {
        LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID,
        LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID,
        LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID,
        LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID, LOG_T_UNPAID,
    };
    expect_decisions(&r, want, N);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: logd frozen: logicd backs off, every verdict delivered once when logd wakes");
    } else {
        printf("  FAILED: logd frozen (kept %s)\n", r.e.dir);
    }
}

/* CPU seconds (user + system) the process has used so far, or -1. */
static double cpu_seconds(pid_t pid)
{
    char path[64], buf[1024];
    unsigned long long ut, st;
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    const char *p = strrchr(buf, ')'); /* comm may contain spaces */
    /* after ") ": state(3) ... utime(14) stime(15) */
    if (!p || sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
        return -1;
    return (double)(ut + st) / (double)sysconf(_SC_CLK_TCK);
}

/*
 * logd frozen with verdicts already pending, then a sensor dumps a backlog and
 * hangs up. logicd must not read the backlog while pending (bounded queue, no
 * abort), must not spin on the hangup, and must deliver every verdict later.
 */
static void scenario_logd_frozen_sensor_hangup(void)
{
    rig r;
    sensor pird, scaled;
    enum { SLOW = 20, BURST = 80 };

    rig_up(&r, "150");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);

    kill(r.logd.pid, SIGSTOP);
    for (int i = 0; i < SLOW; i++) { /* fills the unacked ring, then the pending queue */
        take(&scaled, 200 + i);
        nap_ms(170);
    }
    for (int i = 0; i < BURST; i++)
        take(&scaled, 300 + i);
    sensor_close(&scaled);

    double cpu0 = cpu_seconds(r.logicd.pid);
    nap_ms(2000);
    double cpu1 = cpu_seconds(r.logicd.pid);
    CHECK(proc_alive(&r.logicd));
    CHECK(cpu0 >= 0 && cpu1 >= 0 && cpu1 - cpu0 < 0.5); /* parked, not polling a hangup */
    kill(r.logd.pid, SIGCONT);

    CHECK(wait_decisions(&r.e, SLOW + BURST, 30000));
    nap_ms(400);
    CHECK(count_decisions(&r.e) == SLOW + BURST); /* one verdict per take, exactly once */
    sensor_close(&pird);
    proc_term(&r.logicd, 0);
    proc_term(&r.logd, 0);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: logd frozen + sensor backlog and hangup: bounded, no spin, all delivered");
    } else {
        printf("  FAILED: logd frozen + sensor hangup (kept %s)\n", r.e.dir);
    }
}

/* Shutdown with a decision logd never acknowledged must not look like a clean exit. */
static void scenario_shutdown_with_unacked(void)
{
    rig r;
    sensor pird, scaled;

    rig_up(&r, "150");
    sensor_connect(&pird, r.e.logicd_sock, SM_SRC_PIRD);
    sensor_connect(&scaled, r.e.logicd_sock, SM_SRC_SCALED);
    ready(&pird);
    ready(&scaled);
    nap_ms(100);

    kill(r.logd.pid, SIGSTOP);
    take(&scaled, 450);
    nap_ms(400);
    proc_term(&r.logicd, 1); /* drains for 3 s, then reports the unacknowledged decision */
    kill(r.logd.pid, SIGCONT);
    sensor_close(&pird);
    sensor_close(&scaled);
    proc_term(&r.logd, 0);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: SIGTERM with an unacknowledged decision exits 1, not 0");
    } else {
        printf("  FAILED: shutdown with unacked (kept %s)\n", r.e.dir);
    }
}

static void scenario_supervisor_gone(void)
{
    rig r;

    rig_up(&r, "400");
    close(r.logicd.hb_rd); /* the supervisor's end of the heartbeat pipe goes away */
    r.logicd.hb_rd = -1;
    CHECK(exited_with(proc_wait(&r.logicd, 5000), 1));
    proc_term(&r.logd, 0);
    CHECK(sanitizer_reports(&r.e) == 0);
    if (failures == r.before) {
        tmpdir_remove(r.e.dir);
        puts("  ok: closed heartbeat pipe -> logicd exits 1 instead of running orphaned");
    } else {
        printf("  FAILED: supervisor gone (kept %s)\n", r.e.dir);
    }
}

static void scenario_usage(void)
{
    proc p;
    env e;
    char err[200];

    env_make(&e);
    snprintf(err, sizeof err, "%s/proc.err", e.dir);
    const char *argv[] = { logicd_bin, "--bogus", "x", NULL };
    proc_spawn(&p, err, argv);
    CHECK(exited_with(proc_wait(&p, 5000), 3));
    const char *argv2[] = { logicd_bin, "--window-ms", "0", NULL };
    proc_spawn(&p, err, argv2);
    CHECK(exited_with(proc_wait(&p, 5000), 3));
    const char *argv3[] = { logicd_bin, "--heartbeat-log-ms", "0", NULL };
    proc_spawn(&p, err, argv3);
    CHECK(exited_with(proc_wait(&p, 5000), 3));
    tmpdir_remove(e.dir);
    puts("  ok: bad flags exit 3");
}

int main(int argc, char **argv)
{
    if (argc > 1)
        logd_bin = argv[1];
    if (argc > 2)
        logicd_bin = argv[2];

    scenario_usage();
    scenario_full_flow();
    scenario_heartbeat_counts();
    scenario_latency_lines();
    scenario_silent_sensor();
    scenario_logd_killed();
    scenario_logicd_killed();
    scenario_garbage_and_stale();
    scenario_logd_frozen();
    scenario_logd_frozen_sensor_hangup();
    scenario_shutdown_with_unacked();
    scenario_supervisor_gone();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logicd tests passed");
    return 0;
}
