#include "restart.h"

#include <string.h>

restart_cfg restart_cfg_default(void)
{
    return (restart_cfg){
        .base_ms = SUP_BACKOFF_BASE_MS,
        .cap_ms = SUP_BACKOFF_CAP_MS,
        .storm_max = SUP_STORM_MAX,
        .storm_window_ms = SUP_STORM_WINDOW_MS,
        .offline_retry_ms = SUP_OFFLINE_RETRY_MS,
        .stable_ms = SUP_STABLE_MS,
    };
}

bool restart_cfg_valid(const restart_cfg *cfg)
{
    return cfg->base_ms > 0 && cfg->cap_ms >= cfg->base_ms && cfg->storm_max >= 1 &&
           cfg->storm_max < SUP_RESTART_RING && cfg->storm_window_ms > 0 &&
           cfg->offline_retry_ms > 0 && cfg->stable_ms > 0;
}

void restart_init(restart_state *st)
{
    memset(st, 0, sizeof *st);
}

uint32_t restart_backoff_ms(const restart_cfg *cfg, uint32_t streak)
{
    uint64_t d = cfg->base_ms;

    for (uint32_t i = 1; i < streak && d < cfg->cap_ms; i++)
        d *= 2;
    return d > cfg->cap_ms ? cfg->cap_ms : (uint32_t)d;
}

/* Drop failures that fell out of the window. */
static void prune(restart_state *st, const restart_cfg *cfg, uint64_t now_ms)
{
    uint32_t keep = 0;

    for (uint32_t i = 0; i < st->n_recent; i++)
        if (now_ms - st->when_ms[i] < cfg->storm_window_ms)
            st->when_ms[keep++] = st->when_ms[i];
    st->n_recent = keep;
}

static void record(restart_state *st, uint64_t now_ms)
{
    if (st->n_recent == SUP_RESTART_RING) { /* cannot happen with a valid cfg; stay in bounds anyway */
        memmove(st->when_ms, st->when_ms + 1, (SUP_RESTART_RING - 1) * sizeof st->when_ms[0]);
        st->n_recent--;
    }
    st->when_ms[st->n_recent++] = now_ms;
}

restart_decision restart_on_failure(restart_state *st, const restart_cfg *cfg,
                                    uint64_t now_ms, uint64_t uptime_ms, bool config_error)
{
    restart_decision d;

    if (uptime_ms >= cfg->stable_ms)
        restart_on_stable(st);

    prune(st, cfg, now_ms);
    record(st, now_ms);
    st->streak++;
    d.recent = st->n_recent;

    if (config_error || st->offline || st->n_recent > cfg->storm_max) {
        st->offline = true;
        d.kind = RESTART_OFFLINE;
        d.delay_ms = cfg->offline_retry_ms;
        return d;
    }
    d.kind = RESTART_BACKOFF;
    d.delay_ms = restart_backoff_ms(cfg, st->streak);
    return d;
}

void restart_on_stable(restart_state *st)
{
    st->streak = 0;
    st->offline = false;
}
