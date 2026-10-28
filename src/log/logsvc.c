#include "logsvc.h"

#include <assert.h>

static void reply(logsvc *s, logsvc_replies *out, log_type type, uint32_t seq)
{
    assert(out->n < LOGSVC_MAX_REPLIES);
    log_record *r = &out->r[out->n++];
    log_rec_init(r, type, seq, 0, (int32_t)LOG_VERSION, 0);
    r->boot_id = s->boot_id;
    log_rec_seal(r);
}

static int store_record(logsvc *s, log_record *r)
{
    r->boot_id = s->boot_id;
    log_rec_seal(r);
    s->dirty = true;
    return logstore_append(s->store, r);
}

static int write_marker(logsvc *s, log_type type, uint64_t mono_ns, uint32_t wall_s,
                        int32_t value)
{
    log_record r;
    log_rec_init(&r, type, 0, mono_ns, value, wall_s);
    return store_record(s, &r);
}

void logsvc_init(logsvc *s, logstore *store, uint32_t boot_id)
{
    *s = (logsvc){
        .store = store,
        .boot_id = boot_id,
        .last_written_seq = store->scan.last_seq,
        .last_durable_seq = store->scan.last_seq,
    };
}

int logsvc_sync(logsvc *s)
{
    int rc = logstore_sync(s->store);
    if (rc != 0)
        return rc;
    s->last_durable_seq = s->last_written_seq;
    s->dirty = false;
    return 0;
}

int logsvc_start(logsvc *s, uint64_t mono_ns, uint32_t wall_s)
{
    const logstore_scan *sc = &s->store->scan;
    bool unclean = !sc->empty && sc->last_type != LOG_T_SHUTDOWN;
    int rc;

    if (!unclean && sc->skipped == 0 && sc->truncated_bytes == 0)
        return 0;
    rc = write_marker(s, LOG_T_RECOVERY, mono_ns, wall_s,
                      sc->skipped > INT32_MAX ? INT32_MAX : (int32_t)sc->skipped);
    return rc != 0 ? rc : logsvc_sync(s);
}

int logsvc_handle(logsvc *s, const log_record *in, logsvc_replies *out)
{
    log_record r;
    int rc;

    if (!log_rec_valid(in) || !log_type_is_client(in->type)) {
        s->bad_msgs++;
        return 0;
    }
    if (in->type == LOG_T_HELLO) {
        /* The ACK must be truthful: make anything already written durable. */
        if (s->dirty && (rc = logsvc_sync(s)) != 0)
            return rc;
        reply(s, out, LOG_T_HELLO_ACK, s->last_durable_seq);
        return 0;
    }
    if (in->seq == 0) {
        s->bad_msgs++;
        return 0;
    }
    if (in->seq <= s->last_written_seq) {
        s->dup_msgs++;
        if (log_type_is_decision(in->type))
            s->batch_needs_ack = true;
        return 0;
    }
    if (in->seq > s->last_written_seq + 1) {
        uint32_t missing = in->seq - s->last_written_seq - 1;
        rc = write_marker(s, LOG_T_GAP, in->mono_ns, in->wall_s,
                          missing > INT32_MAX ? INT32_MAX : (int32_t)missing);
        if (rc != 0)
            return rc;
        s->gaps++;
    }
    r = *in;
    rc = store_record(s, &r);
    if (rc != 0)
        return rc;
    s->last_written_seq = in->seq;
    if (log_type_is_decision(in->type))
        s->batch_needs_ack = true;
    return 0;
}

int logsvc_end_batch(logsvc *s, logsvc_replies *out)
{
    int rc;

    if (!s->batch_needs_ack)
        return 0;
    rc = logsvc_sync(s);
    if (rc != 0)
        return rc;
    s->batch_needs_ack = false;
    reply(s, out, LOG_T_ACK, s->last_durable_seq);
    return 0;
}

int logsvc_shutdown(logsvc *s, uint64_t mono_ns, uint32_t wall_s)
{
    int rc = write_marker(s, LOG_T_SHUTDOWN, mono_ns, wall_s, 0);
    return rc != 0 ? rc : logsvc_sync(s);
}
