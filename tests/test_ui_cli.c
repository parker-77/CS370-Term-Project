/* ui/bouquetctl.c: argument parsing, output and exit codes, against a synthetic box. */
#include <ctype.h>
#include <stdarg.h>

#include "../ui/bouquetctl.h"
#include "ui_fakes.h"

#define OPTS(...) ((box_opts){ __VA_ARGS__ })

typedef struct {
    int   code;
    char *out;
    char *err;
} result;

/* bouquetctl ARGS... --data-dir <box dir> (b NULL: just ARGS..., no machine). NULL ends ARGS. */
static result run(box *b, ...)
{
    char *argv[32];
    int argc = 0;
    size_t olen = 0, elen = 0;
    FILE *out, *err;
    result r = { 0, NULL, NULL };
    va_list ap;
    const char *a;

    argv[argc++] = "bouquetctl";
    va_start(ap, b);
    while ((a = va_arg(ap, const char *)) != NULL && argc < 28)
        argv[argc++] = (char *)a;
    va_end(ap);
    if (b) {
        box_write(b);
        argv[argc++] = "--data-dir";
        argv[argc++] = b->dir;
    }
    argv[argc] = NULL;
    out = open_memstream(&r.out, &olen);
    err = open_memstream(&r.err, &elen);
    if (!out || !err)
        exit(2);
    r.code = bouquetctl_main(argc, argv, b ? &b->fm.m : NULL, out, err);
    fclose(out);
    fclose(err);
    return r;
}

static void result_free(result *r)
{
    free(r->out);
    free(r->err);
}

/* True if "word" appears with no letter or digit on either side. */
static bool has_word(const char *text, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = strstr(text, word); p; p = strstr(p + 1, word)) {
        bool left = p == text || !isalnum((unsigned char)p[-1]);
        bool right = !isalnum((unsigned char)p[n]);
        if (left && right)
            return true;
    }
    return false;
}

/* The line of text that starts with prefix, copied into out. */
static bool line_starting(const char *text, const char *prefix, char *out, size_t len)
{
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (strncmp(p, prefix, strlen(prefix)) == 0) {
            size_t n = strcspn(p, "\n");
            snprintf(out, len, "%.*s", (int)n, p);
            return true;
        }
    }
    return false;
}

/* ---- status ---- */

static void test_healthy_exit_0(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    both_ok(&b);
    r = run(&b, "status", NULL);
    CHECK(r.code == 0);
    CHECK(contains(r.out, "Bouquet box: OK"));
    CHECK(contains(r.out, "logd up"));
    CHECK(contains(r.out, "pir    OK"));
    result_free(&r);
    box_free(&b);
}

static void test_sensor_fault_exit_1_names_reason_and_log_seq(void)
{
    char line[1024];
    box b;
    result r;

    box_init(&b, OPTS(.status = "logd up, logicd up, scaled restarting, pird up"));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 201, 400);
    r = run(&b, "status", NULL);
    CHECK(r.code == 1);
    CHECK(contains(r.out, "DEGRADED"));
    CHECK(line_starting(r.out, "         scale  FAULT    scale: no HX711 data (reason 201)", line, sizeof line));
    CHECK(contains(line, "log seq 3"));
    CHECK(contains(r.out, "scaled restarting"));
    result_free(&r);
    box_free(&b);
}

static void test_core_down_exit_2_and_no_daemon_claimed_up(void)
{
    box b;
    result r;

    box_init(&b, OPTS(.active = "failed", .sub = "failed", .no_procs = true));
    both_ok(&b);
    r = run(&b, "status", NULL);
    CHECK(r.code == 2);
    CHECK(contains(r.out, "CORE DOWN"));
    CHECK(!has_word(r.out, "up"));
    result_free(&r);
    box_free(&b);
}

static void test_systemd_unknown_exit_1(void)
{
    box b;
    result r;

    box_init(&b, OPTS(.show_error = "systemctl not found"));
    both_ok(&b);
    r = run(&b, "status", NULL);
    CHECK(r.code == 1);
    CHECK(contains(r.out, "UNKNOWN"));
    result_free(&r);
    box_free(&b);
}

