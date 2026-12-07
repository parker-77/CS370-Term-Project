/* scale_logic against scripted HX711 readings: no hardware needed. */
#include "check.h"
#include "../src/sensors/scale_logic.h"

#define TARE         100000
#define COUNTS_PER_G 100

static const struct scale_config cfg = {
	.tare_counts = TARE,
	.grams_per_count = 1.0 / COUNTS_PER_G,
	.steady_band_g = 20,
	.steady_ns = MS(2000),
	.min_delta_g = 150,
	.drift_min_g = 5,
	.drift_idle_ns = MS(30 * 60 * 1000),
	.no_data_ns = MS(1500),
};

#define MAX_EVENTS 64

struct trace {
	int n;
	struct scale_out ev[MAX_EVENTS];
	int64_t t_ms[MAX_EVENTS];
	int count[SCALE_NO_DATA + 1];
};

static void record(struct trace *tr, struct scale_out o, int64_t t_ms)
{
	if (o.ev == SCALE_NONE)
		return;
	tr->count[o.ev]++;
	if (tr->n < MAX_EVENTS) {
		tr->ev[tr->n] = o;
		tr->t_ms[tr->n] = t_ms;
		tr->n++;
	}
}

/*
 * One sample every 100 ms (HX711 at 10 Hz) over [from_ms, to_ms), with a
 * fixed jitter pattern of up to +-noise_g.
 */
static void feed(struct scale_state *s, struct trace *tr, int32_t grams,
		 int32_t noise_g, int64_t from_ms, int64_t to_ms)
{
	static const int32_t pattern[] = { 0, 4, -7, 10, -3, 7, -10 };

	for (int64_t t = from_ms; t < to_ms; t += 100) {
		int32_t g = grams + pattern[(t / 100) % 7] * noise_g / 10;

		record(tr, scale_sample(s, TARE + g * COUNTS_PER_G, MS(t)), t);
		record(tr, scale_tick(s, MS(t)), t);
	}
}

static const struct scale_out *find(const struct trace *tr, enum scale_event ev)
{
	for (int i = 0; i < tr->n; i++)
		if (tr->ev[i].ev == ev)
			return &tr->ev[i];
	return NULL;
}

static void start(struct scale_state *s, struct trace *tr)
{
	*tr = (struct trace){ 0 };
	scale_init(s, &cfg, 0);
	feed(s, tr, 5000, 0, 0, 3000);
}

static void test_baseline_reported_once(void)
{
	struct scale_state s;
	struct trace tr;

	start(&s, &tr);
	feed(&s, &tr, 5000, 0, 3000, 6000);
	CHECK(tr.n == 1);
	CHECK(tr.ev[0].ev == SCALE_BASELINE);
	CHECK(tr.ev[0].value == 5000);
	CHECK(tr.t_ms[0] >= 2000);
}

static void test_take_reported_after_steady(void)
{
	struct scale_state s;
	struct trace tr;
	const struct scale_out *o;

	start(&s, &tr);
	feed(&s, &tr, 4550, 0, 3000, 8000);
	CHECK(tr.count[SCALE_DELTA] == 1);
	CHECK(tr.count[SCALE_TRANSIENT] == 0);
	o = find(&tr, SCALE_DELTA);
	CHECK(o && o->value == -450);
	CHECK(tr.t_ms[tr.n - 1] >= 5000);
}

static void test_restock_reported(void)
{
	struct scale_state s;
	struct trace tr;
	const struct scale_out *o;

	start(&s, &tr);
	feed(&s, &tr, 5900, 0, 3000, 8000);
	o = find(&tr, SCALE_DELTA);
	CHECK(tr.count[SCALE_DELTA] == 1);
	CHECK(o && o->value == 900);
}

/* Row 2: a drop that comes back within the steady window is not a take. */
static void test_transient_drop_ignored(void)
{
	struct scale_state s;
	struct trace tr;
	const struct scale_out *o;

	start(&s, &tr);
	feed(&s, &tr, 4820, 0, 3000, 3800);
	feed(&s, &tr, 5000, 0, 3800, 8000);
	CHECK(tr.count[SCALE_DELTA] == 0);
	CHECK(tr.count[SCALE_TRANSIENT] == 1);
	o = find(&tr, SCALE_TRANSIENT);
	CHECK(o && o->value == -180);
	CHECK(o && o->aux >= 500 && o->aux <= 1100);
}

static void test_small_wobble_is_silent(void)
{
	struct scale_state s;
	struct trace tr;

	start(&s, &tr);
	feed(&s, &tr, 4900, 0, 3000, 4000);
	feed(&s, &tr, 5000, 0, 4000, 8000);
	CHECK(tr.n == 1); /* baseline only */
}

