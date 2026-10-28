#include <stdio.h>
#include <string.h>

#include "../src/sup/restart.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#define SEC 1000ULL
#define MIN (60 * SEC)

static restart_cfg cfg(void)
{
    return restart_cfg_default();
}

static void test_default_config_is_valid_and_matches_design(void)
{
    restart_cfg c = cfg();
    CHECK(restart_cfg_valid(&c));
    CHECK(c.storm_max == 5 && c.storm_window_ms == 10 * MIN); /* row 11 */
    CHECK(c.offline_retry_ms == 60 * SEC);
}

static void test_invalid_configs_are_rejected(void)
{
    restart_cfg c = cfg();
    c.base_ms = 0;
    CHECK(!restart_cfg_valid(&c));
    c = cfg();
    c.cap_ms = c.base_ms - 1;
    CHECK(!restart_cfg_valid(&c));
    c = cfg();
    c.storm_max = 0;
    CHECK(!restart_cfg_valid(&c));
    c = cfg();
    c.storm_max = SUP_RESTART_RING; /* would overflow the history */
    CHECK(!restart_cfg_valid(&c));
    c = cfg();
    c.stable_ms = 0;
    CHECK(!restart_cfg_valid(&c));
}

static void test_backoff_doubles_then_caps(void)
{
    restart_cfg c = cfg();
    const uint32_t want[] = { 100, 200, 400, 800, 1600, 3200, 5000, 5000 };
    for (uint32_t i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(restart_backoff_ms(&c, i + 1) == want[i]);
}

static void test_backoff_never_overflows(void)
{
    restart_cfg c = cfg();
    CHECK(restart_backoff_ms(&c, 0) == c.base_ms);
    CHECK(restart_backoff_ms(&c, 64) == c.cap_ms);
    CHECK(restart_backoff_ms(&c, 1000000) == c.cap_ms);
    c.base_ms = 3000000000u;
    c.cap_ms = 4000000000u;
    CHECK(restart_backoff_ms(&c, 5) == 4000000000u);
}

static void test_five_restarts_are_fine_the_sixth_is_offline(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);
    const uint32_t want[] = { 100, 200, 400, 800, 1600 };
    uint64_t t = 1000;

    for (int i = 0; i < 5; i++) {
        restart_decision d = restart_on_failure(&st, &c, t, 50, false);
        CHECK(d.kind == RESTART_BACKOFF);
        CHECK(d.delay_ms == want[i]);
        CHECK(d.recent == (uint32_t)i + 1);
        t += 2 * SEC;
    }
    restart_decision d = restart_on_failure(&st, &c, t, 50, false);
    CHECK(d.kind == RESTART_OFFLINE && d.delay_ms == 60 * SEC && d.recent == 6);
    CHECK(st.offline);
}

static void test_slow_failures_never_make_a_storm(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);

    /* one failure every 3 minutes: never more than 4 inside any 10 minutes */
    for (int i = 0; i < 20; i++) {
        restart_decision d = restart_on_failure(&st, &c, (uint64_t)i * 3 * MIN, 1 * SEC, false);
        CHECK(d.kind == RESTART_BACKOFF);
        CHECK(d.recent <= 4);
    }
}

static void test_six_slow_failures_inside_ten_minutes_do_go_offline(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);
    restart_decision d = {0};

    for (int i = 0; i < 6; i++) /* every 100 s, each child ran 90 s: stable, but still 6 in 10 min */
        d = restart_on_failure(&st, &c, (uint64_t)i * 100 * SEC, 90 * SEC, false);
    CHECK(d.kind == RESTART_OFFLINE);
}

static void test_exactly_at_the_window_edge(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);

    for (int i = 0; i < 5; i++)
        restart_on_failure(&st, &c, 0, 10, false);   /* 5 failures at t=0 */
    /* The 6th exactly one window later: the t=0 failures have just expired. */
    restart_decision d = restart_on_failure(&st, &c, c.storm_window_ms, 10, false);
    CHECK(d.recent == 1);
    CHECK(d.kind == RESTART_BACKOFF); /* only 1 recent failure: not a storm */
}

static void test_offline_retry_cadence_and_stickiness(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);
    uint64_t t = 0;

    for (int i = 0; i < 6; i++, t += SEC)
        restart_on_failure(&st, &c, t, 10, false);
    CHECK(st.offline);

    /* Every retry that fails fast keeps it OFFLINE, even long after the window emptied. */
    for (int i = 0; i < 5; i++) {
        t += 25 * MIN;
        restart_decision d = restart_on_failure(&st, &c, t, 10, false);
        CHECK(d.kind == RESTART_OFFLINE && d.delay_ms == 60 * SEC);
    }
}

static void test_stable_run_leaves_offline_and_resets_the_streak(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);
    uint64_t t = 0;

    for (int i = 0; i < 6; i++, t += SEC)
        restart_on_failure(&st, &c, t, 10, false);
    CHECK(st.offline && st.streak == 6);

    restart_on_stable(&st); /* the retry stayed up for stable_ms */
    CHECK(!st.offline && st.streak == 0);
    restart_decision d = restart_on_failure(&st, &c, t + 40 * SEC, 5 * SEC, false);
    /* the old failures are still inside the window: 7 recent => straight back OFFLINE */
    CHECK(d.kind == RESTART_OFFLINE);

    restart_init(&st);
    restart_on_failure(&st, &c, 0, 10, false);
    restart_on_failure(&st, &c, SEC, 10, false);
    d = restart_on_failure(&st, &c, 2 * SEC, 31 * SEC, false); /* this one had run long enough */
    CHECK(d.kind == RESTART_BACKOFF && d.delay_ms == c.base_ms); /* streak reset: first delay again */
}

static void test_config_error_goes_offline_immediately(void)
{
    restart_cfg c = cfg();
    restart_state st;
    restart_init(&st);

    restart_decision d = restart_on_failure(&st, &c, 5000, 10, true);
    CHECK(d.kind == RESTART_OFFLINE && d.delay_ms == c.offline_retry_ms);
    CHECK(st.offline);
}

static void test_history_never_overflows(void)
{
    restart_cfg c = cfg();
    c.storm_max = SUP_RESTART_RING - 1;
    c.storm_window_ms = 1000000ULL * MIN;
    restart_state st;
    restart_init(&st);

    for (int i = 0; i < 1000; i++) {
        restart_on_failure(&st, &c, (uint64_t)i, 1, false);
        CHECK(st.n_recent <= SUP_RESTART_RING);
    }
}

int main(void)
{
    test_default_config_is_valid_and_matches_design();
    test_invalid_configs_are_rejected();
    test_backoff_doubles_then_caps();
    test_backoff_never_overflows();
    test_five_restarts_are_fine_the_sixth_is_offline();
    test_slow_failures_never_make_a_storm();
    test_six_slow_failures_inside_ten_minutes_do_go_offline();
    test_exactly_at_the_window_edge();
    test_offline_retry_cadence_and_stickiness();
    test_stable_run_leaves_offline_and_resets_the_streak();
    test_config_error_goes_offline_immediately();
    test_history_never_overflows();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all restart tests passed");
    return 0;
}
