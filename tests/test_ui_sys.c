/*
 * ui/uisys.c: systemctl output, bouquetd's STATUS= text, /proc, against fakes
 * (shell scripts standing in for systemctl, a fake /proc tree). Synthetic data.
 */
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "../ui/uisys.h"
#include "ui_fakes.h"

static void fake_systemctl(const char *path, const char *body)
{
    char text[2048];

    snprintf(text, sizeof text, "#!/bin/sh\n%s", body);
    fk_write_text(path, text);
    if (chmod(path, 0755) != 0) {
        perror("chmod");
        exit(2);
    }
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- parse_show ---- */

static void test_key_value_lines(void)
{
    char text[1024];
    ui_show p;

    fk_show_text(text, sizeof text, "active", "running", "logd up, logicd starting", "loaded");
    ui_parse_show(text, &p);
    CHECK(strcmp(p.active, "active") == 0);
    CHECK(strcmp(p.main_pid, "812") == 0);
    CHECK(strcmp(p.status_text, "logd up, logicd starting") == 0);
}

static void test_value_may_contain_equals_and_blank_lines_are_skipped(void)
{
    ui_show p;

    ui_parse_show("StatusText=a=b\n\nNRestarts=3\n", &p);
    CHECK(strcmp(p.status_text, "a=b") == 0);
    CHECK(strcmp(p.n_restarts, "3") == 0);
    CHECK(p.load[0] == '\0' && p.active[0] == '\0' && p.main_pid[0] == '\0');
}

/* ---- running systemctl ---- */

static void test_missing_systemctl_is_a_source_error(void)
{
    char err[256] = "";
    ui_show p;

    CHECK(ui_systemctl_show("build/no-such-dir/systemctl", "bouquetd.service", &p, err, sizeof err) != 0);
    CHECK(contains(err, "systemctl"));
}

static void test_timeout_and_failure_are_source_errors(void)
{
    char d[64], slow[128], fails[128], err[256] = "";
    double t0;
    ui_show p;

    fk_tmpdir(d);
    snprintf(slow, sizeof slow, "%s/slow", d);
    snprintf(fails, sizeof fails, "%s/fails", d);
    fake_systemctl(slow, "exec sleep 5\n");
    fake_systemctl(fails, "echo 'Failed to connect to bus' >&2\nexit 1\n");

    t0 = now_s();
    CHECK(ui_systemctl_show(slow, "bouquetd.service", &p, err, sizeof err) != 0);
    CHECK(now_s() - t0 < UI_SHOW_TIMEOUT_MS / 1000.0 + 1.5);
    CHECK(contains(err, "timed out"));

    err[0] = '\0';
    CHECK(ui_systemctl_show(fails, "bouquetd.service", &p, err, sizeof err) != 0);
    CHECK(contains(err, "Failed to connect to bus"));
    fk_rmtree(d);
}

static void test_asks_only_for_the_properties_it_reads(void)
{
    char d[64], path[128], args_path[160], err[256] = "", body[1024], show[512];
    unsigned char *args;
    size_t n = 0;
    ui_show p;
    FILE *f;

    fk_tmpdir(d);
    snprintf(path, sizeof path, "%s/systemctl", d);
    fk_show_text(show, sizeof show, "active", "running", BOX_HEALTHY, "loaded");
    snprintf(body, sizeof body,
             "for a in \"$@\"; do printf '%%s\\n' \"$a\"; done > \"$0.args\"\n"
             "printf 'LC_ALL=%%s\\n' \"$LC_ALL\" >> \"$0.args\"\n"
             "cat <<'EOF'\n%sEOF\n",
             show);
    fake_systemctl(path, body);
    CHECK(ui_systemctl_show(path, "bouquetd.service", &p, err, sizeof err) == 0);
    CHECK(strcmp(p.sub, "running") == 0);

    snprintf(args_path, sizeof args_path, "%s.args", path);
    f = fopen(args_path, "rb");
    CHECK(f != NULL);
    if (f) {
        args = calloc(4096, 1);
        n = args ? fread(args, 1, 4095, f) : 0;
        fclose(f);
        CHECK(n > 0);
        CHECK(args && strncmp((char *)args, "show\nbouquetd.service\n", 22) == 0);
        CHECK(contains((char *)args, "--property=" UI_SHOW_PROPERTIES "\n"));
        CHECK(contains((char *)args, "--no-pager\n"));
        CHECK(contains((char *)args, "LC_ALL=C\n"));
        free(args);
    }
    fk_rmtree(d);
}

static char *slurp_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf = calloc(4096, 1);

    if (f && buf)
        (void)!fread(buf, 1, 4095, f);
    if (f)
        fclose(f);
    return buf;
}

