#ifndef RESTART_H
#define RESTART_H

#include <stdbool.h>
#include <stdint.h>

#include "supervisor_config.h"

/*
 * Restart policy for one supervised child. Pure: no clock, no I/O, no
 * allocation; the caller passes in the time. See Design.md rows 9-11.
 *
 *   - the n-th failure in a streak waits min(base << (n-1), cap) before the restart
 *   - a run that lasted stable_ms ends the streak (and OFFLINE)
 *   - more than storm_max failures inside storm_window_ms => OFFLINE: one retry
 *     every offline_retry_ms, until a retry stays up for stable_ms
 *   - a configuration error (exit code 3) goes OFFLINE at once
 */

typedef struct {
    uint32_t base_ms;
    uint32_t cap_ms;
    uint32_t storm_max;        /* 1 .. SUP_RESTART_RING-1 */
    uint64_t storm_window_ms;
    uint32_t offline_retry_ms;
    uint64_t stable_ms;
} restart_cfg;

typedef struct {
    uint32_t streak;                       /* failures since the last stable run */
    uint64_t when_ms[SUP_RESTART_RING];    /* recent failure times, oldest first */
    uint32_t n_recent;
    bool     offline;
} restart_state;

typedef enum {
    RESTART_BACKOFF,   /* restart after delay_ms */
    RESTART_OFFLINE,   /* stop restarting; try once more after delay_ms */
} restart_kind;

typedef struct {
    restart_kind kind;
    uint32_t     delay_ms;
    uint32_t     recent;   /* failures inside the storm window, this one included */
} restart_decision;

/* The SUP_* defaults from config/supervisor_config.h. */
restart_cfg restart_cfg_default(void);

/* True if every field is usable (nonzero where needed, storm_max within the ring). */
bool restart_cfg_valid(const restart_cfg *cfg);

void restart_init(restart_state *st);

/* The delay for the given streak length (1 = first failure). Never overflows. */
uint32_t restart_backoff_ms(const restart_cfg *cfg, uint32_t streak);

/*
 * The child failed at now_ms after running uptime_ms. config_error is true for
 * an exit code that restarting cannot fix (3).
 */
restart_decision restart_on_failure(restart_state *st, const restart_cfg *cfg,
                                    uint64_t now_ms, uint64_t uptime_ms, bool config_error);

/* The child has now stayed up stable_ms: forget the streak and leave OFFLINE. */
void restart_on_stable(restart_state *st);

#endif