static void test_spikes_filtered(void)
{
	struct scale_state s;
	struct trace tr;

	start(&s, &tr);
	feed(&s, &tr, 10000, 0, 3000, 3100); /* one bad sample */
	feed(&s, &tr, 5000, 0, 3100, 5000);
	feed(&s, &tr, 0, 0, 5000, 5200);     /* two in a row */
	feed(&s, &tr, 5000, 0, 5200, 9000);
	CHECK(tr.n == 1);
}

static void test_noisy_reading_still_steady(void)
{
	struct scale_state s;
	struct trace tr = { 0 };
	const struct scale_out *o;

	scale_init(&s, &cfg, 0);
	feed(&s, &tr, 5000, 8, 0, 6000);
	o = find(&tr, SCALE_BASELINE);
	CHECK(o && o->value >= 4992 && o->value <= 5008);
	CHECK(tr.n == 1);
}

static void test_quick_takes_merge(void)
{
	struct scale_state s;
	struct trace tr;
	const struct scale_out *o;

	start(&s, &tr);
	feed(&s, &tr, 4550, 0, 3000, 3800);
	feed(&s, &tr, 4100, 0, 3800, 9000);
	o = find(&tr, SCALE_DELTA);
	CHECK(tr.count[SCALE_DELTA] == 1);
	CHECK(o && o->value == -900);
}

/* Row 3: +15 g of creep over ~2 h is re-zeroed, never reported as a restock. */
static void test_slow_drift_rezeroed(void)
{
	struct scale_state s;
	struct trace tr;
	int32_t total = 0;

	start(&s, &tr);
	for (int64_t m = 0; m < 125; m++)
		feed(&s, &tr, (int32_t)(5000 + m / 8), 0,
		     3000 + m * 60000, 3000 + (m + 1) * 60000);
	for (int i = 0; i < tr.n; i++)
		if (tr.ev[i].ev == SCALE_DRIFT)
			total += tr.ev[i].value;
	CHECK(tr.count[SCALE_DELTA] == 0);
	CHECK(tr.count[SCALE_TRANSIENT] == 0);
	CHECK(tr.count[SCALE_DRIFT] == 3);
	CHECK(total == 15);
	CHECK(s.baseline_g == 5015);
}

/* Row 1: no samples for 1.5 s is a fault, reported once. */
static void test_no_data_faults_once(void)
{
	struct scale_state s;
	struct trace tr;
	struct scale_out o;

	start(&s, &tr); /* last sample at 2900 ms */
	CHECK(scale_deadline(&s) == MS(4400));
	CHECK(scale_tick(&s, MS(4399)).ev == SCALE_NONE);
	o = scale_tick(&s, MS(4400));
	CHECK(o.ev == SCALE_NO_DATA);
	CHECK(o.aux == 1500);
	CHECK(scale_tick(&s, MS(6000)).ev == SCALE_NONE);
	CHECK(scale_deadline(&s) == -1);
}

/* Rows 1 and 20: after a restart, the change while scaled was down is reported. */
static void test_restore_reports_offline_change(void)
{
	struct scale_state s;
	struct trace tr = { 0 };
	const struct scale_out *o;

	scale_init(&s, &cfg, 0);
	scale_restore(&s, 5000);
	feed(&s, &tr, 4550, 0, 0, 3000);
	o = find(&tr, SCALE_BASELINE);
	CHECK(tr.n == 1);
	CHECK(o && o->value == 4550);
	CHECK(o && o->restored);
	CHECK(o && o->offline_g == -450);
}

static void test_restore_small_change_is_none(void)
{
	struct scale_state s;
	struct trace tr = { 0 };
	const struct scale_out *o;

	scale_init(&s, &cfg, 0);
	scale_restore(&s, 5000);
	feed(&s, &tr, 5012, 0, 0, 3000);
	o = find(&tr, SCALE_BASELINE);
	CHECK(o && o->restored);
	CHECK(o && o->offline_g == 0);
}

static void test_no_restore_is_plain_baseline(void)
{
	struct scale_state s;
	struct trace tr;
	const struct scale_out *o;

	start(&s, &tr);
	o = find(&tr, SCALE_BASELINE);
	CHECK(o && !o->restored);
	CHECK(o && o->offline_g == 0);
}

static void test_calibration_compute(void)
{
	struct scale_calibration cal;

	CHECK(scale_cal_compute(84000, 504000, 1000, 450, &cal) == NULL);
	CHECK(cal.tare_counts == 84000);
	CHECK(cal.bouquet_g == 450);
	CHECK(cal.grams_per_count > 0.00238 && cal.grams_per_count < 0.00239);
	/* Reversed load-cell wiring just flips the sign. */
	CHECK(scale_cal_compute(84000, -336000, 1000, 450, &cal) == NULL);
	CHECK(cal.grams_per_count < 0);
}