static void test_control_runs_systemctl_action_unit_without_prompting(void)
{
    char d[64], path[128], args_path[160], err[256] = "";
    char *args;

    fk_tmpdir(d);
    snprintf(path, sizeof path, "%s/systemctl", d);
    fake_systemctl(path, "for a in \"$@\"; do printf '%s\\n' \"$a\"; done > \"$0.args\"\n"
                         "printf 'LC_ALL=%s\\n' \"$LC_ALL\" >> \"$0.args\"\n");
    snprintf(args_path, sizeof args_path, "%s.args", path);

    CHECK(ui_systemctl_control(path, "restart", "bouquetd.service", err, sizeof err) == 0);
    args = slurp_text(args_path);
    CHECK(args && strcmp(args, "restart\n--no-ask-password\nbouquetd.service\nLC_ALL=C\n") == 0);
    free(args);
    fk_rmtree(d);
}

static void test_control_failure_and_missing_systemctl_are_errors(void)
{
    char d[64], fails[128], err[256] = "";

    fk_tmpdir(d);
    snprintf(fails, sizeof fails, "%s/fails", d);
    fake_systemctl(fails, "echo 'Failed to start bouquetd.service: Access denied' >&2\nexit 4\n");
    CHECK(ui_systemctl_control(fails, "start", "bouquetd.service", err, sizeof err) != 0);
    CHECK(contains(err, "systemctl start failed: Failed to start bouquetd.service: Access denied"));

    err[0] = '\0';
    CHECK(ui_systemctl_control("build/no-such-dir/systemctl", "stop", "bouquetd.service", err, sizeof err) != 0);
    CHECK(contains(err, "systemctl not found"));
    fk_rmtree(d);
}

static void test_control_refuses_other_actions_without_running_anything(void)
{
    static const char *const bad[] = { "enable", "disable", "mask", "kill", "show", "", "start;reboot" };
    char d[64], path[128], ran[160], err[256];

    fk_tmpdir(d);
    snprintf(path, sizeof path, "%s/systemctl", d);
    snprintf(ran, sizeof ran, "%s.ran", path);
    fake_systemctl(path, "touch \"$0.ran\"\n");
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        err[0] = '\0';
        CHECK(!ui_control_action_valid(bad[i]));
        CHECK(ui_systemctl_control(path, bad[i], "bouquetd.service", err, sizeof err) != 0);
        CHECK(contains(err, "refusing"));
    }
    CHECK(access(ran, F_OK) != 0);
    CHECK(ui_control_action_valid("start") && ui_control_action_valid("stop") && ui_control_action_valid("restart"));
    fk_rmtree(d);
}

static void test_real_systemctl_never_crashes(void)
{
    char err[256] = "";
    ui_show p;

    if (access(UI_SYSTEMCTL, X_OK) != 0) {
        printf("  (skipped: no %s)\n", UI_SYSTEMCTL);
        return;
    }
    if (ui_systemctl_show(UI_SYSTEMCTL, "bouquetd.service", &p, err, sizeof err) == 0)
        CHECK(p.load[0] != '\0');
    else
        CHECK(err[0] != '\0'); /* e.g. a container without systemd */
}

/* ---- bouquetd's STATUS= text ---- */

static void test_bouquetd_format(void)
{
    const char *st[UI_N_DAEMONS];

    /* bouquetd.c notify_status(); format pinned by tests/test_bouquetd.c */
    CHECK(ui_parse_status_text("logd up, logicd starting, scaled restarting, pird OFFLINE", st));
    CHECK(st[0] && strcmp(st[0], "up") == 0);
    CHECK(st[1] && strcmp(st[1], "starting") == 0);
    CHECK(st[2] && strcmp(st[2], "restarting") == 0);
    CHECK(st[3] && strcmp(st[3], "OFFLINE") == 0);
    CHECK(st[4] == NULL);
}

static void test_no_children_and_junk(void)
{
    const char *st[UI_N_DAEMONS];

    CHECK(ui_parse_status_text("no children", st));
    for (int i = 0; i < UI_N_DAEMONS; i++)
        CHECK(st[i] == NULL);
    CHECK(ui_parse_status_text("logd up, bogus, mystery up, pird sleeping", st));
    CHECK(st[0] && strcmp(st[0], "up") == 0);
    CHECK(st[3] && strcmp(st[3], "unknown") == 0);
    CHECK(st[1] == NULL && st[2] == NULL && st[4] == NULL);
    CHECK(!ui_parse_status_text("", st));
}

/* ---- /proc ---- */

static void test_process_numbers(void)
{
    char d[64], root[128];
    double up = 0;
    ui_proc p;

    fk_tmpdir(d);
    snprintf(root, sizeof root, "%s/proc", d);
    fk_proc_init(root, 1000.0);
    fk_proc_add(root, 812, "bouquetd", 1, 100.0, 1200, 8, 21);
    CHECK(ui_read_proc(root, 812, 100, &p));
    CHECK(p.pid == 812 && p.ppid == 1 && strcmp(p.comm, "bouquetd") == 0 && p.rss_kb == 1200 && p.fds == 8);
    CHECK(near(p.start_s, 100.0));
    CHECK(near(p.cpu_s, 0.24)); /* utime 21 + stime 3 ticks */
    CHECK(ui_boot_seconds(root, &up) == 0 && near(up, 1000.0));
    fk_rmtree(d);
}

