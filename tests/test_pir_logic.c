/* pir_logic against scripted PIR edges: no hardware needed. */
#include <stddef.h>

#include "check.h"
#include "../src/sensors/pir_logic.h"

static const struct pir_config cfg = {
	.debounce_ns = MS(50),
	.stuck_ns = MS(30000),
};

struct step {
	int64_t ms;
	bool active;
};

struct tally {
	int deposits;
	int stuck;
};

static void count(struct tally *c, enum pir_result r)
{
	if (r == PIR_DEPOSIT)
		c->deposits++;
	else if (r == PIR_STUCK)
		c->stuck++;
}

/* Replays the steps inside [from_ms, to_ms], ticking every 1 ms like a poll loop. */
static void replay(struct pir_state *s, struct tally *c, const struct step *steps,
		   size_t n, int64_t from_ms, int64_t to_ms)
{
	size_t i = 0;

	while (i < n && steps[i].ms < from_ms)
		i++;
	for (int64_t t = from_ms; t <= to_ms; t++) {
		for (; i < n && steps[i].ms == t; i++)
			count(c, pir_edge(s, steps[i].active, MS(t)));
		count(c, pir_tick(s, MS(t)));
	}
}

#define N(a) (sizeof(a) / sizeof((a)[0]))

/* Row 7: one deposit fires several edges. */
static void test_bounce_burst_is_one_deposit(void)
{
	static const struct step steps[] = {
		{ 1000, true }, { 1002, false }, { 1004, true },
		{ 1006, false }, { 1008, true }, { 3500, false },
	};
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 1100);
	CHECK(c.deposits == 1);
	CHECK(s.change_edges == 5);
	CHECK(s.level_ns == MS(1000));
	replay(&s, &c, steps, N(steps), 1101, 5000);
	CHECK(c.deposits == 1);
	CHECK(c.stuck == 0);
	CHECK(s.edges == 6);
	CHECK(!s.level);
}

static void test_short_spike_is_ignored(void)
{
	static const struct step steps[] = {
		{ 1000, true }, { 1010, false },
		{ 2000, true }, { 4500, false },
	};
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 1500);
	CHECK(c.deposits == 0);
	CHECK(!s.level);
	/* The spike must not leak into the next deposit's timing. */
	replay(&s, &c, steps, N(steps), 1501, 2100);
	CHECK(c.deposits == 1);
	CHECK(s.level_ns == MS(2000));
	CHECK(s.change_edges == 1);
	replay(&s, &c, steps, N(steps), 2101, 6000);
	CHECK(c.deposits == 1);
}

static void test_deposit_reported_after_debounce(void)
{
	static const struct step steps[] = { { 1000, true } };
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 1049);
	CHECK(c.deposits == 0);
	replay(&s, &c, steps, N(steps), 1050, 1050);
	CHECK(c.deposits == 1);
}

static void test_two_deposits(void)
{
	static const struct step steps[] = {
		{ 1000, true }, { 3500, false },
		{ 5000, true }, { 7500, false },
	};
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 9000);
	CHECK(c.deposits == 2);
	CHECK(s.deposits == 2);
}

/* libgpiod v1 can report the same direction twice during fast bounce. */
static void test_repeated_direction_is_one_deposit(void)
{
	static const struct step steps[] = {
		{ 1000, true }, { 1003, true }, { 3000, false },
	};
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 4000);
	CHECK(c.deposits == 1);
}

static void test_dip_during_hold_is_not_a_new_deposit(void)
{
	static const struct step steps[] = {
		{ 1000, true }, { 2000, false }, { 2010, true }, { 4000, false },
	};
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 5000);
	CHECK(c.deposits == 1);
}

/* Row 5: a line held active is a fault, reported once. */
static void test_stuck_line_faults_once(void)
{
	static const struct step steps[] = { { 1000, true } };
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 30999);
	CHECK(c.stuck == 0);
	replay(&s, &c, steps, N(steps), 31000, 31000);
	CHECK(c.stuck == 1);
	replay(&s, &c, steps, N(steps), 31001, 60000);
	CHECK(c.stuck == 1);
	CHECK(c.deposits == 1);
}

/* Restart while the line is held (or an unplugged, pulled-up PIR): fault, no deposit. */
static void test_active_at_start_faults_without_deposit(void)
{
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, true, 0);
	replay(&s, &c, NULL, 0, 0, 29999);
	CHECK(c.stuck == 0);
	replay(&s, &c, NULL, 0, 30000, 30000);
	CHECK(c.stuck == 1);
	CHECK(c.deposits == 0);
}

/* A drop that is still settling must not be reported as stuck. */
static void test_pending_drop_is_not_stuck(void)
{
	static const struct step steps[] = { { 1000, true }, { 30990, false } };
	struct pir_state s;
	struct tally c = { 0, 0 };

	pir_init(&s, &cfg, false, 0);
	replay(&s, &c, steps, N(steps), 0, 32000);
	CHECK(c.stuck == 0);
	CHECK(c.deposits == 1);
	CHECK(!s.level);
}

