#include "logic.h"

#include <assert.h>
#include <string.h>

static void emit(logic_state *s, logic_actions *out, logic_verdict_kind kind,
                 uint64_t t_ns, int32_t grams)
{
    assert(out->n < LOGIC_MAX_ACTIONS);
    out->v[out->n].kind = kind;
    out->v[out->n].seq = s->next_seq++;
    out->v[out->n].t_ns = t_ns;
    out->v[out->n].grams = grams;
    out->n++;
}

static void remove_take(logic_state *s, int i)
{
    memmove(&s->takes[i], &s->takes[i + 1],
            (size_t)(s->n_takes - i - 1) * sizeof s->takes[0]);
    s->n_takes--;
}

static void remove_deposit(logic_state *s, int i)
{
    memmove(&s->deposits[i], &s->deposits[i + 1],
            (size_t)(s->n_deposits - i - 1) * sizeof s->deposits[0]);
    s->n_deposits--;
}

static bool any_faulted(const logic_state *s)
{
    for (int i = 0; i < LOGIC_SRC_COUNT; i++)
        if (s->faulted[i])
            return true;
    return false;
}

/* A deposit at dep_ns settles a take at take_ns if it is in range. */
static bool in_window(const logic_state *s, uint64_t dep_ns, uint64_t take_ns)
{
    return dep_ns + s->cfg.pre_window_ns >= take_ns &&
           dep_ns < take_ns + s->cfg.window_ns;
}

logic_config logic_default_config(void)
{
    return (logic_config){
        .window_ns = (uint64_t)LOGIC_DEFAULT_WINDOW_S * 1000000000ULL,
        .pre_window_ns = (uint64_t)LOGIC_DEFAULT_PRE_WINDOW_S * 1000000000ULL,
        .min_take_grams = LOGIC_DEFAULT_MIN_TAKE_GRAMS,
    };
}

int logic_init(logic_state *s, const logic_config *cfg)
{
    if (cfg->window_ns == 0 || cfg->min_take_grams <= 0)
        return -1;
    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    return 0;
}

void logic_deposit(logic_state *s, uint64_t t_ns, logic_actions *out)
{
    out->n = 0;
    for (int i = 0; i < s->n_takes; i++) {
        if (in_window(s, t_ns, s->takes[i].t_ns)) {
            emit(s, out, LOGIC_PAID, t_ns, s->takes[i].grams);
            remove_take(s, i);
            return;
        }
    }
    if (s->n_deposits == LOGIC_MAX_DEPOSITS) {
        emit(s, out, LOGIC_DONATION, s->deposits[0], 0);
        remove_deposit(s, 0);
    }
    s->deposits[s->n_deposits++] = t_ns;
}

void logic_weight_delta(logic_state *s, uint64_t t_ns, int32_t grams,
                        logic_actions *out)
{
    out->n = 0;
    int64_t taken = -(int64_t)grams;
    if (taken < s->cfg.min_take_grams)
        return;
    int32_t g = taken > INT32_MAX ? INT32_MAX : (int32_t)taken;

    for (int i = 0; i < s->n_deposits; i++) {
        if (in_window(s, s->deposits[i], t_ns)) {
            emit(s, out, LOGIC_PAID, t_ns, g);
            remove_deposit(s, i);
            return;
        }
    }
    if (s->n_takes == LOGIC_MAX_TAKES) {
        /* Cannot track it, so we cannot call it theft. */
        emit(s, out, LOGIC_UNKNOWN, t_ns, g);
        return;
    }
    s->takes[s->n_takes++] = (logic_take){
        .t_ns = t_ns,
        .deadline_ns = t_ns + s->cfg.window_ns,
        .grams = g,
        .suspect = any_faulted(s),
    };
}

void logic_sensor_fault(logic_state *s, logic_source src)
{
    s->faulted[src] = true;
    for (int i = 0; i < s->n_takes; i++)
        s->takes[i].suspect = true;
}

void logic_sensor_ok(logic_state *s, logic_source src)
{
    s->faulted[src] = false;
}

void logic_tick(logic_state *s, uint64_t now_ns, logic_actions *out)
{
    out->n = 0;
    for (int i = 0; i < s->n_takes;) {
        const logic_take *t = &s->takes[i];
        if (t->deadline_ns > now_ns) {
            i++;
            continue;
        }
        emit(s, out, t->suspect ? LOGIC_UNKNOWN : LOGIC_UNPAID,
             t->deadline_ns, t->grams);
        remove_take(s, i);
    }
    for (int i = 0; i < s->n_deposits;) {
        if (s->deposits[i] + s->cfg.pre_window_ns >= now_ns) {
            i++;
            continue;
        }
        emit(s, out, LOGIC_DONATION, s->deposits[i] + s->cfg.pre_window_ns, 0);
        remove_deposit(s, i);
    }
}

uint64_t logic_next_deadline(const logic_state *s)
{
    uint64_t next = UINT64_MAX;
    for (int i = 0; i < s->n_takes; i++)
        if (s->takes[i].deadline_ns < next)
            next = s->takes[i].deadline_ns;
    for (int i = 0; i < s->n_deposits; i++) {
        uint64_t d = s->deposits[i] + s->cfg.pre_window_ns + 1;
        if (d < next)
            next = d;
    }
    return next;
}
