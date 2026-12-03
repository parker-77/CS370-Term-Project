/*
 * ui/uimodel.c: what the interface claims, from synthetic logs and a fake
 * machine. The core-down and sensor-FAULT paths are the ones graded at the
 * demo (handout 11). Synthetic data only.
 */
#include "ui_fakes.h"

#define OPTS(...) ((box_opts){ __VA_ARGS__ })

static bool states_are(const ui_snapshot *s, const char *a, const char *b)
{
    return strcmp(s->sensors[0].state, a) == 0 && strcmp(s->sensors[1].state, b) == 0;
}

static bool all_daemons(const ui_snapshot *s, const char *state)
{
    for (int i = 0; i < UI_N_DAEMONS; i++)
        if (strcmp(s->daemons[i].state, state) != 0)
            return false;
    return true;
}

/* ---- healthy ---- */

static void test_everything_up_and_ok(void)
{
    static const char *const want[] = { "up", "up", "up", "up", "off" };
    ui_snapshot s;
    ui_event v;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_DEPOSIT, 0, 300);
    box_add(&b, FK_WEIGHT_DELTA, -450, 310);
    box_add(&b, FK_PAID, 450, 310);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.overall, "OK") == 0);
    CHECK(strcmp(s.core.state, "UP") == 0);
    for (int i = 0; i < UI_N_DAEMONS; i++)
        CHECK(strcmp(s.daemons[i].state, want[i]) == 0);
    CHECK(daemon_row(&s, "logicd")->pid == 816);
    CHECK(near(daemon_row(&s, "logicd")->uptime_s, 1000.0 - LOGICD_START_S));
    CHECK(states_are(&s, "OK", "OK"));
    CHECK(s.last_verdict >= 0);
    if (s.last_verdict >= 0) {
        ui_event_of(&s, (size_t)s.last_verdict, &v);
        CHECK(strcmp(v.type, "PAID") == 0);
    }
    CHECK(s.live);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_events_are_described_with_exact_ages(void)
{
    ui_snapshot s;
    ui_event last, prev;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_WEIGHT_DELTA, -450, 310);
    box_add(&b, FK_UNPAID, 450, 400);
    box_snap(&b, &s, NULL);
    CHECK(s.scan.n == 4);
    if (s.scan.n == 4) {
        ui_event_of(&s, 3, &last);
        ui_event_of(&s, 2, &prev);
        CHECK(strcmp(last.type, "UNPAID") == 0 && last.r->seq == 4 && last.r->value == 450);
        CHECK(contains(last.detail, "450 g"));
        CHECK(last.alert);
        CHECK(last.age_exact);
        CHECK(near(last.age_s, 600.0)); /* mono 1000 s now, 400 s then */
        CHECK(contains(prev.detail, "removed 450 g"));
        CHECK(!prev.alert);
    }
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_counts_this_boot_only(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_DEPOSIT, 0, 300);
    box_add_full(&b, FK_DEPOSIT, 0, 50, BOX_BOOT - 1, 0, false);
    box_add(&b, FK_WEIGHT_DELTA, -450, 310);
    box_add(&b, FK_WEIGHT_DELTA, 440, 320);
    box_add(&b, FK_PAID, 450, 310);
    box_snap(&b, &s, NULL);
    CHECK(s.has_this_boot);
    CHECK(s.this_boot.deposit == 1 && s.this_boot.weight_removed == 1 && s.this_boot.weight_added == 1 &&
          s.this_boot.paid == 1);
    CHECK(s.read.deposit == 2);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_data_dir_other_than_the_live_one_is_labelled(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_snap(&b, &s, "/var/lib/bouquet");
    CHECK(!s.live);
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- the core is down ---- */

static void test_stale_status_text_is_never_reported_as_up(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.active = "failed", .sub = "failed", .no_procs = true));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    CHECK(strcmp(s.overall, "CORE DOWN") == 0);
    CHECK(all_daemons(&s, "down"));
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(contains(sensor(&s, "scale")->detail, "core is down"));
    CHECK(s.scan.n == 2); /* the history is still shown */
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_waiting_to_auto_restart_is_down(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.active = "activating", .sub = "auto-restart", .no_procs = true));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_starting_uses_the_fresh_status(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.active = "activating", .sub = "start", .status = "logd up, logicd starting"));
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "STARTING") == 0);
    CHECK(strcmp(s.overall, "DEGRADED") == 0);
    CHECK(strcmp(daemon_row(&s, "logicd")->state, "starting") == 0);
    CHECK(strcmp(daemon_row(&s, "pird")->state, "off") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_not_installed_is_down(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.load = "not-found", .active = "inactive", .sub = "dead", .status = ""));
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_systemd_unreadable_is_unknown_not_ok(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.show_error = "systemctl not found"));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "UNKNOWN") == 0);
    CHECK(strcmp(s.overall, "UNKNOWN") == 0);
    CHECK(contains(s.core.error, "systemctl not found"));
    CHECK(all_daemons(&s, "unknown"));
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- bouquetd started by hand (make run): systemd has nothing running ---- */

