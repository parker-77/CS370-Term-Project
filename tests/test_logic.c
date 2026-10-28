#include <stdint.h>
#include <stdio.h>

#include "../src/logic/logic.h"

/*
 * Every time and weight below is derived from the config (config/logic_config.h),
 * so the suite holds for any sane override of the defaults.
 */

#define SEC 1000000000ULL
#define T0  (1000000ULL * SEC) /* arbitrary base, far from 0 */

_Static_assert(LOGIC_DEFAULT_WINDOW_S > 0, "window must be positive");
_Static_assert(LOGIC_DEFAULT_PRE_WINDOW_S >= 0, "pre-window must not be negative");
_Static_assert(LOGIC_DEFAULT_MIN_TAKE_GRAMS > 0, "min take must be positive");
_Static_assert(LOGIC_MAX_TAKES > 0 && LOGIC_MAX_DEPOSITS > 0, "tables need room");

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static logic_config cfg;
#define W (cfg.window_ns)
#define P (cfg.pre_window_ns)
#define G (-4 * cfg.min_take_grams) /* a take delta, comfortably over the threshold */
#define GRAMS_TAKEN (4 * cfg.min_take_grams)

static logic_state fresh(void)
{
    logic_state s;
    CHECK(logic_init(&s, &cfg) == 0);
    return s;
}

static void test_default_config_is_valid(void)
{
    logic_state s;
    logic_config d = logic_default_config();
    CHECK(d.window_ns == (uint64_t)LOGIC_DEFAULT_WINDOW_S * SEC);
    CHECK(d.pre_window_ns == (uint64_t)LOGIC_DEFAULT_PRE_WINDOW_S * SEC);
    CHECK(d.min_take_grams == LOGIC_DEFAULT_MIN_TAKE_GRAMS);
    CHECK(logic_init(&s, &d) == 0);
}

static void test_init_rejects_bad_config(void)
{
    logic_state s;
    logic_config bad = cfg;
    bad.window_ns = 0;
    CHECK(logic_init(&s, &bad) == -1);
    bad = cfg;
    bad.min_take_grams = 0;
    CHECK(logic_init(&s, &bad) == -1);
}

static void test_take_then_deposit_is_paid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    CHECK(a.n == 0);
    logic_deposit(&s, T0 + W / 2, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID && a.v[0].grams == GRAMS_TAKEN);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 0);
}

static void test_pay_first_is_paid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, T0, &a);
    CHECK(a.n == 0);
    logic_weight_delta(&s, T0 + P, G, &a); /* last instant the deposit counts */
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
    logic_tick(&s, T0 + 10 * W + 10 * P, &a);
    CHECK(a.n == 0);
}

static void test_deposit_stamped_before_take_arrives_late(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_deposit(&s, T0 - P, &a); /* stamped earlier, arrived later */
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
}

static void test_unmatched_take_is_unpaid_at_deadline(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    CHECK(logic_next_deadline(&s) == T0 + W);
    logic_tick(&s, T0 + W - 1, &a);
    CHECK(a.n == 0);
    logic_tick(&s, T0 + W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID && a.v[0].grams == GRAMS_TAKEN);
    CHECK(logic_next_deadline(&s) == UINT64_MAX);
}

static void test_window_boundary_is_half_open(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_deposit(&s, T0 + W, &a); /* exactly at deadline: too late */
    CHECK(a.n == 0);
    logic_tick(&s, T0 + W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_lone_deposit_becomes_donation(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, T0, &a);
    CHECK(logic_next_deadline(&s) == T0 + P + 1);
    logic_tick(&s, T0 + P, &a);
    CHECK(a.n == 0);
    logic_tick(&s, T0 + P + 1, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_DONATION);
}

static void test_deposit_outside_pre_window_does_not_match(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, T0, &a);
    logic_weight_delta(&s, T0 + P + 1, G, &a); /* one ns past the pre-window */
    CHECK(a.n == 0);
    logic_tick(&s, T0 + 10 * W + 10 * P, &a);
    CHECK(a.n == 2);
}

