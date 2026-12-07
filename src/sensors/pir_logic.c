#include "pir_logic.h"

#include <stddef.h>

void pir_init(struct pir_state *s, const struct pir_config *cfg, bool active,
	      int64_t now_ns)
{
	/* A line already active at start was triggered before we were
	 * watching (e.g. a restart mid-deposit): no deposit is counted. */
	s->cfg = *cfg;
	s->raw = active;
	s->raw_ns = now_ns;
	s->level = active;
	s->level_ns = now_ns;
	s->run_edges = 0;
	s->run_first_ns = now_ns;
	s->change_edges = 0;
	s->stuck_reported = false;
	s->edges = 0;
	s->deposits = 0;
}

/*
 * Accepts the latest raw level once it has held for the debounce window,
 * then checks for a stuck line. Runs before every edge and on every tick.
 */
static enum pir_result settle(struct pir_state *s, int64_t now_ns)
{
	if (s->run_edges > 0 && now_ns - s->raw_ns >= s->cfg.debounce_ns) {
		bool changed = s->raw != s->level;

		/* A run that ended back at the old level was a spike: drop it. */
		if (changed) {
			s->level = s->raw;
			s->level_ns = s->run_first_ns;
			s->change_edges = s->run_edges;
			s->stuck_reported = false;
		}
		s->run_edges = 0;
		if (changed && s->level) {
			s->deposits++;
			return PIR_DEPOSIT;
		}
	}
	/* Only while the raw line agrees: a pending drop may still settle. */
	if (s->level && s->raw && !s->stuck_reported &&
	    now_ns - s->level_ns >= s->cfg.stuck_ns) {
		s->stuck_reported = true;
		return PIR_STUCK;
	}
	return PIR_NONE;
}

enum pir_result pir_edge(struct pir_state *s, bool active, int64_t t_ns)
{
	/* Settle first, in case a tick was late and a change is already due. */
	enum pir_result r = settle(s, t_ns);

	if (s->run_edges == 0)
		s->run_first_ns = t_ns;
	s->run_edges++;
	s->edges++;
	s->raw = active;
	s->raw_ns = t_ns;
	return r;
}

enum pir_result pir_tick(struct pir_state *s, int64_t now_ns)
{
	return settle(s, now_ns);
}

int64_t pir_deadline(const struct pir_state *s)
{
	int64_t t = -1;

	if (s->raw != s->level)
		t = s->raw_ns + s->cfg.debounce_ns;
	if (s->level && s->raw && !s->stuck_reported) {
		int64_t stuck = s->level_ns + s->cfg.stuck_ns;

		if (t < 0 || stuck < t)
			t = stuck;
	}
	return t;
}

const char *pir_cal_compute(const struct pir_cal_measure *m, int64_t debounce_ns,
			    int32_t default_stuck_ms, struct pir_calibration *cal)
{
	int64_t hold_min_ms = m->hold_min_ns / 1000000, hold_max_ms = m->hold_max_ns / 1000000;
	int64_t stuck_ms;

	if (m->quiet_stuck)
		return "the PIR stayed active with nobody at the slot: check its wiring "
		       "and that nothing moves inside the box";
	if (m->quiet_triggers > 0)
		return "the PIR fired with nobody at the slot: turn its sensitivity down "
		       "or shield it from the opening";
	if (m->drops < PIR_CAL_MIN_DROPS)
		return "fewer than 3 test drops were seen: check the PIR faces the slot";
	if (m->hold_min_ns > m->hold_max_ns || m->hold_min_ns <= 0)
		return "the measured hold times make no sense";
	/* The debounce merges anything shorter, so a hold near it is a near miss. */
	if (m->hold_min_ns < 2 * debounce_ns)
		return "a drop held the PIR barely past the debounce: turn its time pot up";
	if (hold_max_ms > PIR_CAL_MAX_HOLD_MS)
		return "the PIR holds too long, so close deposits merge: turn its time pot down";

	stuck_ms = 2 * hold_max_ms + PIR_CAL_STUCK_PAD_MS;
	if (stuck_ms < default_stuck_ms)
		stuck_ms = default_stuck_ms;
	cal->stuck_ms = (int32_t)stuck_ms;
	cal->hold_min_ms = (int32_t)hold_min_ms;
	cal->hold_max_ms = (int32_t)hold_max_ms;
	cal->drops = m->drops;
	return pir_cal_check(cal);
}

const char *pir_cal_check(const struct pir_calibration *cal)
{
	if (cal->hold_min_ms <= 0 || cal->hold_min_ms > cal->hold_max_ms ||
	    cal->hold_max_ms > PIR_CAL_MAX_HOLD_MS)
		return "hold times out of range";
	if (cal->stuck_ms <= cal->hold_max_ms || cal->stuck_ms > PIR_CAL_STUCK_MAX_MS)
		return "stuck-line limit out of range";
	if (cal->drops < PIR_CAL_MIN_DROPS)
		return "too few test drops";
	return NULL;
}
