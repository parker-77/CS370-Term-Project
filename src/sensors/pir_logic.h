/*
 * PIR debounce and stuck-line detection. No GPIO here: the caller feeds
 * edges and clock ticks, so tests can drive it with scripted input.
 *
 * A level change is accepted only after the line has held the new level
 * for debounce_ns. That merges a bounce burst into one change and drops
 * spikes shorter than the window.
 */
#ifndef PIR_LOGIC_H
#define PIR_LOGIC_H

#include <stdbool.h>
#include <stdint.h>

struct pir_config {
	int64_t debounce_ns;
	int64_t stuck_ns; /* active this long -> fault; above the PIR hold time */
};

enum pir_result {
	PIR_NONE,
	PIR_DEPOSIT, /* line became active: one deposit */
	PIR_STUCK,   /* active for stuck_ns; reported once per activation */
};

struct pir_state {
	struct pir_config cfg;
	bool raw;              /* level implied by the latest edge */
	int64_t raw_ns;        /* time of the latest edge */
	bool level;            /* debounced level */
	int64_t level_ns;      /* when the debounced level began */
	uint32_t run_edges;    /* edges not yet settled by the debounce */
	int64_t run_first_ns;  /* first of those edges */
	uint32_t change_edges; /* edges merged into the last accepted change */
	bool stuck_reported;
	uint64_t edges;        /* every edge seen */
	uint32_t deposits;
};

void pir_init(struct pir_state *s, const struct pir_config *cfg, bool active,
	      int64_t now_ns);
enum pir_result pir_edge(struct pir_state *s, bool active, int64_t t_ns);
enum pir_result pir_tick(struct pir_state *s, int64_t now_ns);
/* Next time pir_tick() has work to do, or -1 if only an edge can change anything. */
int64_t pir_deadline(const struct pir_state *s);

/*
 * Calibration (pird --calibrate): a quiet watch with nobody at the slot, then
 * a few test drops. It checks the PIR is usable as wired and adjusted, and
 * sets the stuck-line limit from the PIR's measured hold time.
 */

/* What pird --calibrate saw. */
struct pir_cal_measure {
	uint32_t quiet_triggers; /* activations during the quiet watch */
	bool quiet_stuck;        /* active through the end of the quiet watch */
	uint32_t drops;          /* completed activations during the test drops */
	int64_t hold_min_ns;     /* shortest and longest of those, debounced */
	int64_t hold_max_ns;
};

/* Contents of pir_calibration.bin. */
struct pir_calibration {
	int32_t stuck_ms;    /* active this long -> fault */
	int32_t hold_min_ms; /* measured, for the record */
	int32_t hold_max_ms;
	uint32_t drops;
};

#define PIR_CAL_MIN_DROPS   3
/* A hold time longer than this makes back-to-back deposits merge into one. */
#define PIR_CAL_MAX_HOLD_MS 20000
/* Margin on top of twice the longest hold before a line counts as stuck. */
#define PIR_CAL_STUCK_PAD_MS 10000
#define PIR_CAL_STUCK_MAX_MS 600000

/*
 * Fills cal from a measurement. stuck_ms is twice the longest hold plus a
 * margin, never below default_stuck_ms. NULL on success, else why not.
 */
const char *pir_cal_compute(const struct pir_cal_measure *m, int64_t debounce_ns,
			    int32_t default_stuck_ms, struct pir_calibration *cal);
/* NULL if cal is usable, else why not. */
const char *pir_cal_check(const struct pir_calibration *cal);

#endif
