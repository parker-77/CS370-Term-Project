#include "scale_logic.h"

#include <math.h>
#include <string.h>

#define NS_PER_MS  INT64_C(1000000)
#define NS_PER_MIN INT64_C(60000000000)

static int32_t abs32(int32_t v)
{
	return v < 0 ? -v : v;
}

static uint32_t ms_between(int64_t from_ns, int64_t to_ns)
{
	int64_t ms = (to_ns - from_ns) / NS_PER_MS;

	if (ms < 0)
		return 0;
	return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

int32_t scale_counts_to_grams(const struct scale_config *cfg, int32_t raw)
{
	double g = ((double)raw - (double)cfg->tare_counts) * cfg->grams_per_count;

	if (g > SCALE_GRAMS_LIMIT)
		return SCALE_GRAMS_LIMIT;
	if (g < -SCALE_GRAMS_LIMIT)
		return -SCALE_GRAMS_LIMIT;
	return (int32_t)(g < 0 ? g - 0.5 : g + 0.5);
}

void scale_init(struct scale_state *s, const struct scale_config *cfg,
		int64_t now_ns)
{
	memset(s, 0, sizeof(*s));
	s->cfg = *cfg;
	s->last_sample_ns = now_ns;
}

void scale_restore(struct scale_state *s, int32_t saved_g)
{
	if (saved_g > SCALE_GRAMS_LIMIT)
		saved_g = SCALE_GRAMS_LIMIT;
	if (saved_g < -SCALE_GRAMS_LIMIT)
		saved_g = -SCALE_GRAMS_LIMIT;
	s->have_saved = true;
	s->saved_g = saved_g;
}

static int32_t median(const struct scale_state *s)
{
	int32_t v[SCALE_MEDIAN_LEN] = { 0 };

	for (unsigned int i = 0; i < s->n_window; i++) {
		int32_t x = s->window[i];
		unsigned int j = i;

		for (; j > 0 && v[j - 1] > x; j--)
			v[j] = v[j - 1];
		v[j] = x;
	}
	return v[s->n_window / 2];
}

struct scale_out scale_sample(struct scale_state *s, int32_t raw, int64_t t_ns)
{
	struct scale_out out = { .ev = SCALE_NONE };
	int32_t f, diff;

	s->last_sample_ns = t_ns;
	s->fault_reported = false;
	s->window[s->next] = scale_counts_to_grams(&s->cfg, raw);
	s->next = (s->next + 1) % SCALE_MEDIAN_LEN;
	if (s->n_window < SCALE_MEDIAN_LEN)
		s->n_window++;
	f = median(s);
	s->filtered_g = f;

	/* A reading outside the band starts a new steady run. */
	if (!s->in_run || f - s->run_min > s->cfg.steady_band_g ||
	    s->run_max - f > s->cfg.steady_band_g) {
		s->in_run = true;
		s->run_start_ns = t_ns;
		s->run_min = f;
		s->run_max = f;
	} else if (f < s->run_min) {
		s->run_min = f;
	} else if (f > s->run_max) {
		s->run_max = f;
	}

	if (s->have_baseline) {
		int32_t d = f - s->baseline_g;

		if (abs32(d) >= s->cfg.min_delta_g) {
			if (!s->away) {
				s->away = true;
				s->away_ns = t_ns;
				s->away_peak_g = d;
			} else if (abs32(d) > abs32(s->away_peak_g)) {
				s->away_peak_g = d;
			}
		}
	}

	if (t_ns - s->run_start_ns < s->cfg.steady_ns)
		return out;

	if (!s->have_baseline) {
		s->have_baseline = true;
		s->baseline_g = f;
		s->baseline_ns = t_ns;
		out.ev = SCALE_BASELINE;
		out.value = f;
		/* Failure rows 1 and 20: what changed while we weren't watching. */
		if (s->have_saved) {
			int32_t d = f - s->saved_g;

			out.restored = true;
			out.offline_g = abs32(d) >= s->cfg.min_delta_g ? d : 0;
		}
		return out;
	}

	diff = f - s->baseline_g;
	if (abs32(diff) >= s->cfg.min_delta_g) {
		out.ev = SCALE_DELTA;
		out.value = diff;
		s->baseline_g = f;
		s->baseline_ns = t_ns;
		s->away = false;
	} else if (s->away) {
		/* Left the baseline, came back before holding steady elsewhere. */
		out.ev = SCALE_TRANSIENT;
		out.value = s->away_peak_g;
		out.aux = ms_between(s->away_ns, s->run_start_ns);
		s->away = false;
	} else if (abs32(diff) >= s->cfg.drift_min_g &&
		   t_ns - s->baseline_ns >= s->cfg.drift_idle_ns) {
		out.ev = SCALE_DRIFT;
		out.value = diff;
		out.aux = (uint32_t)((t_ns - s->baseline_ns) / NS_PER_MIN);
		s->baseline_g = f;
		s->baseline_ns = t_ns;
	}
	return out;
}

struct scale_out scale_tick(struct scale_state *s, int64_t now_ns)
{
	struct scale_out out = { .ev = SCALE_NONE };

	if (!s->fault_reported &&
	    now_ns - s->last_sample_ns >= s->cfg.no_data_ns) {
		s->fault_reported = true;
		out.ev = SCALE_NO_DATA;
		out.aux = ms_between(s->last_sample_ns, now_ns);
	}
	return out;
}

int64_t scale_deadline(const struct scale_state *s)
{
	return s->fault_reported ? -1 : s->last_sample_ns + s->cfg.no_data_ns;
}

void scale_avg_add(struct scale_avg *a, int32_t raw)
{
	if (a->n == 0 || raw < a->min)
		a->min = raw;
	if (a->n == 0 || raw > a->max)
		a->max = raw;
	a->sum += raw;
	a->n++;
}

int32_t scale_avg_mean(const struct scale_avg *a)
{
	return a->n ? (int32_t)(a->sum / (int64_t)a->n) : 0;
}

const char *scale_cal_check(const struct scale_calibration *cal)
{
	double gpc = cal->grams_per_count < 0 ? -cal->grams_per_count
					      : cal->grams_per_count;

	if (!isfinite(cal->grams_per_count) || gpc < 1e-5 || gpc > 1.0)
		return "grams per count out of range";
	if (cal->tare_counts < -0x800000 || cal->tare_counts > 0x7FFFFF)
		return "tare outside the HX711's 24-bit range";
	if (cal->bouquet_g < SCALE_BOUQUET_MIN_G || cal->bouquet_g > SCALE_BOUQUET_MAX_G)
		return "bouquet weight out of range";
	return NULL;
}

const char *scale_cal_compute(int32_t empty_counts, int32_t loaded_counts,
			      int32_t reference_g, int32_t bouquet_g,
			      struct scale_calibration *cal)
{
	int64_t span = (int64_t)loaded_counts - empty_counts;

	if (reference_g <= 0)
		return "reference mass must be positive";
	if (span > -SCALE_CAL_MIN_COUNTS && span < SCALE_CAL_MIN_COUNTS)
		return "the reference mass barely moved the reading: check the wiring or use a heavier mass";
	memset(cal, 0, sizeof(*cal));
	cal->tare_counts = empty_counts;
	cal->bouquet_g = bouquet_g;
	cal->grams_per_count = (double)reference_g / (double)span;
	return scale_cal_check(cal);
}

const char *scale_cal_retare(const struct scale_calibration *old, int32_t empty_counts,
			     bool force, struct scale_calibration *cal, int32_t *shift_g)
{
	const struct scale_config conv = {
		.tare_counts = old->tare_counts,
		.grams_per_count = old->grams_per_count,
	};
	const char *why = scale_cal_check(old);
	int32_t shift;

	*shift_g = 0;
	if (why)
		return why;
	shift = scale_counts_to_grams(&conv, empty_counts);
	*shift_g = shift;
	if (!force && (shift >= old->bouquet_g / 2 || shift <= -(old->bouquet_g / 2)))
		return "the shelf is too far from its old zero to be empty: "
		       "clear it and tare again, or recalibrate";
	*cal = *old;
	cal->tare_counts = empty_counts;
	return scale_cal_check(cal);
}