static void test_one_deposit_settles_one_take(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_weight_delta(&s, T0 + 1, G, &a);
    logic_deposit(&s, T0 + 2, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_fault_during_window_is_unknown(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_sensor_fault(&s, LOGIC_SRC_BEAM);
    logic_sensor_ok(&s, LOGIC_SRC_BEAM);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_fault_active_at_take_is_unknown(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_sensor_fault(&s, LOGIC_SRC_BEAM);
    logic_weight_delta(&s, T0, G, &a);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_cleared_fault_before_take_is_unpaid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_sensor_fault(&s, LOGIC_SRC_SCALE);
    logic_sensor_ok(&s, LOGIC_SRC_SCALE);
    logic_weight_delta(&s, T0, G, &a);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_fault_does_not_block_a_matching_deposit(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_sensor_fault(&s, LOGIC_SRC_SCALE);
    logic_deposit(&s, T0 + W / 2, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
}

static void test_small_and_positive_deltas_ignored(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, -(cfg.min_take_grams - 1), &a);
    logic_weight_delta(&s, T0 + 1, GRAMS_TAKEN, &a);
    CHECK(a.n == 0);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 0);
    CHECK(logic_next_deadline(&s) == UINT64_MAX);
}

static void test_threshold_is_inclusive(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, -cfg.min_take_grams, &a);
    CHECK(logic_next_deadline(&s) == T0 + W);
}

static void test_extreme_delta_is_clamped(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, INT32_MIN, &a);
    logic_deposit(&s, T0 + 1, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID && a.v[0].grams == INT32_MAX);
}

static void test_full_take_table_yields_unknown_not_unpaid(void)
{
    logic_state s = fresh();
    logic_actions a;
    for (int i = 0; i < LOGIC_MAX_TAKES; i++)
        logic_weight_delta(&s, T0 + (uint64_t)i, G, &a);
    logic_weight_delta(&s, T0 + LOGIC_MAX_TAKES, G, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_full_deposit_table_evicts_oldest_as_donation(void)
{
    logic_state s = fresh();
    logic_actions a;
    for (int i = 0; i < LOGIC_MAX_DEPOSITS; i++)
        logic_deposit(&s, T0 + (uint64_t)i, &a);
    logic_deposit(&s, T0 + LOGIC_MAX_DEPOSITS, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_DONATION);
}

static void test_tick_drains_everything_within_action_bound(void)
{
    logic_state s = fresh();
    logic_actions a;
    uint64_t later = T0 + 100 * W + 100 * P;
    for (int i = 0; i < LOGIC_MAX_TAKES; i++)
        logic_weight_delta(&s, T0 + (uint64_t)i, G, &a);
    logic_tick(&s, later, &a);
    CHECK(a.n == LOGIC_MAX_TAKES);
    for (int i = 0; i < LOGIC_MAX_DEPOSITS; i++)
        logic_deposit(&s, later + (uint64_t)i, &a);
    logic_tick(&s, later + 100 * W + 100 * P, &a);
    CHECK(a.n == LOGIC_MAX_DEPOSITS);
}

static void test_decision_seq_increases(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, T0, G, &a);
    logic_weight_delta(&s, T0 + 1, G, &a);
    logic_tick(&s, T0 + 10 * W, &a);
    CHECK(a.n == 2 && a.v[1].seq == a.v[0].seq + 1);
}

int main(void)
{
    cfg = logic_default_config();

    test_default_config_is_valid();
    test_init_rejects_bad_config();
    test_take_then_deposit_is_paid();
    test_pay_first_is_paid();
    test_deposit_stamped_before_take_arrives_late();
    test_unmatched_take_is_unpaid_at_deadline();
    test_window_boundary_is_half_open();
    test_lone_deposit_becomes_donation();
    test_deposit_outside_pre_window_does_not_match();
    test_one_deposit_settles_one_take();
    test_fault_during_window_is_unknown();
    test_fault_active_at_take_is_unknown();
    test_cleared_fault_before_take_is_unpaid();
    test_fault_does_not_block_a_matching_deposit();
    test_small_and_positive_deltas_ignored();
    test_threshold_is_inclusive();
    test_extreme_delta_is_clamped();
    test_full_take_table_yields_unknown_not_unpaid();
    test_full_deposit_table_evicts_oldest_as_donation();
    test_tick_drains_everything_within_action_bound();
    test_decision_seq_increases();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logic tests passed");
    return 0;
}
