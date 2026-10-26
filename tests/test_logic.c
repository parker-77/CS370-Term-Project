#include <stdint.h>
#include <stdio.h>

#include "../src/logic/logic.h"

#define SEC 1000000000ULL

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static const logic_config CFG = {
    .window_ns = 90 * SEC,
    .pre_window_ns = 30 * SEC,
    .min_take_grams = 100,
};

static logic_state fresh(void)
{
    logic_state s;
    CHECK(logic_init(&s, &CFG) == 0);
    return s;
}

static void test_init_rejects_bad_config(void)
{
    logic_state s;
    logic_config bad = CFG;
    bad.window_ns = 0;
    CHECK(logic_init(&s, &bad) == -1);
    bad = CFG;
    bad.min_take_grams = 0;
    CHECK(logic_init(&s, &bad) == -1);
}

static void test_take_then_deposit_is_paid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    CHECK(a.n == 0);
    logic_deposit(&s, 147 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID && a.v[0].grams == 450);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 0);
}

static void test_pay_first_is_paid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, 100 * SEC, &a);
    CHECK(a.n == 0);
    logic_weight_delta(&s, 120 * SEC, -450, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 0);
}

static void test_deposit_stamped_before_take_arrives_late(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_deposit(&s, 99 * SEC, &a); /* stamped earlier, arrived later */
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
}

static void test_unmatched_take_is_unpaid_at_deadline(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    CHECK(logic_next_deadline(&s) == 190 * SEC);
    logic_tick(&s, 190 * SEC - 1, &a);
    CHECK(a.n == 0);
    logic_tick(&s, 190 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID && a.v[0].grams == 450);
    CHECK(logic_next_deadline(&s) == UINT64_MAX);
}

static void test_window_boundary_is_half_open(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_deposit(&s, 190 * SEC, &a); /* exactly at deadline: too late */
    CHECK(a.n == 0);
    logic_tick(&s, 190 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_lone_deposit_becomes_donation(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, 100 * SEC, &a);
    CHECK(logic_next_deadline(&s) == 130 * SEC + 1);
    logic_tick(&s, 130 * SEC, &a);
    CHECK(a.n == 0);
    logic_tick(&s, 130 * SEC + 1, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_DONATION);
}

static void test_deposit_outside_pre_window_does_not_match(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_deposit(&s, 100 * SEC, &a);
    logic_weight_delta(&s, 131 * SEC, -450, &a); /* 31 s later, pre is 30 s */
    CHECK(a.n == 0);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 2);
}

static void test_one_deposit_settles_one_take(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_weight_delta(&s, 105 * SEC, -450, &a);
    logic_deposit(&s, 110 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_fault_during_window_is_unknown(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_sensor_fault(&s, LOGIC_SRC_BEAM);
    logic_sensor_ok(&s, LOGIC_SRC_BEAM);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_fault_active_at_take_is_unknown(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_sensor_fault(&s, LOGIC_SRC_BEAM);
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_cleared_fault_before_take_is_unpaid(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_sensor_fault(&s, LOGIC_SRC_SCALE);
    logic_sensor_ok(&s, LOGIC_SRC_SCALE);
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNPAID);
}

static void test_fault_does_not_block_a_matching_deposit(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_sensor_fault(&s, LOGIC_SRC_SCALE);
    logic_deposit(&s, 120 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID);
}

static void test_small_and_positive_deltas_ignored(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -99, &a);
    logic_weight_delta(&s, 101 * SEC, 450, &a);
    CHECK(a.n == 0);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 0);
    CHECK(logic_next_deadline(&s) == UINT64_MAX);
}

static void test_extreme_delta_is_clamped(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, INT32_MIN, &a);
    logic_deposit(&s, 101 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_PAID && a.v[0].grams == INT32_MAX);
}

static void test_full_take_table_yields_unknown_not_unpaid(void)
{
    logic_state s = fresh();
    logic_actions a;
    for (int i = 0; i < LOGIC_MAX_TAKES; i++)
        logic_weight_delta(&s, (100 + (uint64_t)i) * SEC, -450, &a);
    logic_weight_delta(&s, 200 * SEC, -450, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_UNKNOWN);
}

static void test_full_deposit_table_evicts_oldest_as_donation(void)
{
    logic_state s = fresh();
    logic_actions a;
    for (int i = 0; i < LOGIC_MAX_DEPOSITS; i++)
        logic_deposit(&s, (100 + (uint64_t)i) * SEC, &a);
    logic_deposit(&s, 110 * SEC, &a);
    CHECK(a.n == 1 && a.v[0].kind == LOGIC_DONATION);
}

static void test_tick_drains_everything_within_action_bound(void)
{
    logic_state s = fresh();
    logic_actions a;
    for (int i = 0; i < LOGIC_MAX_TAKES; i++)
        logic_weight_delta(&s, (100 + (uint64_t)i) * SEC, -450, &a);
    logic_tick(&s, 100000 * SEC, &a);
    CHECK(a.n == LOGIC_MAX_TAKES);
    for (int i = 0; i < LOGIC_MAX_DEPOSITS; i++)
        logic_deposit(&s, (200000 + (uint64_t)i) * SEC, &a);
    logic_tick(&s, 300000 * SEC, &a);
    CHECK(a.n == LOGIC_MAX_DEPOSITS);
}

static void test_decision_seq_increases(void)
{
    logic_state s = fresh();
    logic_actions a;
    logic_weight_delta(&s, 100 * SEC, -450, &a);
    logic_weight_delta(&s, 101 * SEC, -450, &a);
    logic_tick(&s, 1000 * SEC, &a);
    CHECK(a.n == 2 && a.v[1].seq == a.v[0].seq + 1);
}

int main(void)
{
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