static void test_status_json(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    both_ok(&b);
    r = run(&b, "status", "--json", NULL);
    CHECK(r.code == 0);
    CHECK(fk_json_valid(r.out));
    CHECK(contains(r.out, "\"overall\": {\n  \"reasons\": [],\n  \"state\": \"OK\"\n }"));
    CHECK(fk_count(r.out, "\"state\": \"OK\"") == 3); /* overall and both sensors */
    CHECK(!contains(r.out, "all_events"));
    result_free(&r);
    box_free(&b);
}

static void test_not_live_data_is_labelled(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    both_ok(&b);
    r = run(&b, "status", NULL);
    CHECK(contains(r.out, "NOT the live log"));
    result_free(&r);
    box_free(&b);
}

/* ---- events ---- */

static void events_box(box *b)
{
    box_init(b, OPTS(0));
    both_ok(b);
    box_add(b, FK_DEPOSIT, 0, 300);
    box_add(b, FK_WEIGHT_DELTA, -450, 310);
    box_add(b, FK_PAID, 450, 310);
    box_add(b, FK_WEIGHT_DELTA, -300, 400);
    box_add(b, FK_UNPAID, 300, 490);
    box_add(b, FK_SENSOR_FAULT, 201, 500);
}

static void test_newest_n_oldest_first(void)
{
    static const char *const want[] = { "WEIGHT_DELTA", "UNPAID", "SENSOR_FAULT" };
    char *save = NULL, *line, *copy;
    int i = 0;
    box b;
    result r;

    events_box(&b);
    r = run(&b, "events", "-n", "3", NULL);
    CHECK(r.code == 0);
    copy = strdup(r.out ? r.out : "");
    for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save), i++) {
        char tok[6][64];
        if (i == 0) {
            CHECK(strncmp(line, "TIME", 4) == 0);
            continue;
        }
        /* date time age boot seq TYPE ... */
        CHECK(sscanf(line, "%63s %63s %63s %63s %63s %63s", tok[0], tok[1], tok[2], tok[3], tok[4], tok[5]) == 6);
        CHECK(i <= 3 && strcmp(tok[5], want[i - 1]) == 0);
        if (i == 3)
            CHECK(line[strlen(line) - 1] == '!');
    }
    CHECK(i == 4);
    free(copy);
    result_free(&r);
    box_free(&b);
}

static void test_type_and_alerts_filters(void)
{
    char types[256];
    box b;
    result r;

    events_box(&b);
    r = run(&b, "events", "--type", "paid,deposit", "--json", NULL);
    CHECK(fk_json_valid(r.out));
    fk_json_strings(strstr(r.out, "\"events\"") ? strstr(r.out, "\"events\"") : "", "type", types, sizeof types);
    CHECK(strcmp(types, "DEPOSIT\nPAID\n") == 0);
    result_free(&r);

    r = run(&b, "events", "--alerts", "--json", NULL);
    CHECK(fk_json_valid(r.out));
    fk_json_strings(strstr(r.out, "\"events\"") ? strstr(r.out, "\"events\"") : "", "type", types, sizeof types);
    CHECK(strcmp(types, "UNPAID\nSENSOR_FAULT\n") == 0);
    result_free(&r);
    box_free(&b);
}

static void test_nothing_matches(void)
{
    box b;
    result r;

    events_box(&b);
    r = run(&b, "events", "--type", "GAP", NULL);
    CHECK(r.code == 0);
    CHECK(contains(r.out, "no matching records"));
    result_free(&r);
    box_free(&b);
}

static void test_unreadable_log_exit_4(void)
{
    char missing[256];
    box b;
    result r;

    box_init(&b, OPTS(0));
    snprintf(missing, sizeof missing, "%s/x", b.dir);
    {
        char *argv[] = { "bouquetctl", "events", "--data-dir", missing, NULL };
        size_t olen = 0, elen = 0;
        FILE *out = open_memstream(&r.out, &olen), *err = open_memstream(&r.err, &elen);
        r.code = bouquetctl_main(4, argv, &b.fm.m, out, err);
        fclose(out);
        fclose(err);
    }
    CHECK(r.code == 4);
    CHECK(contains(r.err, "does not exist"));
    result_free(&r);
    box_free(&b);
}

