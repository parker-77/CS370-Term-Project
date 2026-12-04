/*
 * Turns raw HX711 counts into weight events. No GPIO here: the caller
 * feeds samples and clock ticks, so tests can drive it with scripted input.
 *
 * Samples pass through a median-of-5 filter. A change is reported only
 * once the filtered weight has stayed within steady_band_g for steady_ns;
 * an excursion that comes back before then is reported as a transient.
 */
#ifndef SCALE_LOGIC_H
#define SCALE_LOGIC_H

#include <stdbool.h>
#include <stdint.h>

#define SCALE_MEDIAN_LEN 5
/* Readings are clamped here so the difference of two stays inside int32. */
#define SCALE_GRAMS_LIMIT 1000000000

struct scale_config {
	int32_t tare_counts;    /* raw reading with an empty shelf */
	double grams_per_count;
	int32_t steady_band_g;  /* max spread of a steady reading */
	int64_t steady_ns;      /* how long a level must hold to count */
	int32_t min_delta_g;    /* smallest change reported as a take or restock */
	int32_t drift_min_g;    /* smallest idle offset worth re-zeroing */
	int64_t drift_idle_ns;  /* idle time before a small offset counts as drift */
	int64_t no_data_ns;     /* no valid sample this long -> fault */
};

enum scale_event {
	SCALE_NONE,
	SCALE_BASELINE,  /* first steady weight: value = grams */
	SCALE_DELTA,     /* value = grams changed (negative = taken) */
	SCALE_TRANSIENT, /* value = peak grams away, aux = ms away */
	SCALE_DRIFT,     /* value = grams absorbed, aux = idle minutes */
	SCALE_NO_DATA,   /* fault: aux = ms since the last valid sample */
};

struct scale_out {
	enum scale_event ev;
	int32_t value;
	uint32_t aux;
	/* SCALE_BASELINE only: a saved baseline was restored with scale_restore() */
	bool restored;
	/* ...and the weight changed by this much since (0 if under min_delta_g) */
	int32_t offline_g;
};

struct scale_state {
	struct scale_config cfg;
	int32_t window[SCALE_MEDIAN_LEN]; /* latest readings, grams */
	unsigned int n_window;
	unsigned int next;
	int32_t filtered_g;

	bool in_run;           /* current run of readings inside the band */
	int64_t run_start_ns;
	int32_t run_min;
	int32_t run_max;

	bool have_baseline;
	int32_t baseline_g;
	int64_t baseline_ns;   /* when the baseline last changed */

	bool away;             /* filtered weight left the baseline by >= min_delta */
	int64_t away_ns;
	int32_t away_peak_g;

	bool have_saved;       /* baseline from before a restart */
	int32_t saved_g;

	int64_t last_sample_ns;
	bool fault_reported;
};

/* Contents of calibration.bin. */
struct scale_calibration {
	int32_t tare_counts;    /* raw reading with an empty shelf */
	int32_t bouquet_g;      /* one typical bouquet */
	double grams_per_count; /* negative if the load cell is wired reversed */
};

/* Running statistics of raw readings, for calibration. */
struct scale_avg {
	int64_t sum;
	int32_t min;
	int32_t max;
	uint32_t n;
};

/* The reference mass must move the reading at least this much. */
#define SCALE_CAL_MIN_COUNTS 1000
#define SCALE_BOUQUET_MIN_G  50
#define SCALE_BOUQUET_MAX_G  20000

void scale_init(struct scale_state *s, const struct scale_config *cfg,
		int64_t now_ns);
/* Before the first sample: the baseline saved before a restart. */
void scale_restore(struct scale_state *s, int32_t saved_g);
struct scale_out scale_sample(struct scale_state *s, int32_t raw, int64_t t_ns);
struct scale_out scale_tick(struct scale_state *s, int64_t now_ns);
/* Next time scale_tick() has work to do, or -1. */
int64_t scale_deadline(const struct scale_state *s);
int32_t scale_counts_to_grams(const struct scale_config *cfg, int32_t raw);

void scale_avg_add(struct scale_avg *a, int32_t raw);
int32_t scale_avg_mean(const struct scale_avg *a);
/* Fills cal from an empty and a loaded reading. NULL on success, else why not. */
const char *scale_cal_compute(int32_t empty_counts, int32_t loaded_counts,
			      int32_t reference_g, int32_t bouquet_g,
			      struct scale_calibration *cal);
/* NULL if cal is usable, else why not. */
const char *scale_cal_check(const struct scale_calibration *cal);
/*
 * Tare: a new empty-shelf reading replaces the zero; the gain and the bouquet
 * weight are kept. *shift_g is how far the empty shelf sits from the old zero.
 * A shift of half a bouquet or more is not drift but something left on the
 * shelf, so it is refused unless force. NULL on success, else why not.
 */
const char *scale_cal_retare(const struct scale_calibration *old, int32_t empty_counts,
			     bool force, struct scale_calibration *cal, int32_t *shift_g);

#endif