/* systemd's real answer for an installed, stopped unit: no MainPID, no STATUS= */
static void idle_unit(box *b, const char *active, const char *sub, const char *mainpid)
{
    fk_fmt(b->fm.show, sizeof b->fm.show,
           "LoadState=loaded\nActiveState=%s\nSubState=%s\nMainPID=%s\nNRestarts=0\nStatusText=\n"
           "StateChangeTimestampMonotonic=100000000\n",
           active, sub, mainpid);
}

static void test_manual_bouquetd_is_adopted(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    idle_unit(&b, "inactive", "dead", "0");
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "UP") == 0);
    CHECK(s.core.manual);
    CHECK(s.core.main_pid == 812);
    CHECK(near(s.core.for_s, 1000.0 - 100.0));
    CHECK(strcmp(daemon_row(&s, "logd")->state, "up") == 0);
    CHECK(strcmp(daemon_row(&s, "logicd")->state, "up") == 0);
    CHECK(states_are(&s, "OK", "OK"));
    /* running without a supervisor is never a plain OK */
    CHECK(strcmp(s.overall, "DEGRADED") == 0);
    CHECK(contains(s.reasons[0], "outside systemd"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_manual_missing_child_is_off_and_sensor_not_ok(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.no_procs = true));
    idle_unit(&b, "inactive", "dead", "0");
    fk_proc_add(b.proc, 812, "bouquetd", 1, 100.0, 1100, 5, 12);
    fk_proc_add(b.proc, 815, "logd", 812, 100.1, 900, 5, 12);
    fk_proc_add(b.proc, 816, "logicd", 812, LOGICD_START_S, 900, 5, 12);
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "UP") == 0);
    CHECK(strcmp(daemon_row(&s, "pird")->state, "off") == 0);
    CHECK(strcmp(daemon_row(&s, "scaled")->state, "off") == 0);
    CHECK(strcmp(sensor(&s, "pir")->state, "DOWN") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_inactive_and_no_bouquetd_stays_down(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.no_procs = true));
    idle_unit(&b, "inactive", "dead", "0");
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    CHECK(!s.core.manual);
    CHECK(all_daemons(&s, "down"));
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_two_bouquetds_are_not_guessed(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    idle_unit(&b, "inactive", "dead", "0");
    fk_proc_add(b.proc, 900, "bouquetd", 1, 50.0, 1100, 5, 12);
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    CHECK(!s.core.manual);
    CHECK(contains(s.core.why, "2 bouquetd processes"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_failed_unit_with_a_stray_bouquetd_stays_down(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.active = "failed", .sub = "failed"));
    idle_unit(&b, "failed", "failed", "0");
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    CHECK(!s.core.manual);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_systemd_pid_wins_over_the_fallback(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    idle_unit(&b, "inactive", "dead", "812");
    box_snap(&b, &s, NULL);
    CHECK(strcmp(s.core.state, "DOWN") == 0);
    CHECK(!s.core.manual);
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- sensor faults ---- */

static void test_unplugged_scale(void)
{
    const ui_sensor_row *scale;
    ui_snapshot s;
    ui_event last;
    box b;

    /* scaled: SM_SENSOR_FAULT 201, exits 5, bouquetd restarts it */
    box_init(&b, OPTS(.status = "logd up, logicd up, scaled restarting, pird up"));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 201, 400);
    box_snap(&b, &s, NULL);
    scale = sensor(&s, "scale");
    CHECK(strcmp(scale->state, "FAULT") == 0);
    CHECK(contains(scale->detail, "no HX711 data"));
    CHECK(contains(scale->detail, "restarting"));
    CHECK(scale->record && scale->record->seq == 3);
    CHECK(strcmp(sensor(&s, "pir")->state, "OK") == 0);
    CHECK(strcmp(s.overall, "DEGRADED") == 0);
    ui_event_of(&s, s.scan.n - 1, &last);
    CHECK(last.alert);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_pir_stuck(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 101, 400);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "pir")->state, "FAULT") == 0);
    CHECK(contains(sensor(&s, "pir")->detail, "PIR stuck"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_scale_back_online(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 201, 400);
    box_add(&b, FK_SENSOR_OK, 1, 500);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "scale")->state, "OK") == 0);
    CHECK(strcmp(s.overall, "OK") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_fault_then_spurious_ok_then_fault_ends_fault(void)
{
    ui_snapshot s;
    box b;

    /* logicd's on_reading() logs OK right before FAULT for a stale sensor */
    box_init(&b, OPTS(0));
    box_add(&b, FK_SENSOR_OK, 0, 200);
    box_add(&b, FK_SENSOR_OK, 1, 300);
    box_add(&b, FK_SENSOR_FAULT, 201, 300);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "scale")->state, "FAULT") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_sensor_daemon_offline_without_a_fault_record_is_down(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.status = "logd up, logicd up, scaled up, pird OFFLINE"));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "pir")->state, "DOWN") == 0);
    CHECK(contains(sensor(&s, "pir")->detail, "OFFLINE"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_logicd_not_up_means_nobody_judges(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(.status = "logd up, logicd restarting, scaled up, pird up"));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(contains(sensor(&s, "pir")->detail, "logicd"));
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- SENSOR_FAULT value 1: logicd lost a sensor's connection and does not say which ---- */

static void test_only_one_sensor_was_ok(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    box_add(&b, FK_SENSOR_OK, 1, 200);
    box_add(&b, FK_SENSOR_FAULT, 1, 300);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "scale")->state, "FAULT") == 0);
    CHECK(contains(sensor(&s, "scale")->detail, "disconnected"));
    CHECK(strcmp(sensor(&s, "pir")->state, "UNKNOWN") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_kill_9_pird_then_restart(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 1, 400);
    box_add(&b, FK_SENSOR_OK, 0, 401);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "OK", "OK"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_ambiguous_until_resolved(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 1, 400);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(contains(sensor(&s, "pir")->detail, "does not record which"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_named_fault_resolves_the_other(void)
{
    ui_snapshot s;
    box b;

    /* a named fault is logged only on OK -> faulted, so the disconnect was the other sensor's */
    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 1, 400);
    box_add(&b, FK_SENSOR_FAULT, 201, 401);
    box_snap(&b, &s, NULL);
    CHECK(strcmp(sensor(&s, "pir")->state, "FAULT") == 0);
    CHECK(contains(sensor(&s, "pir")->detail, "disconnected"));
    CHECK(strcmp(sensor(&s, "scale")->state, "FAULT") == 0);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_both_disconnected(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add(&b, FK_SENSOR_FAULT, 1, 400);
    box_add(&b, FK_SENSOR_FAULT, 1, 401);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "FAULT", "FAULT"));
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- freshness ---- */

static void test_previous_boot_records_do_not_count(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    box_add_full(&b, FK_SENSOR_OK, 0, 200, BOX_BOOT - 1, 0, false);
    box_add_full(&b, FK_SENSOR_OK, 1, 200, BOX_BOOT - 1, 0, false);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(contains(sensor(&s, "pir")->detail, "since logicd started"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_records_before_logicd_started_do_not_count(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    box_add(&b, FK_SENSOR_OK, 0, 50.0);
    box_add(&b, FK_SENSOR_OK, 1, 60.0);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_unknown_boot_means_nothing_is_fresh(void)
{
    ui_snapshot s;
    ui_event last;
    box b;

    box_init(&b, OPTS(.no_boot_state = true));
    both_ok(&b);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(!s.has_boot);
    ui_event_of(&s, s.scan.n - 1, &last);
    CHECK(!last.age_exact);
    ui_snapshot_free(&s);
    box_free(&b);
}

static void test_gap_after_the_last_record_makes_the_state_unknown(void)
{
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    both_ok(&b);
    box_add_full(&b, FK_GAP, 3, 400, 0, 0, true);
    box_snap(&b, &s, NULL);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    CHECK(contains(sensor(&s, "scale")->detail, "lost"));
    CHECK(s.gaps == 1 && s.lost == 3);
    ui_snapshot_free(&s);
    box_free(&b);
}

/* ---- log problems ---- */

static void test_unreadable_log_is_reported_and_degrades(void)
{
    char missing[256];
    ui_snapshot s;
    box b;

    box_init(&b, OPTS(0));
    snprintf(missing, sizeof missing, "%s/missing", b.dir);
    CHECK(ui_snapshot_build(&s, missing, "bouquetd.service", &b.fm.m, UI_DEFAULT_MAX_RECORDS, UI_LIVE_DATA_DIR) ==
          0);
    CHECK(contains(s.scan.error, "does not exist"));
    CHECK(strcmp(s.overall, "DEGRADED") == 0);
    CHECK(states_are(&s, "UNKNOWN", "UNKNOWN"));
    ui_snapshot_free(&s);
    box_free(&b);
}

int main(void)
{
    RUN(test_everything_up_and_ok);
    RUN(test_events_are_described_with_exact_ages);
    RUN(test_counts_this_boot_only);
    RUN(test_data_dir_other_than_the_live_one_is_labelled);
    RUN(test_stale_status_text_is_never_reported_as_up);
    RUN(test_waiting_to_auto_restart_is_down);
    RUN(test_starting_uses_the_fresh_status);
    RUN(test_not_installed_is_down);
    RUN(test_systemd_unreadable_is_unknown_not_ok);
    RUN(test_manual_bouquetd_is_adopted);
    RUN(test_manual_missing_child_is_off_and_sensor_not_ok);
    RUN(test_inactive_and_no_bouquetd_stays_down);
    RUN(test_two_bouquetds_are_not_guessed);
    RUN(test_failed_unit_with_a_stray_bouquetd_stays_down);
    RUN(test_systemd_pid_wins_over_the_fallback);
    RUN(test_unplugged_scale);
    RUN(test_pir_stuck);
    RUN(test_scale_back_online);
    RUN(test_fault_then_spurious_ok_then_fault_ends_fault);
    RUN(test_sensor_daemon_offline_without_a_fault_record_is_down);
    RUN(test_logicd_not_up_means_nobody_judges);
    RUN(test_only_one_sensor_was_ok);
    RUN(test_kill_9_pird_then_restart);
    RUN(test_ambiguous_until_resolved);
    RUN(test_named_fault_resolves_the_other);
    RUN(test_both_disconnected);
    RUN(test_previous_boot_records_do_not_count);
    RUN(test_records_before_logicd_started_do_not_count);
    RUN(test_unknown_boot_means_nothing_is_fresh);
    RUN(test_gap_after_the_last_record_makes_the_state_unknown);
    RUN(test_unreadable_log_is_reported_and_degrades);
    if (check_failures) {
        fprintf(stderr, "ui_model: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