/* Idle must mean "no deadline", so pird sleeps until an edge (eval #4). */
static void test_deadlines(void)
{
	struct pir_state s;

	pir_init(&s, &cfg, false, 0);
	CHECK(pir_deadline(&s) == -1);
	CHECK(pir_edge(&s, true, MS(1000)) == PIR_NONE);
	CHECK(pir_deadline(&s) == MS(1050));
	CHECK(pir_tick(&s, MS(1050)) == PIR_DEPOSIT);
	CHECK(pir_deadline(&s) == MS(31000));
	CHECK(pir_edge(&s, false, MS(2000)) == PIR_NONE);
	CHECK(pir_deadline(&s) == MS(2050));
	CHECK(pir_tick(&s, MS(2050)) == PIR_NONE);
	CHECK(pir_deadline(&s) == -1);
}

/* If the tick is late, the next edge still settles the pending change first. */
static void test_late_tick_still_counts_deposit(void)
{
	struct pir_state s;

	pir_init(&s, &cfg, false, 0);
	CHECK(pir_edge(&s, true, MS(1000)) == PIR_NONE);
	CHECK(pir_edge(&s, false, MS(3000)) == PIR_DEPOSIT);
	CHECK(pir_tick(&s, MS(3050)) == PIR_NONE);
	CHECK(!s.level);
	CHECK(s.deposits == 1);
}

/* ---- calibration ---- */

static const struct pir_cal_measure good_cal = {
	.quiet_triggers = 0, .quiet_stuck = false, .drops = 4,
	.hold_min_ns = MS(2100), .hold_max_ns = MS(2600),
};

static void test_calibration_sets_stuck_from_hold(void)
{
	struct pir_calibration cal;
	struct pir_cal_measure m = good_cal;

	/* 2 x 2600 + 10000 = 15200 ms is under the 30 s default: keep the default. */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) == NULL);
	CHECK(cal.stuck_ms == 30000);
	CHECK(cal.hold_min_ms == 2100 && cal.hold_max_ms == 2600);
	CHECK(cal.drops == 4);
	CHECK(pir_cal_check(&cal) == NULL);

	/* A PIR with a long hold gets a stuck limit well past it. */
	m.hold_max_ns = MS(15000);
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) == NULL);
	CHECK(cal.stuck_ms == 40000);
	CHECK(cal.stuck_ms > cal.hold_max_ms);
}

static void test_calibration_rejects_a_bad_pir(void)
{
	struct pir_calibration cal;
	struct pir_cal_measure m;

	m = good_cal;
	m.quiet_triggers = 1; /* fires with nobody there */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
	m = good_cal;
	m.quiet_stuck = true;
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
	m = good_cal;
	m.drops = 2; /* not enough drops */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
	m = good_cal;
	m.hold_min_ns = MS(80); /* barely past the 50 ms debounce */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
	m.hold_min_ns = MS(100); /* twice the debounce is enough */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) == NULL);
	m = good_cal;
	m.hold_max_ns = MS(PIR_CAL_MAX_HOLD_MS + 1); /* close deposits would merge */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
	m = good_cal;
	m.hold_min_ns = MS(3000); /* min above max */
	CHECK(pir_cal_compute(&m, MS(50), 30000, &cal) != NULL);
}

static void test_calibration_file_check(void)
{
	struct pir_calibration cal = { .stuck_ms = 30000, .hold_min_ms = 2000,
				       .hold_max_ms = 2500, .drops = 3 };

	CHECK(pir_cal_check(&cal) == NULL);
	cal.stuck_ms = 2500; /* would fault during a normal hold */
	CHECK(pir_cal_check(&cal) != NULL);
	cal.stuck_ms = PIR_CAL_STUCK_MAX_MS + 1;
	CHECK(pir_cal_check(&cal) != NULL);
	cal.stuck_ms = 30000;
	cal.hold_min_ms = 0;
	CHECK(pir_cal_check(&cal) != NULL);
	cal.hold_min_ms = 2000;
	cal.drops = 0;
	CHECK(pir_cal_check(&cal) != NULL);
}

/* The calibrated stuck limit is what pir_logic then enforces. */
static void test_calibrated_stuck_limit_is_used(void)
{
	struct pir_config c = cfg;
	struct pir_state s;

	c.stuck_ns = MS(40000);
	pir_init(&s, &c, false, 0);
	CHECK(pir_edge(&s, true, MS(1000)) == PIR_NONE);
	CHECK(pir_tick(&s, MS(1050)) == PIR_DEPOSIT);
	CHECK(pir_tick(&s, MS(31050)) == PIR_NONE); /* past the 30 s default, still fine */
	CHECK(pir_tick(&s, MS(41000)) == PIR_STUCK);
}

int main(void)
{
	RUN(test_bounce_burst_is_one_deposit);
	RUN(test_short_spike_is_ignored);
	RUN(test_deposit_reported_after_debounce);
	RUN(test_two_deposits);
	RUN(test_repeated_direction_is_one_deposit);
	RUN(test_dip_during_hold_is_not_a_new_deposit);
	RUN(test_stuck_line_faults_once);
	RUN(test_active_at_start_faults_without_deposit);
	RUN(test_pending_drop_is_not_stuck);
	RUN(test_deadlines);
	RUN(test_late_tick_still_counts_deposit);
	RUN(test_calibration_sets_stuck_from_hold);
	RUN(test_calibration_rejects_a_bad_pir);
	RUN(test_calibration_file_check);
	RUN(test_calibrated_stuck_limit_is_used);
	if (check_failures) {
		fprintf(stderr, "pir_logic: %d check(s) failed\n", check_failures);
		return 1;
	}
	printf("pir_logic: all tests passed\n");
	return 0;
}