/* ---- health ---- */

static void test_health_numbers(void)
{
    char line[512], name[32], state[32], pid[32];
    box b;
    result r;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_DEPOSIT, 0, 300);
    r = run(&b, "health", NULL);
    CHECK(r.code == 0);
    CHECK(line_starting(r.out, "logicd ", line, sizeof line));
    CHECK(sscanf(line, "%31s %31s %31s", name, state, pid) == 3 && strcmp(state, "up") == 0 &&
          strcmp(pid, "816") == 0);
    CHECK(contains(r.out, "deposits 1"));
    CHECK(contains(r.out, "used"));
    result_free(&r);
    box_free(&b);
}

static void test_health_json(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    both_ok(&b);
    r = run(&b, "health", "--json", NULL);
    CHECK(fk_json_valid(r.out));
    CHECK(contains(r.out, "\"name\": \"bouquetd\",\n   \"pid\": 812,"));
    CHECK(contains(r.out, "\"records\": 2,"));
    result_free(&r);
    box_free(&b);
}

/* ---- start, stop, restart (systemctl faked: nothing really starts) ---- */

/* bouquetctl ARGS... against b's fake machine, no --data-dir. NULL ends ARGS. */
static result ctl(box *b, ...)
{
    char *argv[16];
    int argc = 0;
    size_t olen = 0, elen = 0;
    FILE *out, *err;
    result r = { 0, NULL, NULL };
    va_list ap;
    const char *a;

    argv[argc++] = "bouquetctl";
    va_start(ap, b);
    while ((a = va_arg(ap, const char *)) != NULL && argc < 15)
        argv[argc++] = (char *)a;
    va_end(ap);
    argv[argc] = NULL;
    out = open_memstream(&r.out, &olen);
    err = open_memstream(&r.err, &elen);
    if (!out || !err)
        exit(2);
    r.code = bouquetctl_main(argc, argv, &b->fm.m, out, err);
    fclose(out);
    fclose(err);
    return r;
}

static void test_start_starts_the_core_then_the_page(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    r = ctl(&b, "start", NULL);
    CHECK(r.code == 0);
    CHECK(strcmp(b.fm.control_log, "start bouquetd.service\nstart bouquet-ui.service\n") == 0);
    CHECK(strcmp(r.out, "started bouquetd.service\nstarted bouquet-ui.service\n") == 0);
    CHECK(b.fm.show_calls == 0); /* no snapshot, no log read */
    result_free(&r);
    box_free(&b);
}

static void test_stop_stops_the_page_then_the_core(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    r = ctl(&b, "stop", "all", NULL);
    CHECK(r.code == 0);
    CHECK(strcmp(b.fm.control_log, "stop bouquet-ui.service\nstop bouquetd.service\n") == 0);
    CHECK(contains(r.out, "stopped bouquetd.service"));
    result_free(&r);
    box_free(&b);
}

static void test_restart_one_target_with_custom_units(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    r = ctl(&b, "restart", "core", "--unit", "core-test.service", NULL);
    CHECK(r.code == 0);
    CHECK(strcmp(b.fm.control_log, "restart core-test.service\n") == 0);
    result_free(&r);

    b.fm.control_log[0] = '\0';
    r = ctl(&b, "restart", "--ui-unit=page-test.service", "ui", NULL);
    CHECK(r.code == 0);
    CHECK(strcmp(b.fm.control_log, "restart page-test.service\n") == 0);
    CHECK(strcmp(r.out, "restarted page-test.service\n") == 0);
    result_free(&r);
    box_free(&b);
}

static void test_a_failed_unit_exits_5_names_it_and_the_rest_is_still_tried(void)
{
    box b;
    result r;

    box_init(&b, OPTS(0));
    fk_fmt(b.fm.control_fail, sizeof b.fm.control_fail, "bouquetd.service");
    r = ctl(&b, "start", NULL);
    CHECK(r.code == 5);
    CHECK(strcmp(b.fm.control_log, "start bouquetd.service\nstart bouquet-ui.service\n") == 0);
    CHECK(contains(r.err, "bouquetctl: start bouquetd.service: "));
    CHECK(contains(r.err, "Access denied"));
    CHECK(!contains(r.out, "started bouquetd.service"));
    CHECK(contains(r.out, "started bouquet-ui.service"));
    result_free(&r);
    box_free(&b);
}

