#ifndef LOGIC_CONFIG_H
#define LOGIC_CONFIG_H

/*
 * Tunables for the logicd decision core (src/logic/). Every value can be
 * overridden at build time, e.g. make test CPPFLAGS=-DLOGIC_DEFAULT_WINDOW_S=45
 * The timing and threshold values are only defaults: bouquet.conf supplies the
 * runtime values. The capacities are compile-time only.
 */

/* Capacity of the open-take and unmatched-deposit tables. */
#ifndef LOGIC_MAX_TAKES
#define LOGIC_MAX_TAKES 8
#endif
#ifndef LOGIC_MAX_DEPOSITS
#define LOGIC_MAX_DEPOSITS 8
#endif

/* A deposit may follow a take by this many seconds. Tune by stopwatch trials. */
#ifndef LOGIC_DEFAULT_WINDOW_S
#define LOGIC_DEFAULT_WINDOW_S 90
#endif

/* A deposit may precede a take by this many seconds (pay-first). */
#ifndef LOGIC_DEFAULT_PRE_WINDOW_S
#define LOGIC_DEFAULT_PRE_WINDOW_S 30
#endif

/* Weight removals smaller than this many grams are not a take. */
#ifndef LOGIC_DEFAULT_MIN_TAKE_GRAMS
#define LOGIC_DEFAULT_MIN_TAKE_GRAMS 100
#endif

#endif
