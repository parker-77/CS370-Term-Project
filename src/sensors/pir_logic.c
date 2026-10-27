#include "pir_logic.h"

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
