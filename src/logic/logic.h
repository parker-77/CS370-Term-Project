#ifndef LOGIC_H
#define LOGIC_H

#include <stdbool.h>
#include <stdint.h>

#include "logic_config.h"

/*
 * Decision core for logicd: matches takes (weight leaving the shelf) to
 * deposits and produces verdicts. Pure logic: no sockets, no clock reads,
 * no allocation. The caller passes CLOCK_MONOTONIC nanoseconds in.
 *
 * Matching rule: one deposit settles one take, whatever its weight
 * ("any deposit pays"). A deposit matches a take if it lands within
 * [take - pre_window, take + window).
 *
 * A sensor in doubt is never theft: if either sensor is faulted at any
 * point in a take's window, an unmatched take ends UNKNOWN, not UNPAID.
 */

/* LOGIC_MAX_TAKES and LOGIC_MAX_DEPOSITS come from config/logic_config.h. */
/* Per call: at most one verdict per freed slot plus one for the new item. */
#define LOGIC_MAX_ACTIONS  (LOGIC_MAX_TAKES + LOGIC_MAX_DEPOSITS + 2)

typedef enum {
    LOGIC_PAID,
    LOGIC_UNPAID,
    LOGIC_UNKNOWN,
    LOGIC_DONATION,
} logic_verdict_kind;

typedef enum {
    LOGIC_SRC_BEAM,
    LOGIC_SRC_SCALE,
    LOGIC_SRC_COUNT,
} logic_source;

typedef struct {
    uint64_t window_ns;        /* deposit may follow a take by this long */
    uint64_t pre_window_ns;    /* deposit may precede a take by this long */
    int32_t  min_take_grams;   /* smaller removals are not a take */
} logic_config;

typedef struct {
    logic_verdict_kind kind;
    uint32_t seq;              /* decision sequence number, for logd acks */
    uint64_t t_ns;             /* when the verdict was determined */
    int32_t  grams;            /* grams taken; 0 for DONATION */
} logic_verdict;

typedef struct {
    int n;
    logic_verdict v[LOGIC_MAX_ACTIONS];
} logic_actions;

typedef struct {
    uint64_t t_ns;
    uint64_t deadline_ns;
    int32_t  grams;
    bool     suspect;          /* a sensor was faulted during the window */
} logic_take;

typedef struct {
    logic_config cfg;
    logic_take   takes[LOGIC_MAX_TAKES];     /* FIFO, oldest first */
    int          n_takes;
    uint64_t     deposits[LOGIC_MAX_DEPOSITS]; /* unmatched, oldest first */
    int          n_deposits;
    bool         faulted[LOGIC_SRC_COUNT];
    uint32_t     next_seq;
} logic_state;

/* The LOGIC_DEFAULT_* values from config/logic_config.h. */
logic_config logic_default_config(void);

/* Returns 0, or -1 if the config is invalid. */
int logic_init(logic_state *s, const logic_config *cfg);

/* Event handlers. Each resets out->n and fills it with new verdicts. */
void logic_deposit(logic_state *s, uint64_t t_ns, logic_actions *out);
void logic_weight_delta(logic_state *s, uint64_t t_ns, int32_t grams,
                        logic_actions *out);

/* Fault state changes never produce a verdict by themselves. */
void logic_sensor_fault(logic_state *s, logic_source src);
void logic_sensor_ok(logic_state *s, logic_source src);

/* Expire windows due at or before now_ns. */
void logic_tick(logic_state *s, uint64_t now_ns, logic_actions *out);

/* Earliest time a tick will produce a verdict; UINT64_MAX if none. */
uint64_t logic_next_deadline(const logic_state *s);

#endif