static void test_control_bad_usage_runs_nothing(void)
{
    static const char *const bad[][3] = {
        { "start", "bogus", NULL },       { "start", "core", "ui" },  { "stop", "--json", NULL },
        { "restart", "--data-dir", "x" }, { "start", "--unit=", NULL }, { "stop", "--ui-unit", "-x" },
        { "start", "--ui-unit", NULL },
    };
    box b;

    box_init(&b, OPTS(0));
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        result r = ctl(&b, bad[i][0], bad[i][1], bad[i][2], NULL);
        if (r.code != 3)
            fprintf(stderr, "  bouquetctl %s %s %s: exit %d\n", bad[i][0], bad[i][1] ? bad[i][1] : "",
                    bad[i][2] ? bad[i][2] : "", r.code);
        CHECK(r.code == 3);
        CHECK(contains(r.err, "usage"));
        result_free(&r);
    }
    CHECK(b.fm.control_log[0] == '\0');
    box_free(&b);
}

/* ---- usage ---- */

static void check_usage(const char *a, const char *b, const char *c)
{
    char *argv[] = { "bouquetctl", (char *)a, (char *)b, (char *)c, NULL };
    int argc = 1 + (a != NULL) + (b != NULL) + (c != NULL);
    size_t olen = 0, elen = 0;
    char *o = NULL, *e = NULL;
    FILE *out = open_memstream(&o, &olen), *err = open_memstream(&e, &elen);
    int code = bouquetctl_main(argc, argv, NULL, out, err);

    fclose(out);
    fclose(err);
    if (code != 3 || !contains(e, "usage"))
        fprintf(stderr, "  bouquetctl %s %s %s: exit %d, stderr %s\n", a ? a : "", b ? b : "", c ? c : "", code,
                e ? e : "");
    CHECK(code == 3);
    CHECK(contains(e, "usage"));
    free(o);
    free(e);
}

static void test_bad_usage_exits_3_like_the_daemons(void)
{
    check_usage(NULL, NULL, NULL);
    check_usage("frobnicate", NULL, NULL);
    check_usage("events", "-n", "0");
    check_usage("events", "-n", "lots");
    check_usage("events", "--type", "BOGUS");
    check_usage("status", "--max-records", "0");
}

static void test_help_documents_the_exit_codes(void)
{
    result r = run(NULL, "--help", NULL);

    CHECK(r.code == 0);
    CHECK(contains(r.out, "status") && contains(r.out, "events") && contains(r.out, "health"));
    CHECK(contains(r.out, "exit codes"));
    CHECK(contains(r.out, "core down"));
    CHECK(contains(r.out, "start") && contains(r.out, "stop") && contains(r.out, "restart"));
    CHECK(contains(r.out, "need root"));
    CHECK(contains(r.out, "  5  "));
    result_free(&r);
}

int main(void)
{
    RUN(test_healthy_exit_0);
    RUN(test_sensor_fault_exit_1_names_reason_and_log_seq);
    RUN(test_core_down_exit_2_and_no_daemon_claimed_up);
    RUN(test_systemd_unknown_exit_1);
    RUN(test_status_json);
    RUN(test_not_live_data_is_labelled);
    RUN(test_newest_n_oldest_first);
    RUN(test_type_and_alerts_filters);
    RUN(test_nothing_matches);
    RUN(test_unreadable_log_exit_4);
    RUN(test_health_numbers);
    RUN(test_health_json);
    RUN(test_start_starts_the_core_then_the_page);
    RUN(test_stop_stops_the_page_then_the_core);
    RUN(test_restart_one_target_with_custom_units);
    RUN(test_a_failed_unit_exits_5_names_it_and_the_rest_is_still_tried);
    RUN(test_control_bad_usage_runs_nothing);
    RUN(test_bad_usage_exits_3_like_the_daemons);
    RUN(test_help_documents_the_exit_codes);
    if (check_failures) {
        fprintf(stderr, "ui_cli: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