static void test_calibration_rejects_bad_input(void)
{
	struct scale_calibration cal;

	CHECK(scale_cal_compute(84000, 84500, 1000, 450, &cal) != NULL); /* barely moved */
	CHECK(scale_cal_compute(84000, 504000, 0, 450, &cal) != NULL);
	CHECK(scale_cal_compute(84000, 504000, 1000, 10, &cal) != NULL); /* tiny bouquet */
	cal = (struct scale_calibration){ .tare_counts = 0, .bouquet_g = 450,
					  .grams_per_count = 0.0 };
	CHECK(scale_cal_check(&cal) != NULL);
	cal.grams_per_count = 5.0;
	CHECK(scale_cal_check(&cal) != NULL);
	cal.grams_per_count = 0.0024;
	cal.tare_counts = 0x1000000;
	CHECK(scale_cal_check(&cal) != NULL);
}

/* Tare: a new zero, the same gain; something left on the shelf is refused. */
static void test_retare(void)
{
	struct scale_calibration old, cal;
	int32_t shift;

	CHECK(scale_cal_compute(84000, 504000, 1000, 450, &old) == NULL); /* 420 counts/g */

	CHECK(scale_cal_retare(&old, 84000 + 420 * 30, false, &cal, &shift) == NULL);
	CHECK(shift == 30);
	CHECK(cal.tare_counts == 84000 + 420 * 30);
	CHECK(cal.grams_per_count == old.grams_per_count);
	CHECK(cal.bouquet_g == 450);

	/* Drift the other way is fine too. */
	CHECK(scale_cal_retare(&old, 84000 - 420 * 100, false, &cal, &shift) == NULL);
	CHECK(shift == -100);

	/* 300 g is more than half a bouquet: not drift, a bouquet left behind. */
	cal = old;
	CHECK(scale_cal_retare(&old, 84000 + 420 * 300, false, &cal, &shift) != NULL);
	CHECK(shift == 300);
	CHECK(cal.tare_counts == old.tare_counts); /* untouched on refusal */
	CHECK(scale_cal_retare(&old, 84000 - 420 * 225, false, &cal, &shift) != NULL);
	CHECK(scale_cal_retare(&old, 84000 + 420 * 224, false, &cal, &shift) == NULL);

	/* --force takes it anyway. */
	CHECK(scale_cal_retare(&old, 84000 + 420 * 300, true, &cal, &shift) == NULL);
	CHECK(cal.tare_counts == 84000 + 420 * 300);

	/* A damaged calibration is never re-tared, even forced. */
	old.grams_per_count = 0.0;
	CHECK(scale_cal_retare(&old, 84000, true, &cal, &shift) != NULL);
}

static void test_average(void)
{
	struct scale_avg a = { 0 };

	CHECK(scale_avg_mean(&a) == 0);
	scale_avg_add(&a, 100);
	scale_avg_add(&a, 110);
	scale_avg_add(&a, 90);
	CHECK(a.n == 3);
	CHECK(scale_avg_mean(&a) == 100);
	CHECK(a.min == 90 && a.max == 110);
}

static void test_counts_to_grams(void)
{
	struct scale_config big = cfg;

	CHECK(scale_counts_to_grams(&cfg, TARE - 37 * COUNTS_PER_G) == -37);
	CHECK(scale_counts_to_grams(&cfg, TARE + 50) == 1);  /* 0.5 g rounds away */
	CHECK(scale_counts_to_grams(&cfg, TARE - 50) == -1);
	big.grams_per_count = 1e6;
	CHECK(scale_counts_to_grams(&big, 8000000) == SCALE_GRAMS_LIMIT);
	CHECK(scale_counts_to_grams(&big, -8000000) == -SCALE_GRAMS_LIMIT);
}

int main(void)
{
	RUN(test_baseline_reported_once);
	RUN(test_take_reported_after_steady);
	RUN(test_restock_reported);
	RUN(test_transient_drop_ignored);
	RUN(test_small_wobble_is_silent);
	RUN(test_spikes_filtered);
	RUN(test_noisy_reading_still_steady);
	RUN(test_quick_takes_merge);
	RUN(test_slow_drift_rezeroed);
	RUN(test_no_data_faults_once);
	RUN(test_restore_reports_offline_change);
	RUN(test_restore_small_change_is_none);
	RUN(test_no_restore_is_plain_baseline);
	RUN(test_calibration_compute);
	RUN(test_calibration_rejects_bad_input);
	RUN(test_retare);
	RUN(test_average);
	RUN(test_counts_to_grams);
	if (check_failures) {
		fprintf(stderr, "scale_logic: %d check(s) failed\n", check_failures);
		return 1;
	}
	printf("scale_logic: all tests passed\n");
	return 0;
}