static void test_comm_with_spaces_and_parens(void)
{
    char d[64], root[128];
    ui_proc p;

    fk_tmpdir(d);
    snprintf(root, sizeof root, "%s/proc", d);
    fk_proc_init(root, 1000.0);
    fk_proc_add(root, 900, "we (ird) name", 812, 5.0, 900, 5, 12);
    CHECK(ui_read_proc(root, 900, 100, &p));
    CHECK(strcmp(p.comm, "we (ird) name") == 0);
    CHECK(p.ppid == 812);
    fk_rmtree(d);
}

static void test_children_of_a_pid(void)
{
    char d[64], root[128];
    ui_proc kids[8];
    int n;
    bool logd = false, logicd = false;

    fk_tmpdir(d);
    snprintf(root, sizeof root, "%s/proc", d);
    fk_proc_init(root, 1000.0);
    fk_proc_add(root, 812, "bouquetd", 1, 100.0, 900, 5, 12);
    fk_proc_add(root, 815, "logd", 812, 100.1, 900, 5, 12);
    fk_proc_add(root, 816, "logicd", 812, 100.2, 900, 5, 12);
    fk_proc_add(root, 999, "sshd", 1, 3.0, 900, 5, 12);
    n = ui_children(root, 812, 100, kids, 8);
    CHECK(n == 2);
    for (int i = 0; i < n; i++) {
        logd |= strcmp(kids[i].comm, "logd") == 0;
        logicd |= strcmp(kids[i].comm, "logicd") == 0;
    }
    CHECK(logd && logicd);
    fk_rmtree(d);
}

static void test_find_by_comm(void)
{
    char d[64], root[128], zpath[256];
    ui_proc p;

    fk_tmpdir(d);
    snprintf(root, sizeof root, "%s/proc", d);
    fk_proc_init(root, 1000.0);
    fk_proc_add(root, 999, "sshd", 1, 3.0, 900, 5, 12);
    CHECK(ui_find_by_comm(root, "bouquetd", 100, &p) == 0);
    CHECK(p.pid == 0);
    fk_proc_add(root, 812, "bouquetd", 1, 100.0, 900, 5, 12);
    CHECK(ui_find_by_comm(root, "bouquetd", 100, &p) == 1);
    CHECK(p.pid == 812);
    fk_proc_add(root, 820, "bouquetd", 1, 200.0, 900, 5, 12);
    CHECK(ui_find_by_comm(root, "bouquetd", 100, &p) == 2);
    /* a zombie (State Z in stat) is not a running bouquetd */
    snprintf(zpath, sizeof zpath, "%s/820/stat", root);
    fk_write_text(zpath, "820 (bouquetd) Z 1 0 0 0 0 0 0 0 0 0 1 1 0 0 0 0 0 0 20000 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    CHECK(ui_find_by_comm(root, "bouquetd", 100, &p) == 1);
    CHECK(p.pid == 812);
    CHECK(ui_find_by_comm("/nonexistent-proc", "bouquetd", 100, &p) == 0);
    fk_rmtree(d);
}

static void test_gone_process_is_false(void)
{
    char d[64], root[128];
    ui_proc p;

    fk_tmpdir(d);
    snprintf(root, sizeof root, "%s/proc", d);
    fk_proc_init(root, 1000.0);
    CHECK(!ui_read_proc(root, 4242, 100, &p));
    fk_rmtree(d);
}

static void test_real_proc_self(void)
{
    long tck = sysconf(_SC_CLK_TCK);
    double up = 0;
    ui_proc p;

    if (access("/proc/self/stat", R_OK) != 0) {
        printf("  (skipped: no /proc)\n");
        return;
    }
    CHECK(ui_read_proc("/proc", (int)getpid(), tck, &p));
    CHECK(p.pid == (int)getpid() && p.ppid == (int)getppid());
    CHECK(p.rss_kb > 0);
    CHECK(p.fds >= 3);
    CHECK(ui_boot_seconds("/proc", &up) == 0 && p.start_s <= up);
}

int main(void)
{
    RUN(test_key_value_lines);
    RUN(test_value_may_contain_equals_and_blank_lines_are_skipped);
    RUN(test_missing_systemctl_is_a_source_error);
    RUN(test_timeout_and_failure_are_source_errors);
    RUN(test_asks_only_for_the_properties_it_reads);
    RUN(test_control_runs_systemctl_action_unit_without_prompting);
    RUN(test_control_failure_and_missing_systemctl_are_errors);
    RUN(test_control_refuses_other_actions_without_running_anything);
    RUN(test_real_systemctl_never_crashes);
    RUN(test_bouquetd_format);
    RUN(test_no_children_and_junk);
    RUN(test_process_numbers);
    RUN(test_comm_with_spaces_and_parens);
    RUN(test_children_of_a_pid);
    RUN(test_find_by_comm);
    RUN(test_gone_process_is_false);
    RUN(test_real_proc_self);
    if (check_failures) {
        fprintf(stderr, "ui_sys: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
